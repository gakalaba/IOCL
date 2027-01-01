"""Run the IOCL YCSB binding against the configured experiment topology."""

from contextlib import ExitStack
from itertools import product
from pathlib import Path
import json
import os
import re
import shlex
import shutil
import signal
import subprocess
import tempfile
import time

from lib.experiment_codebase import prepare_local_exp_directory
from utils.remote_util import get_client_host, get_server_host, ssh_args


ROOT = Path(__file__).resolve().parents[2]
PROTOCOLS = {'vr': ('vr', 'lin'), 'iocl_ct': ('iocl_ct', 'lin'), 'span-lock': ('strong', 'ss')}
DB_CLASS = 'site.ycsb.db.iocl.IOCLClient'
REPLICA_CONFIG_FORMAT = 'replica-%d.config'
SHARD_CONFIG_FORMAT = 'shard-%d.config'
REPLICA_CONFIG = REPLICA_CONFIG_FORMAT % 0
SHARD_CONFIG = SHARD_CONFIG_FORMAT % 0
NETWORK_CONFIG = 'network.json'


def print_case_progress(message):
    timestamp = time.strftime('%B %d %Y %H:%M:%S')
    print('[{}] {}'.format(timestamp, message), flush=True)


def write_json(path, data):
    path.write_text(json.dumps(data, indent=2) + '\n', encoding='utf-8')


