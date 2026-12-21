# IOCL_CT and Spanner benchmark traces

## Running with the experiment launcher

Add this top-level object to your experiment JSON and run `python3 experiments/run_experiment.py path/to/config.json` as usual.

```json
"protocol_trace": {
  "sample_every": 16,
  "max_events": 1000000
}
```

The launcher enables tracing in the local build, ships the binaries through the existing deployment path, and passes the settings with each server and benchmark launch command. If the config pins `src_commit_hash`, point it at a revision containing the tracing code. Traces are collected alongside stdout and stderr in the experiment output directory. File names include the zero-based run index, so `out/*/*-trace-0.*.csv` selects the first run when the output directory is named `out`. Omit the `protocol_trace` object for a baseline build. An empty object enables tracing with the default settings.

## Building and launching manually

The default build compiles out the trace calls, buffers, and per-request trace fields. The enabled build takes monotonic timestamps and writes bounded records in memory. Sampling reduces the cost of collection. Finding an IOCL_CT operation's rank at POQ insertion walks the entries ahead of it.

```sh
mkdir -p /tmp/iocl-trace-build
cd /tmp/iocl-trace-build
cmake /path/to/IOCL/src -DENABLE_PROTOCOL_TRACE=ON -DCMAKE_BUILD_TYPE=Release
cmake --build . --target server -- -j8
cmake --build . --target benchmark -- -j8
```

For a manual launch, pass the runtime settings in the command that starts the process. Copying an executable transfers its tracing code. The launch command supplies the output location and sampling settings. The prefix's parent directory must exist on the machine running the process.

```sh
export IOCL_TRACE_PREFIX=/tmp/my-run
export IOCL_TRACE_SAMPLE_EVERY=16
export IOCL_TRACE_MAX_EVENTS=1000000
```

Omit `IOCL_TRACE_SAMPLE_EVERY` or set it to 1 to record every operation. IOCL_CT samples by operation tag. Spanner samples client transactions by the first attempt ID and server events by the local attempt ID. Use the same rate everywhere. Joining Spanner client and server traces at rates above 1 can leave retries with data on only one side. Each process writes its own CSV after its event loop stops. Stop servers with SIGTERM or SIGINT. The CSV header reports the sample rate and dropped-event count. The buffer keeps the earliest records if it fills, so increase the limit or sampling interval if any process reports drops. The default cap of one million records reserves about 54 MiB per process on a 64-bit build, plus the distinct Spanner keys. Each recorded count refers to observed events. For exact distributions, use rate 1 with zero drops.

Run the summary on CSVs from a single benchmark run. It includes warmup and cooldown. The raw client traces have `bench_phase` markers and Spanner begin/finish events carry the phase for measurement-window filtering. The script computes elapsed times within each file.

```sh
python3 experiments/summarize_protocol_trace.py /tmp/my-run.*.csv > summary.json
```

## Figure 7 workload follow-ups

Run either follow-up after the current cluster sweep finishes. Append `--dry-run` to preview its subruns.

```sh
python3 figure7_sweep.py --experiment key-position
python3 figure7_sweep.py --experiment replacement
```

Both use Ellis with 0% reads, Zipf 0.99, and the Figure 7 client counts and shard placement. The position sweep runs fanouts 4 and 16. It compares draw order with moving the hottest key to positions 1, 2, and 4 at fanout 4 and positions 1, 8, and 16 at fanout 16. The position arms preserve the generated key sets, seeds, and the relative order of all other operations. A custom config can set `client_hot_key_position` to any one-based position within the fanout with `client_wo_replacement: true`. Omit the position or set it to zero to keep draw order. The replacement sweep runs at fanout 16 and compares distinct keys with independent Zipf draws that can repeat keys within an application request.

Both follow-ups set `client_workload_seed` to 1. The benchmark combines that seed with the client ID for deterministic key generation. For custom matched comparisons, use the same nonzero seed in each arm.

Compare the application-request latency CDFs alongside the per-operation POQ and ε distributions. In these concurrent, closed-loop runs, a key `0` arrival with `n` predecessors was issued at position `n + 1`. Trace sampling can leave a request's other operations unobserved. A short run at sample rate 1 with zero trace drops exposes the full key sets and repeated-key frequency.

## IOCL_CT

Join operation stages by shard and tag. The client CSV puts the shard in column `a` on send and reply. A tag can repeat across shards. Replica milestones are recorded on the shard leader. The client send event precedes coordination fan-out and the replica ingress event precedes the deferred replica request callback. First-round and final ACK completion can be observed at admission if all ACKs were already buffered or the operation had zero predecessors. The arrival-to-first-round-completion metric uses the buffered receive timestamps when available and floors the elapsed time at zero.

