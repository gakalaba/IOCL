#!/usr/bin/env python3
"""Run the full matrix for the Figure 7 benchmark."""

import argparse
from datetime import datetime, timezone
import json
from itertools import product
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory, mkdtemp


ROOT = Path(__file__).resolve().parent
TEMPLATE = ROOT / "experiments/configs/recreating_figure_7.json"
RUNNER = ROOT / "experiments/run_multiple_experiments.py"
ELLIS = ("Ellis", "iocl_ct", "iocl_ct", "lin", 0)
VARIANTS = (
    ELLIS,
    ("Spanner", "strong", "span-lock", "ss", 0),
    ("Spanner", "strong", "span-lock", "ss", 50),
    ("Spanner", "strong", "span-lock", "ss", 90)
)
#,
#    ("VR", "vr", "vr", "lin", 0),

DEBUG_FLAGS = tuple(
    f"{role}_{flag}"
    for role in ("client", "server")
    for flag in ("debug_output", "debug_stats", "gc_debug_trace")
)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--dry-run", action="store_true", help="Print the plan without launching experiments.")
    parser.add_argument("--experiment", choices=("figure7", "key-position", "replacement"),
                        default="figure7", help="Choose the full matrix or an Ellis follow-up.")
    args = parser.parse_args()

    base = json.loads(TEMPLATE.read_text())
    results = ROOT / "experiments/printdbg"
    sweep_id = datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%S%fZ")
    common = {key: False for key in DEBUG_FLAGS}
    common.update(
        clients=base["clients"],
        client_threads_per_process=1,
        client_issue_concurrent=True,
        client_key_selector="zipf",
        partitioner="load_balanced",
        client_rmw_percentage=0,
    )
    if args.experiment == "key-position":
        runs = [(ELLIS, fanout, 0.99, {"client_wo_replacement": True,
                                      "client_hot_key_position": position},
                 f"key0-pos{position}" if position else "key0-as-drawn")
                for fanout in (4, 16) for position in (0, 1, fanout // 2, fanout)]
    elif args.experiment == "replacement":
        runs = [(ELLIS, 16, 0.99, {"client_wo_replacement": unique,
                                  "client_hot_key_position": 0},
                 "unique-keys" if unique else "with-replacement")
                for unique in (True, False)]
    else:
        runs = [(variant, fanout, zipf, {}, "")
                for variant, fanout, zipf in product(VARIANTS, (1, 4, 16), (0.99, 0.8))]

    with TemporaryDirectory(prefix="figure7-sweep-") as temp_dir:
        config_path = Path(temp_dir) / TEMPLATE.name
        for variant, fanout, zipf, workload, arm in runs:
            name, protocol, mode, consistency, reads = variant
            processes = 64 if protocol == "vr" else 64 // fanout
            total = len(base["clients"]) * processes
            settings = dict(
                common,
                replication_protocol=protocol,
                client_protocol_mode=mode,
                consistency=consistency,
                client_total=[total],
                client_processes_per_client_node=[processes],
                client_fanout=fanout,
                client_zipf_coefficient=zipf,
                client_read_percentage=reads * 10,
                client_write_percentage=(100 - reads) * 10,
            )
            settings.update(workload)
            label = f"{name}, {reads}% reads, fanout {fanout}, Zipf {zipf}, {total} clients ({processes}/node)"
            if arm:
                settings["client_workload_seed"] = 1
                label += f", {arm}"
            metric = "1BT" if protocol == "strong" else "appreq"
            csv_name = f"aggregate-basic-{metric}.csv"
            slug = {"Spanner": "spanner", "Ellis": "ellis-iocl_ct", "VR": "vr"}[name]
            prefix = f"figure7-{args.experiment}" if arm else "figure7"
            destination = results / (
                f"{prefix}-{slug}-reads{reads}-fanout{fanout}-zipf{zipf}-clients{total}"
                f"{'-' + arm if arm else ''}-{sweep_id}"
            )
            print(f"Run   {label}  ->  {destination.relative_to(ROOT)}", flush=True)
            if args.dry_run:
                continue

            results.mkdir(parents=True, exist_ok=True)
            staging = Path(mkdtemp(prefix=".figure7-running-", dir=results))
            config = dict(base, **settings, base_local_exp_directory=str(staging))
            if arm:
                config.pop("src_commit_hash", None)
            for key in ("replication_protocol", "client_protocol_mode", "consistency",
                        "client_total", "client_processes_per_client_node"):
                config[key] = [settings[key]]
            config_path.write_text(json.dumps(config, indent=2) + "\n")
            subprocess.run([sys.executable, str(RUNNER), str(config_path)], cwd=ROOT, check=True)
            run_dirs = list(staging.iterdir())
            if len(run_dirs) != 1 or not run_dirs[0].is_dir():
                raise SystemExit(f"Expected one run directory under {staging}")
            run_dir = run_dirs[0]
            if not any(csv.stat().st_size for csv in run_dir.glob(f"**/out/plots/{csv_name}")):
                raise SystemExit(f"No completed CDF for {label}. Run files are in {run_dir}")
            run_dir.rename(destination)
            staging.rmdir()
            print(f"Saved {destination.relative_to(ROOT)}", flush=True)


if __name__ == "__main__":
    main()