def validate(config):
    settings = config['ycsb']
    options = {'fanout': 1, 'fieldcount': 1, 'value_size': 100, 'num_keys': 1000,
               'operation_count': 1000, 'adapter_port': 9876,
               'request_timeout_ms': 5000, 'phase_timeout_seconds': 14400, 'build_jobs': 8,
               'preload_timeout_seconds': 300}
    for key, default in options.items():
        settings.setdefault(key, default)
    threads = settings.setdefault('threads_per_client', 1)
    thread_counts = threads if isinstance(threads, list) else [threads]
    if not thread_counts or any(type(count) is not int or count <= 0 for count in thread_counts):
        raise ValueError('ycsb.threads_per_client must be a positive integer or a list of positive integers')
    if len(set(thread_counts)) != len(thread_counts):
        raise ValueError('ycsb.threads_per_client must contain distinct thread counts')
    settings.setdefault('load_threads_per_client', thread_counts[0])
    settings.setdefault('target_ops_per_sec', 0)
    if settings.setdefault('load_mode', 'client') not in ('client', 'preload'):
        raise ValueError('ycsb.load_mode must be client or preload')
    for key in list(options) + ['load_threads_per_client']:
        if type(settings[key]) is not int or settings[key] <= 0:
            raise ValueError('ycsb.{} must be a positive integer'.format(key))
    if settings['fanout'] != 1 or settings['fieldcount'] != 1:
        raise ValueError('The current IOCL binding requires ycsb.fanout=1 and ycsb.fieldcount=1')
    if settings['value_size'] > 65536 or settings['request_timeout_ms'] + 1000 > 2147483647:
        raise ValueError('ycsb.value_size or ycsb.request_timeout_ms exceeds the binding limit')
    if settings['num_keys'] + settings['operation_count'] > 2147483647:
        raise ValueError('num_keys plus operation_count exceeds the YCSB key chooser range')
    if type(settings['target_ops_per_sec']) is not int or settings['target_ops_per_sec'] < 0:
        raise ValueError('ycsb.target_ops_per_sec must be a nonnegative integer')
    network_modes = settings.get('network_modes')
    choices = [('workloads', ('A', 'B', 'C', 'D')), ('protocols', PROTOCOLS)]
    if network_modes is not None:
        choices.append(('network_modes', ('wan', 'lan')))
    for key, allowed in choices:
        values = settings.get(key)
        if not isinstance(values, list) or not values or any(not isinstance(value, str) or value not in allowed for value in values):
            raise ValueError('ycsb.{} must list values from {}'.format(key, list(allowed)))
        if len(set(values)) != len(values):
            raise ValueError('ycsb.{} must contain distinct values'.format(key))

    if network_modes and config.get('run_locally') and 'wan' in network_modes:
        raise ValueError('Configured WAN emulation requires the remote topology')
    skew = settings.get('zipfian_constant', 0.99)
    skew_values = skew if isinstance(skew, list) else [skew]
    if (not skew_values or any(type(value) not in (int, float) or not 0 <= value < 1 for value in skew_values)
            or len(set(skew_values)) != len(skew_values)):
        raise ValueError('ycsb.zipfian_constant must specify distinct numbers in [0, 1)')
    percentiles = settings.get('latency_percentiles')
    if percentiles is not None and (not isinstance(percentiles, list) or not percentiles
                                    or any(type(p) not in (int, float) or not 0 < p <= 100 for p in percentiles)
                                    or len(set(percentiles)) != len(percentiles)):
        raise ValueError('ycsb.latency_percentiles must list distinct numbers greater than 0 and at most 100')

    clients = config['clients']
    shards = config['shards']
    if not clients or len(set(clients)) != len(clients):
        raise ValueError('Configure at least one client with distinct client names')
    if isinstance(threads, list):
        run_hosts = len(clients) if any(workload != 'D' for workload in settings['workloads']) else 1
        if settings['operation_count'] < max(thread_counts) * run_hosts:
            raise ValueError('ycsb.operation_count must give every worker at least one operation at every sweep point')
    settings.setdefault('workload_d_client', clients[0])
    if settings['workload_d_client'] not in clients:
        raise ValueError('ycsb.workload_d_client must name a configured client')
    repetitions = config.setdefault('num_experiment_runs', 1)
    if type(repetitions) is not int or repetitions < 1:
        raise ValueError('num_experiment_runs must be a positive integer')
    if config['num_shards'] != len(shards) or not 1 <= len(shards) <= 16:
        raise ValueError('num_shards must match the shard list and be between 1 and 16')
    if type(config['fault_tolerance']) is not int or config['fault_tolerance'] < 0:
        raise ValueError('fault_tolerance must be a nonnegative integer')
    if len(set(config['server_names'])) != len(config['server_names']):
        raise ValueError('server_names must be distinct')
    for shard in shards:
        if len(shard) != 2 * config['fault_tolerance'] + 1 or len(set(shard)) != len(shard):
            raise ValueError('Each shard needs 2*f+1 distinct replicas')
        if not set(shard).issubset(config['server_names']):
            raise ValueError('Each shard replica must be listed in server_names')
    for host in clients + config['server_names']:
        if not re.fullmatch(r'[A-Za-z0-9_.-]+', host) or host in ('.', '..'):
            raise ValueError('Invalid client or server name: {}'.format(host))
    config.update(codebase_name='iocl', num_instances=1, use_master=False, replica_config_format_str=REPLICA_CONFIG_FORMAT,
                  shard_config_format_str=SHARD_CONFIG_FORMAT, network_config=NETWORK_CONFIG)
    if not config.get('run_locally'):
        regions = config['server_regions']
        for host in clients + config['server_names']:
            if sum(host in members for members in regions.values()) != 1:
                raise ValueError('Each host needs exactly one region: ' + host)
    if not 1 <= config['server_port'] <= 65535 or settings['adapter_port'] + len(clients) - 1 > 65535:
        raise ValueError('Server or adapter port is out of range')
    # Local runs share the replica port sequence across all processes.
    if config.get('run_locally'):
        end_port = config['server_port'] + 2 * sum(map(len, shards))
        if end_port > 65536 or set(range(config['server_port'], end_port)).intersection(
                range(settings['adapter_port'], settings['adapter_port'] + len(clients))):
            raise ValueError('Replica ports are out of range or overlap adapter ports')
    return thread_counts, skew_values