| Event | Meaning of columns `a`, `b`, `c` |
| --- | --- |
| `iocl_client_send` | Destination shard, application request ID, KV operation enum |
| `iocl_client_reply` | Destination shard, reply status |
| `iocl_ingress` | Integer key, required predecessor count, client ID |
| `iocl_arrive` | Integer key, required predecessor count, view |
| `iocl_persist` | First-round ACK count when unordered replication completes |
| `iocl_first_acks`, `iocl_final_acks` | 0 for complete at admission or 1 for completed by a received message, last predecessor index when 1 |
| `iocl_early_first_ack` | Index of a predecessor whose first-round reply was buffered before admission |
| `iocl_poq_enter` | Post-insert depth, number ahead at insertion, first-round ACK count |
| `iocl_ready` | 0 for READY during persist processing or 1 for READY after a predecessor reply |
| `iocl_ordered` | Ordered log index, number ahead in the final-ACK send queue, post-append queue depth |
| `iocl_can_ack` | 0 for eligibility at append or 1 for promotion from the send queue, number of successor sends triggered, queue depth when promoted |
| `iocl_final_send`, `iocl_final_send_late` | Successor shard, sender's tag, predecessor index at the successor. The row ID is the successor tag. The late event is a send triggered by a successor request processed after eligibility. |
| `iocl_replicated` | Final ACKs received when the leader commits the ordered entry, number of committed same-key operations already waiting for execution, `canAck` flag |
| `iocl_execute` | 0 for immediate upcall from commit or 1 for upcall after draining the same-key execution queue |

Compare `iocl_ordered` with `iocl_replicated` to measure the second replication round as observed by the leader. For a queued operation, `iocl_ordered - max(iocl_ready, iocl_poq_enter)` gives the time it spent both READY and in the POQ. The POQ rank is a snapshot at insertion. Rank can change as predecessor replies update the order.

### Measuring epsilon

On the successor leader, let `R` be `iocl_replicated`, `F` be `iocl_final_acks`, `C` be `iocl_can_ack`, and `E` be `iocl_execute`. The summary reports these quantities in nanoseconds.

- `max(0, max(F, C) - R)` gives the local coordination overrun for an operation. Its nonzero fraction tells you how often coordination outlasted replication.
- The signed offsets `F - R` and `C - R` and the two blocker counts distinguish late incoming final ACKs from late local eligibility. Both gates can contribute to the same operation.
- `E - R` gives the full replication-to-execution delay. `E - max(R, F, C)` includes any remaining wait behind the committed same-key prefix and local processing.
- To examine the send window, use the predecessor index on `iocl_final_acks` to find the matching outgoing event by successor shard, tag, and predecessor index. Compare the send to the sender's own replication milestone using the sender's trace file. The successor's `F - R` measures the observed overrun, including transport and receive scheduling. If you model a one-way delay `T`, the corresponding latest useful send time in the successor's clock domain is `R - T`. Evaluating that deadline against a timestamp on another host requires synchronized clocks or an independently calibrated clock mapping.

For the first comparison, plot the fraction with positive overrun and its conditional p95 against POQ rank and final-ACK queue depth. Keep the zeroes when reporting the overall overrun distribution.

## Spanner

Client touches come from the actual partitioner result for each issued read, read-for-update, buffered write, or read-only commit key. Summary counts deduplicate repeated touches by key and shard within each attempt and within each logical transaction. Keys are hex-encoded to preserve arbitrary bytes. A logical transaction can contribute to several shards.

| Event | Meaning of columns `a`, `b`, `c` |
| --- | --- |
| `spanner_touch` | Shard, operation kind (0 read, 1 read-for-update, 2 write, 3 read-only commit), first attempt ID. The row ID is the current attempt. |
| `spanner_begin` | Current attempt ID, attempt number starting at 1, phase |
| `spanner_attempt` | Current attempt ID, attempt number, outcome |
| `spanner_retry_wait` | Failed attempt number, configured timer delay in microseconds |
| `spanner_retry_start` | Failed attempt number, emitted when the retry timer fires |
| `spanner_finish` | Total attempts, terminal outcome, phase |
| `spanner_lock_wait` | Active transactions in the per-key lock wait queue after the lock attempt, write-lock flag. The key is in `key_hex`. |
| `spanner_get_wait`, `spanner_get_resume`, `spanner_get_abort` | Transaction-local GET index, number of pending GETs when available |
| `spanner_prepare_wait`, `spanner_prepare_recheck`, `spanner_prepare_acquired` | The acquired event has 1 for coordinator or 0 for participant |
| `spanner_abort`, `spanner_commit` | Local transaction outcome. Abort includes the prior transaction-state enum in `a`. |

The row ID is the logical transaction's first attempt ID on benchmark lifecycle events and the current attempt ID on server events. Outcome codes are 0 committed, 1 user abort, 2 system abort, and 3 max retries. The last attempt's status can be a system abort when the retry cap is reached. Phase codes are 0 warmup, 1 measurement, 2 cooldown, and 3 done.

GET wait time ends when the server resumes the GET with the lock or aborts it. Prepare wait time spans from the first lock wait until all locks are acquired or the attempt aborts on that shard. Recheck events expose intermediate wakeups. A separate first-wait-to-outcome metric includes the time between lock acquisition and the shard's commit or abort. Backoff is measured on the client from timer scheduling to the retry callback, with the requested delay available for comparison. Use the directly observed lock-queue depth for contention. The per-attempt, per-shard lock wait total merges overlapping GET and prepare intervals.