def build(config, directory):
    settings = config['ycsb']
    source = (ROOT / config.get('src_directory', 'src')).resolve()
    native = (ROOT / settings.get('native_build_directory', 'src/build/ycsb')).resolve()
    ycsb = (ROOT / settings.get('repo', '../YCSB-IOCL')).resolve()
    print('Building IOCL and YCSB in {}'.format(directory), flush=True)
    with (directory / 'build.log').open('w') as log:
        def run(command, cwd):
            subprocess.run(command, cwd=str(cwd), stdout=log, stderr=subprocess.STDOUT, check=True)

        native.mkdir(parents=True, exist_ok=True)
        run(['cmake', '-DCMAKE_BUILD_TYPE=Release', '-DENABLE_PROTOCOL_TRACE=OFF', str(source)], native)
        for target in ('server', 'ycsb_adapter'):
            run(['cmake', '--build', '.', '--target', target, '--', '-j' + str(settings['build_jobs'])], native)
        run([settings.get('maven', 'mvn'), '-B', '-pl', 'site.ycsb:iocl-binding',
             '-am', 'package', '-DskipTests'], ycsb)
        archives = list((ycsb / 'iocl/target').glob('ycsb-iocl-binding-*.tar.gz'))
        if not archives:
            raise RuntimeError('Maven did not produce the YCSB binding distribution')
        archive = max(archives, key=lambda path: path.stat().st_mtime)
        artifacts = directory / 'artifacts'
        artifacts.mkdir()
        package = artifacts / 'ycsb'
        package.mkdir()
        run(['tar', '-xzf', str(archive), '--strip-components=1', '-C', str(package)], directory)
        if settings.get('bundle_java') and not settings.get('java'):
            java_home = os.environ.get('JAVA_HOME')
            jlink = str(Path(java_home) / 'bin/jlink') if java_home else shutil.which('jlink')
            if not jlink or not Path(jlink).is_file():
                raise RuntimeError('ycsb.bundle_java needs jlink on the controller. Set JAVA_HOME to a JDK 11 or newer.')
            run([jlink, '--add-modules', 'java.se,jdk.unsupported,jdk.management',
                 '--strip-debug', '--no-man-pages', '--no-header-files', '--compress=2',
                 '--output', str(package / 'runtime')], directory)
    shutil.copy2(native / 'store/server', artifacts / 'server')
    shutil.copy2(native / 'store/benchmark/async/ycsb_adapter', artifacts / 'ycsb_adapter')
    return artifacts


def command_line(args):
    return ' '.join(shlex.quote(str(arg)) for arg in args)


class Deployment:
    def __init__(self, config, directory, executor, remote_run_name=None):
        self.config = config
        self.directory = directory
        self.executor = executor
        self.local = config.get('run_locally', False)
        self.user = config.get('emulab_user')
        if self.local:
            self.root = directory
            self.servers = dict.fromkeys(config['server_names'])
            self.clients = dict.fromkeys(config['clients'])
        else:
            self.root = Path(config['base_remote_exp_directory']) / (remote_run_name or directory.name)
            self.servers = {name: get_server_host(config, name) for name in config['server_names']}
            self.clients = {name: get_client_host(config, name) for name in config['clients']}
        self.hosts = set(self.servers.values()) | set(self.clients.values())

    def remote(self, host, script):
        return ssh_args('bash -c ' + shlex.quote(script), self.user, host)

    def sync(self, host, source, dest, upload):
        remote = '{}@{}:{}'.format(self.user, host, shlex.quote(str(dest)))
        paths = [str(source), remote] if upload else [remote, str(source)]
        subprocess.run(['rsync', '-a', '-e', 'ssh'] + paths, check=True)

    def upload(self, host, path):
        relative = path.relative_to(self.directory)
        destination = self.root / relative
        # Several destinations can share storage. Copy contents so an existing
        # target directory never causes rsync to add another path component.
        subprocess.run(self.remote(host, command_line(['mkdir', '-p', destination])), check=True)
        self.sync(host, str(path) + '/', str(destination) + '/', True)

    def distribute(self, path):
        if not self.local:
            futures = [self.executor.submit(self.upload, host, path) for host in self.hosts]
            for future in futures:
                future.result()

    def wait_for_logs(self, services, logs, message, timeout):
        deadline = time.monotonic() + timeout
        pending = {}
        for host, logfile in logs:
            pending.setdefault(host, []).append(logfile)
        while pending:
            check_alive(services)
            for host, files in list(pending.items()):
                if self.local:
                    ready = all(path.exists() and message in path.read_text(errors='replace') for path in files)
                else:
                    checks = ['grep -qF {} {}'.format(shlex.quote(message), shlex.quote(str(
                        self.root / path.relative_to(self.directory)))) for path in files]
                    ready = subprocess.run(self.remote(host, ' && '.join(checks)),
                                           timeout=10, stderr=subprocess.DEVNULL).returncode == 0
                if ready:
                    del pending[host]
            if pending:
                if time.monotonic() >= deadline:
                    files = [str(path) for paths in pending.values() for path in paths]
                    raise RuntimeError('Timed out waiting for {} in {}'.format(message, ', '.join(files)))
                time.sleep(0.2)

    def collect(self, directory):
        if not self.local:
            relative = directory.relative_to(self.directory)
            futures = [self.executor.submit(self.sync, host, str(directory) + '/',
                                            str(self.root / relative) + '/', False)
                       for host in self.hosts]
            for future in futures:
                future.result()

    def start(self, host, directory, name, args, stack):
        logfile = directory / (name + '.log')
        if self.local:
            with logfile.open('w') as log:
                process = subprocess.Popen([str(arg) for arg in args], cwd=str(directory),
                                           stdout=log, stderr=subprocess.STDOUT,
                                           start_new_session=True)
            stack.callback(self.stop, process, host, None, None)
        else:
            remote_directory = self.root / directory.relative_to(self.directory)
            pidfile = remote_directory / (name + '.pid')
            # Use an exec so the owned PID is the actual server, adapter, or JVM.
            script = 'cd {} && echo "$$" > {} && exec {} > {} 2>&1'.format(
                shlex.quote(str(remote_directory)), shlex.quote(str(pidfile)),
                command_line(args), shlex.quote(logfile.name))
            # Keep SSH out of the controller's terminal process group. On Ctrl-C
            # the controller can still use its cleanup callbacks to stop the remote job.
            process = subprocess.Popen(self.remote(host, script), start_new_session=True)
            stack.callback(self.stop, process, host, pidfile, remote_directory)
        return process, logfile

    def stop(self, process, host, pidfile, remote_directory):
        status = process.poll()
        if self.local and status is not None:
            return
        # SSH status 255 or a locally signaled SSH process does not establish
        # whether the remote process has exited.
        if not self.local and status is not None and 0 <= status < 255:
            return
        if self.local:
            os.killpg(process.pid, signal.SIGTERM)
        else:
            # Wait for the owned remote process itself. An SSH exit alone
            # does not guarantee that the replica has released its ports.
            script = '''
                owns_pid() {{ [ "$(readlink /proc/"$pid"/cwd)" = {cwd} ]; }}
                if ! read -r pid 2>/dev/null < {pidfile} || ! owns_pid; then exit 0; fi
                kill -TERM "$pid" 2>/dev/null || ! owns_pid || exit 1
                for ((i=0; i<50; i++)); do
                    owns_pid || exit 0
                    sleep 0.1
                done
                if owns_pid; then
                    echo "Force-stopping stuck YCSB process $pid on $(hostname)" >&2
                    kill -KILL "$pid" 2>/dev/null || ! owns_pid || exit 1
                fi
                for ((i=0; i<20; i++)); do
                    owns_pid || exit 0
                    sleep 0.1
                done
                ! owns_pid
            '''.format(pidfile=shlex.quote(str(pidfile)), cwd=shlex.quote(str(remote_directory)))
            try:
                subprocess.run(self.remote(host, script), check=True, timeout=20)
            except (subprocess.CalledProcessError, subprocess.TimeoutExpired) as error:
                raise RuntimeError('Could not verify process exit on {} ({}).'.format(host, pidfile)) from error
        try:
            process.wait(timeout=10)
        except subprocess.TimeoutExpired:
            if self.local:
                os.killpg(process.pid, signal.SIGKILL)
            else:
                process.terminate()
            process.wait(timeout=5)


def partition(total, names):
    base, remainder = divmod(total, len(names))
    start = 0
    for index, name in enumerate(names):
        count = base + (index < remainder)
        if count:
            yield name, start, count
        start += count


def check_alive(processes):
    for process, logfile in processes:
        if process.poll() is not None:
            raise RuntimeError('Service exited with status {}. See {}'.format(process.returncode, logfile))


def phase_metrics(logfile, expected):
    completed = 0
    failures = {}
    for line in logfile.read_text(encoding='utf-8', errors='replace').splitlines():
        row = line.split(', ')
        if len(row) != 3 or row[0] not in ('[READ]', '[UPDATE]', '[INSERT]') or not row[1].startswith('Return='):
            continue
        status = row[1][7:]
        count = int(row[2])
        completed += count
        if status != 'OK' and count:
            failures[status] = failures.get(status, 0) + count
    if completed != expected or failures:
        raise RuntimeError('{} reported {}/{} operations with failures {}. See {}'.format(
            logfile.name, completed, expected, failures, logfile))
    return completed


def run_phase(phase, workload, deployment, directory, ports, services, threads, skew):
    settings = deployment.config['ycsb']
    loading = phase == 'load'
    hosts = deployment.config['clients']
    if not loading and workload == 'D':
        hosts = [settings['workload_d_client']]
    count = settings['num_keys'] if loading else settings['operation_count']
    assignment = list(partition(count, hosts))
    target = 0 if loading else settings['target_ops_per_sec']
    if target and target < len(assignment):
        raise ValueError('ycsb.target_ops_per_sec must be at least the number of active client hosts')
    rates = {host: rate for host, _, rate in partition(target, [name for name, _, _ in assignment])}
    package = deployment.root / 'artifacts/ycsb'
    java = settings.get('java') or (package / 'runtime/bin/java' if settings.get('bundle_java') else 'java')

    with ExitStack() as processes:
        clients = []
        for host, start, operations in assignment:
            args = [java, '-cp', str(package / 'lib/*'), 'site.ycsb.Client',
                    '-load' if loading else '-t', '-db', DB_CLASS,
                    '-P', package / 'workloads' / ('workload' + workload.lower()), '-threads', threads]
            properties = {'fieldcount': settings['fieldcount'], 'fieldlength': settings['value_size'],
                          'recordcount': settings['num_keys'], 'iocl.port': ports[host],
                          'iocl.timeoutms': settings['request_timeout_ms'] + 1000}
            if loading:
                properties.update(insertstart=start, insertcount=operations)
            else:
                properties.update(operationcount=operations, stopontransactioninserterror='true', zipfianconstant=skew)
                percentiles = settings.get('latency_percentiles')
                if percentiles is not None:
                    properties['hdrhistogram.percentiles'] = ','.join(map(str, percentiles))
                    properties['hdrhistogram.fileoutput'] = 'true'
                    properties['hdrhistogram.output.path'] = 'run-{}-'.format(host)
                if target:
                    args.extend(['-target', rates[host]])
            for key, value in properties.items():
                args.extend(['-p', '{}={}'.format(key, value)])
            process, logfile = deployment.start(deployment.clients[host], directory,
                                                '{}-{}'.format(phase, host), args, processes)
            clients.append((process, logfile, operations))

        deadline = time.monotonic() + settings['phase_timeout_seconds']
        while True:
            check_alive(services)
            for process, logfile, _ in clients:
                if process.poll() not in (None, 0):
                    raise RuntimeError('YCSB exited with status {}. See {}'.format(process.returncode, logfile))
            if all(process.poll() == 0 for process, _, _ in clients):
                break
            if time.monotonic() >= deadline:
                raise RuntimeError('YCSB {} phase timed out. See {}'.format(phase, directory))
            time.sleep(0.2)
    deployment.collect(directory)
    return {logfile.name: phase_metrics(logfile, expected) for _, logfile, expected in clients}


def run_case(config, deployment, directory, protocol, workload, threads, skew):
    settings = config['ycsb']
    directory.mkdir()
    config_file = directory / 'config.json'
    case_settings = dict(settings, threads_per_client=threads, zipfian_constant=skew)
    write_json(config_file, dict(config, protocol=protocol, workload=workload, ycsb=case_settings))
    with tempfile.TemporaryDirectory(dir=str(directory)) as staging:
        topology_config = dict(config, base_local_exp_directory=staging)
        topology = Path(prepare_local_exp_directory(topology_config, str(config_file)))
        for filename in (REPLICA_CONFIG, SHARD_CONFIG, NETWORK_CONFIG):
            (topology / filename).rename(directory / filename)
    deployment.distribute(directory)
    workdir = deployment.root / directory.relative_to(deployment.directory)
    artifacts = deployment.root / 'artifacts'
    server_protocol, consistency = PROTOCOLS[protocol]
    preload = settings['load_mode'] == 'preload'
    load_threads = settings['load_threads_per_client']
    workers = threads if preload else max(threads, load_threads)
    services = []
    replica_logs = []
    adapter_logs = []
    ports = {}
    try:
        with ExitStack() as processes:
            for shard, replicas in enumerate(config['shards']):
                for replica, name in enumerate(replicas):
                    server_id = 1 + workers * len(config['clients']) + shard * len(replicas) + replica
                    args = [artifacts / 'server', '--protocol=' + server_protocol,
                            '--strong_consistency=' + consistency, '--trans_protocol=tcp', '--partitioner=default',
                            '--group_idx=' + str(shard), '--replica_idx=' + str(replica),
                            '--server_id=' + str(server_id), '--num_shards=' + str(config['num_shards']),
                            '--num_keys=' + str(settings['num_keys']), '--preload_keys=false',
                            '--clock_error=' + str(config.get('truetime_error', 0)),
                            '--replica_config_path=' + str(workdir / REPLICA_CONFIG),
                            '--shard_config_path=' + str(workdir / SHARD_CONFIG)]
                    if preload:
                        args.append('--ycsb_preload_value_size=' + str(settings['value_size']))
                    host = deployment.servers[name]
                    service = deployment.start(host, directory, 'server-{}-{}'.format(shard, replica), args, processes)
                    services.append(service)
                    replica_logs.append((host, service[1]))
            if preload:
                print_case_progress('{}: preloading {} records on replicas'.format(directory.name, settings['num_keys']))
                deployment.wait_for_logs(services, replica_logs, 'YCSB preload server ready.',
                                         settings['preload_timeout_seconds'])
            else:
                time.sleep(config.get('server_load_time', 2))
                check_alive(services)
            for index, name in enumerate(config['clients']):
                port = settings['adapter_port'] + index if deployment.local else settings['adapter_port']
                ports[name] = port
                args = [artifacts / 'ycsb_adapter', '--protocol_mode=' + protocol,
                        '--client_host=' + ('localhost' if deployment.local else name),
                        '--client_id=' + str(1 + index * workers), '--workers=' + str(workers),
                        '--port=' + str(port), '--timeout_ms=' + str(settings['request_timeout_ms']),
                        '--clock_error=' + str(config.get('truetime_error', 0)),
                        '--emulate_wan=' + str(not deployment.local and config.get('server_emulate_wan', False)).lower(),
                        '--net_config_path=' + str(workdir / NETWORK_CONFIG),
                        '--shard_config_path=' + str(workdir / SHARD_CONFIG)]
                host = deployment.clients[name]
                service = deployment.start(host, directory, 'adapter-' + name, args, processes)
                services.append(service)
                adapter_logs.append((host, service[1]))
            deployment.wait_for_logs(services, adapter_logs, 'YCSB adapter listening on', 60)
            if preload:
                load = {'server_preload': settings['num_keys']}
            else:
                print('{}: loading {} records'.format(directory.name, settings['num_keys']), flush=True)
                load = run_phase('load', workload, deployment, directory, ports, services, load_threads, skew)
            print_case_progress('{}: running workload {}'.format(directory.name, workload))
            run = run_phase('run', workload, deployment, directory, ports, services, threads, skew)
    finally:
        deployment.collect(directory)
    write_json(directory / 'summary.json', {'protocol': protocol, 'workload': workload, 'load': load, 'run': run})


def completed_case(case, protocol, workload, operations):
    summary = case / 'summary.json'
    if not summary.is_file():
        return False
    try:
        data = json.loads(summary.read_text(encoding='utf-8'))
        return (data['protocol'] == protocol and data['workload'] == workload
                and sum(data['run'].values()) == operations)
    except (ValueError, KeyError, TypeError, AttributeError):
        return False


def run_ycsb_experiments(config, config_file, executor):
    resume = os.environ.get('IOCL_YCSB_RESUME_DIR')
    resume_from = os.environ.get('IOCL_YCSB_RESUME_FROM')
    if resume_from and not resume:
        raise ValueError('IOCL_YCSB_RESUME_FROM requires IOCL_YCSB_RESUME_DIR')
    archive_directory = None
    if resume:
        directory = Path(resume).resolve(strict=True)
        requested = directory / 'requested.json'
        if not requested.is_file() or config != json.loads(requested.read_text(encoding='utf-8')):
            raise ValueError('Resume requires the same configuration as {}'.format(requested))
        artifacts = directory / 'artifacts'
        if not all((artifacts / name).is_file() for name in ('server', 'ycsb_adapter')) or not (artifacts / 'ycsb/lib').is_dir():
            raise RuntimeError('Resume requires the original built artifacts in {}'.format(artifacts))
        archive_directory = Path(tempfile.mkdtemp(prefix='resume-', dir=str(directory)))
        remote_run_name = '{}-{}'.format(directory.name, archive_directory.name)
        print('Resuming YCSB results in {}'.format(directory), flush=True)
    else:
        remote_run_name = None
        output = ROOT / config.get('base_local_exp_directory', 'experiments/printdbg/YCSB')
        output.mkdir(parents=True, exist_ok=True)
        directory = Path(tempfile.mkdtemp(prefix=Path(config_file).stem + '-', dir=str(output)))
        shutil.copy2(config_file, directory / 'requested.json')
    thread_counts, skew_values = validate(config)
    settings = config['ycsb']
    networks = settings.get('network_modes', [None])
    protocols = settings['protocols']
    start_network = 0
    start_protocol = 0
    if resume_from:
        network, separator, protocol = resume_from.partition('/')
        if not separator or network not in networks or protocol not in protocols:
            raise ValueError('IOCL_YCSB_RESUME_FROM must name a configured network and protocol as NETWORK/PROTOCOL')
        start_network = networks.index(network)
        start_protocol = protocols.index(protocol)
        print('Starting at {}; leaving earlier cases out of this run'.format(resume_from), flush=True)
    deployment = Deployment(config, directory, executor, remote_run_name)
    if not resume:
        try:
            artifacts = build(config, directory)
        except subprocess.CalledProcessError as error:
            raise RuntimeError('Build failed. See {}'.format(directory / 'build.log')) from error
    deployment.distribute(artifacts)
    sweep = isinstance(settings['threads_per_client'], list)
    skew_sweep = isinstance(settings.get('zipfian_constant'), list)
    for index, network in enumerate(networks[start_network:], start=start_network):
        case_root = directory if network is None else directory / network
        case_root.mkdir(exist_ok=True)
        wan = config.get('server_emulate_wan', False) if network is None else network == 'wan'
        case_config = dict(config, server_emulate_wan=wan)
        if not deployment.local:
            from utils.experiment_util import setup_delays
            setup_delays(case_config, wan, executor)
        network_protocols = protocols[start_protocol:] if index == start_network else protocols
        cases = product(network_protocols, settings['workloads'], thread_counts, skew_values,
                        range(config['num_experiment_runs']))
        for protocol, workload, threads, skew, repeat in cases:
            label = '{}-{}'.format(protocol, workload)
            if sweep:
                label += '-threads-{}'.format(threads)
            if skew_sweep:
                label += '-zipf-{}'.format(skew)
            case = case_root / '{}-{}'.format(label, repeat)
            if archive_directory is not None and case.exists():
                if completed_case(case, protocol, workload, settings['operation_count']):
                    print('Skipping completed case {}'.format(case.relative_to(directory)), flush=True)
                    continue
                archive = archive_directory / case.relative_to(directory)
                archive.parent.mkdir(parents=True, exist_ok=True)
                case.rename(archive)
            run_case(case_config, deployment, case, protocol, workload, threads, skew)
    print('YCSB results in {}'.format(directory), flush=True)
    return str(directory), []
