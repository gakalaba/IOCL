# Figure 7 results explained

This report covers the six completed Ellis (IOCL_CT) runs and the 14 completed Spanner runs from sweep `20261220T152504804328Z`, plus eight Ellis key-position runs and two Ellis sampling-with-replacement comparison runs. It also describes a proposed straggler benchmark. [Original sweep archive](experiments/printdbg/instrumentation_results), [Key-position runs](experiments/printdbg/key-position-results)

## Setup and how to read these numbers

- The sweep used 10 shards, five replicas per shard, the configured WAN emulation, and one run per configuration. The closed-loop client counts were 320, 80, and 20 at fanouts 1, 4, and 16. This kept the configured number of suboperations across outstanding requests at 320. The actual throughput and queue occupancy varied with completion times.
- The workload used 10 million keys, a load-balanced partitioner, and Zipf alpha 0.80 or 0.99. Each application request or transaction drew distinct keys. All six Ellis runs had 0% reads. Spanner was run at nominal read settings of 0%, 50%, and 90%. [Figure 7 configuration](experiments/configs/recreating_figure_7.json)
- Trace counts are **observed sample counts**. The supplied files all used 1-in-16 sampling and reported zero dropped records. Trace summaries pool the recorded phases. The separate benchmark statistics report successful application requests or transactions during the benchmark's measurement window. The trace and benchmark populations therefore differ. The Ellis suboperation latency and the application-request latency are separate metrics. [Trace schema](experiments/protocol_trace.md)
- Queue depths are snapshots at the named event. Their means are weighted by observed events, so they describe what operations encountered. Time-weighted occupancy would require queue-transition accounting. Durations use one clock domain at a time.

## Ellis / IOCL_CT

### End-to-end latency and the replication baseline

Latencies are p50 / p95 in milliseconds. Application goodput counts successful application requests per second as reported by the benchmark, so it naturally changes with fanout. The server intervals start at admission or ordered-log insertion.

| Zipf | Fanout | Sampled ops | Client suboperation | Application request | App requests/s | Admission → unordered persistence | Ordered insertion → replication commit |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 0.80 | 1 | 4,446 | 289.5 / 482.3 | 289.7 / 462.0 | 1,048.5 | 92.6 / 144.6 | 92.5 / 144.6 |
| 0.80 | 4 | 3,185 | 372.4 / 510.2 | 434.6 / 510.7 | 185.8 | 92.6 / 144.7 | 92.6 / 144.7 |
| 0.80 | 16 | 2,464 | 442.4 / 562.8 | 512.5 / 588.7 | 38.0 | 92.8 / 145.1 | 92.8 / 144.9 |
| 0.99 | 1 | 4,459 | 289.6 / 473.8 | 289.7 / 462.1 | 1,050.6 | 92.5 / 144.7 | 92.5 / 144.6 |
| 0.99 | 4 | 3,090 | 383.5 / 511.7 | 446.1 / 551.0 | 179.5 | 92.6 / 144.7 | 92.6 / 144.7 |
| 0.99 | 16 | 2,200 | 487.4 / 631.3 | 575.4 / 713.1 | 34.4 | 92.9 / 145.0 | 92.8 / 144.9 |

The two replication rounds were stable as fanout increased. At fanout 1, every sampled operation had zero predecessors, bypassed the pending-operation queue (POQ), became eligible to send final ACKs immediately at append, and executed about 2 µs after commit at p95. No successor final ACKs were sent. This is the baseline for the coordination work visible at larger fanouts.

### Queue depth, rank, and waiting time

POQ depth is measured just after insertion and includes the arriving operation. POQ depth and rank are averaged over entrants only. Final-ACK send queue depth is measured after ordered-log insertion and includes the operation if it enqueues. It is averaged over all samples, including zeros. “Ahead” excludes the operation itself. The committed same-key queue holds operations already replicated but still waiting to execute.

| Zipf | Fanout | Entered POQ | Mean POQ depth / ahead (max depth) | Mean final-ACK send depth / ahead (max depth) | Mean committed same-key ahead (max) |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 0.80 | 1 | 0% | — | 0 / 0 (0) | 0 (0) |
| 0.80 | 4 | 64.0% | 1.016 / 0.014 (4) | 0.661 / 0.005 (3) | 0.001 (1) |
| 0.80 | 16 | 91.1% | 1.014 / 0.013 (5) | 0.932 / 0.008 (5) | 0.004 (4) |
| 0.99 | 1 | 0% | — | 0 / 0 (0) | 0 (0) |
| 0.99 | 4 | 69.4% | 1.683 / 0.627 (17) | 0.883 / 0.172 (10) | 0.026 (5) |
| 0.99 | 16 | 90.0% | 1.366 / 0.310 (12) | 1.057 / 0.154 (8) | 0.049 (4) |

The POQ intervals are conditional on entering the POQ. The final-ACK queue wait is conditional on needing promotion and measures the interval from append to `canAck`.

| Zipf | Fanout | POQ dwell mean / p95 | READY in POQ mean / p95 | Promoted from final-ACK queue | Final-ACK queue wait mean / p95 |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 0.80 | 1 | — | — | 0 | — |
| 0.80 | 4 | 94.4 / 203.5 ms | 0.83 ms / 8.3 µs | 16 (0.50%) | 24.1 / 96.9 ms |
| 0.80 | 16 | 125.9 / 223.0 ms | 0.66 ms / 8.6 µs | 12 (0.49%) | 66.0 / 227.2 ms |
| 0.99 | 1 | — | — | 0 | — |
| 0.99 | 4 | 102.1 / 226.5 ms | 12.16 / 111.1 ms | 243 (7.86%) | 40.0 / 146.7 ms |
| 0.99 | 16 | 136.0 / 244.7 ms | 9.99 / 97.0 ms | 186 (8.45%) | 78.1 / 197.7 ms |

At Zipf 0.80, the fraction of POQ entrants with any operation ahead stayed near 1% at both fanouts 4 and 16. POQ entry and total dwell nevertheless went up, consistent with spending more time awaiting predecessor replies before becoming READY. At Zipf 0.99, 15.4% and 10.3% of entrants had another operation ahead. The fraction of entrants spending at least 1 ms already READY fell from 12.9% to 10.1%, while READY p99 was essentially flat at 189.3 and 188.0 ms. Key 0's own mean POQ rank also fell from 5.72 to 3.87. This is consistent with less waiting behind a same-key prefix before append in the fanout-16 sample. It is one observation per setting, and the populations entering the POQ differ. The p95 final-ACK queue wait at Zipf 0.80 and fanout 16 is effectively a maximum of just 12 observations.

### ACK milestones and epsilon

ACK counts show mean received / mean required for the same operations at the named event. “Late send” means the successor request arrived after the source was already eligible to send. Each count describes observed sends attributable to a sampled source operation.

| Zipf | Fanout | Arrival → all predecessor ACKs mean / p95 (ms) | Arrival → canAck mean / p95 (ms) | First ACKs at POQ entry | Final ACKs at replication commit | Final-ACK sends append / promotion / late |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 0.80 | 1 | 0 / 0 | 103.9 / 144.7 | — | 0 / 0 | 0 / 0 / 0 |
| 0.80 | 4 | 133.3 / 288.0 | 164.6 / 288.8 | 0.25 / 2.04 | 1.41 / 1.46 | 4,753 / 28 / 120 |
| 0.80 | 16 | 211.8 / 341.5 | 219.5 / 341.7 | 1.84 / 8.22 | 6.75 / 7.59 | 18,184 / 64 / 15 |
| 0.99 | 1 | 0 / 0 | 103.8 / 144.7 | — | 0 / 0 | 0 / 0 / 0 |
| 0.99 | 4 | 139.1 / 289.2 | 178.0 / 322.2 | 0.29 / 2.01 | 1.41 / 1.54 | 4,016 / 390 / 101 |
| 0.99 | 16 | 211.0 / 341.7 | 234.4 / 372.6 | 1.77 / 8.26 | 6.30 / 7.56 | 14,963 / 1,378 / 19 |

Define per-operation epsilon as `max(0, max(F, C) - R)`, where `F` is arrival of all incoming final ACKs, `C` is local `canAck`, and `R` is ordered replication commit. For commit-to-execution duration, the clock continues through any committed same-key wait and local processing. A zero-predecessor operation has an immediately satisfied incoming ACK requirement.

| Zipf | Fanout | Incoming final ACKs late | Local canAck late | Positive ε | Mean ε, all ops | p95 ε, positive only | Commit → execute p95 |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 0.80 | 1 | 0% | 0% | 0% | 0 ms | — | 1.9 µs |
| 0.80 | 4 | 4.58% | 0.09% | 4.65% | 1.28 ms | 77.1 ms | 17.7 µs |
| 0.80 | 16 | 38.35% | 0.20% | 38.51% | 12.66 ms | 76.3 ms | 67.6 ms |
| 0.99 | 1 | 0% | 0% | 0% | 0 ms | — | 2.0 µs |
| 0.99 | 4 | 12.46% | 1.42% | 13.75% | 6.43 ms | 139.3 ms | 50.7 ms |
| 0.99 | 16 | 53.73% | 3.14% | 55.50% | 40.54 ms | 204.8 ms | 163.4 ms |

Both late gates can occur on an operation. Conditional epsilon p95 comes from joining the three milestones within each leader trace and retaining only positive overruns. At Zipf 0.80, the proportion of positive overruns rose sharply from fanout 4 to 16, while their conditional p95 stayed near 76–77 ms. At Zipf 0.99 both frequency and size rose. Among fanout-16 operations with exactly 15 predecessors, 70% and 89% recorded positive epsilon at Zipf 0.80 and 0.99 respectively.

At Zipf 0.99 the median `F - R` moved from −92.6 ms to +5.1 ms between fanouts 4 and 16, while median `C - R` stayed near −93 ms. Incoming ACKs were the late gate in 385 of 425 and 1,182 of 1,221 positive overruns. This identifies the direct gate at the receiver. Upstream ordering, queueing, or network delivery can contribute to that gate. On the sender's own clock, the p95 final-ACK send time was 61.8 ms before its own replication commit at fanout 4 and 38.6 ms before at fanout 16 for Zipf 0.99. That offset describes overlap at the source. The receiver's `F - R` describes the actual overrun at the destination.

READY wait and epsilon occur on opposite sides of ordered replication. **READY wait ends at ordered-log insertion. Epsilon starts at replication commit if an ACK gate remains open.** At Zipf 0.99, fanout 16 had a lower READY-wait p95 and a higher epsilon because more operations were still waiting for incoming final ACKs when replication finished. Application-level latency includes all of these stages and uses completion of the whole request.

### Key skew, shard balance, and position

| Zipf | Fanout | Sampled ops per shard, min–max | Key 0 of all sampled ops | Key 0 of shard 0 ops | Key 0 among sampled first ops |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 0.80 | 1 | 434–460 | 0.90% | 8.9% | 40/4,446 (0.90%) |
| 0.80 | 4 | 312–329 | 0.72% | 7.2% | 6/847 (0.71%) |
| 0.80 | 16 | 233–257 | 0.85% | 8.3% | 1/142 (0.70%) |
| 0.99 | 1 | 431–473 | 5.23% | 49.3% | 233/4,459 (5.23%) |
| 0.99 | 4 | 301–315 | 5.40% | 54.2% | 46/739 (6.22%) |
| 0.99 | 16 | 193–237 | 4.09% | 46.6% | 9/142 (6.34%) |

For the first draw from 10 million keys, the theoretical rank-1 probabilities are 0.825% and 5.54%. Later slots are conditional draws without replacement, so the pooled operation frequency can change with fanout even at fixed alpha. The workload enforces uniqueness for both protocols. Among 2,210 sampled IOCL_CT requests with at least two observed operations, zero showed a duplicate. The workload code gives the guarantee for operations outside the sample. [Microbenchmark key generation](src/store/benchmark/async/micro/micro_client.cc), [Zipf selector](src/store/benchmark/async/common/zipf_key_selector.cc)

The partitioner spreads estimated Zipf load across shards while keeping a key on one shard. The overall counts were balanced even though key 0 made up roughly half of shard 0's work at alpha 0.99. At fanouts 4 and 16, key 0 accounted for every sampled final-ACK queue promotion on shard 0 (95 and 50), although shard 0 received only 10.0% and 8.8% of all sampled operations. This directly identifies a same-key serialization cost. CPU attribution requires per-leader or per-core utilization, scheduling lag, and replication or coordination message-rate measurements. Request counts alone measure one part of a leader's load. [Load-balanced partitioner](src/store/common/partitioner.h)

At fanout 16 and Zipf 0.99, the positions of the 90 sampled key-0 operations were as follows. Their issue positions were cross-checked against the predecessor counts.

| Issue positions | Key 0 sightings in order |
| --- | --- |
| 1–4 | 9, 7, 8, 6 |
| 5–8 | 5, 7, 5, 5 |
| 9–12 | 8, 4, 4, 4 |
| 13–16 | 2, 5, 8, 3 |

Key 0 was first in 10.0% of its appearances and last in 3.3%. It was spread across all 16 positions, with 52/90 in the first half. The unmanipulated run therefore averages over many placements. The small sample leaves the exact shape of the position distribution uncertain.

### Controlled follow-ups

Run these commands from the repository root after any active sweep finishes.

```sh
python3 figure7_sweep.py --experiment key-position --dry-run
python3 figure7_sweep.py --experiment key-position
python3 figure7_sweep.py --experiment replacement
```

The position command schedules eight runs at Zipf 0.99. Fanout 4 uses as-drawn, position 1, position 2, and position 4. Fanout 16 uses as-drawn, position 1, position 8, and position 16. The launcher builds the current checkout and labels the outputs by arm. A fixed per-client workload seed preserves each client's generated key-set sequence, and all other keys keep their relative order. Closed-loop arms can complete different lengths of that sequence. Report whole-run performance and use a matched request prefix for a key-set-controlled secondary comparison. A key moved to first can affect every later operation through predecessor ACKs. A key moved to last depends on the others and has no later operation within that request. Compare application-request latency as well as POQ, send-queue, and epsilon distributions, ideally separating requests that contain key 0 from requests that do not.

The replacement command compares sampling without replacement and with replacement at fanout 16 and alpha 0.99. The two arms use keys in draw order. [Sweep launcher](figure7_sweep.py), [Follow-up instructions](experiments/protocol_trace.md#figure-7-workload-follow-ups)

Both follow-ups set `--workload_seed=1`. The microbenchmark combines that value with a client-specific ID to pre-generate a repeatable sequence of key draws. Before this flag, the key generator used the benchmark RNG, which mixed in the wall-clock time at client startup. Omitting the flag or setting it to zero keeps that behavior. The flag controls the realization of the configured Zipf workload. A seeded rerun can encounter different bursts of hot-key requests, and timing and completion counts can still vary. The original pre-instrumentation measurements retain their original workload and key draws. [Original benchmark RNG](src/store/benchmark/async/bench_client.cc#L87), [Seeded key generation](src/store/benchmark/async/micro/micro_client.cc#L71)

### Key-position experiment results

Putting key 0 first gave the highest measured application goodput and lowest application-request p95 at both fanouts. The end-to-end changes were modest. The traces showed a clearer change in which operations waited for final ACKs and how long READY operations stayed in the POQ.

All eight runs used 0% reads, Zipf 0.99, and distinct keys within each request. Within a fanout, the runs used the same seeded per-client sequence of key sets. In **as drawn**, clients issued keys in the order the sampler drew them. In the other runs, requests that contained key 0 moved it to the indicated one-based issue position, preserving the order of the other keys. The raw traces confirm the intended position in every sampled key-0 operation in the forced-position runs. The two as-drawn runs observed key 0 in every slot. At fanout 4 its counts by slot were 38, 36, 45, and 24. At fanout 16 the counts ranged from 2 to 9, with 48 of 81 sightings in the first half. [Key-position run archive](experiments/printdbg/key-position-results)

Application goodput and latency come from the measurement-window benchmark statistics. The operation sample includes warmup and cooldown, uses 1-in-16 sampling, and has zero reported trace drops in every run. The epsilon tail column uses only operations with positive epsilon. READY p95 is conditional on entering the POQ. [Latency CDF for all eight runs](experiments/printdbg/key-position-results/key-position-cdf.png), [CDF plotting script](experiments/printdbg/key-position-results/key-position-cdf.gpi)

| Fanout | Key 0 position | Sampled ops | App requests/s | App p50 / p95 / p99 (ms) | Ops with ε > 0 | p95 ε, positive only (ms) | READY wait p95 (ms) |
| ---: | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 4 | As drawn | 3,080 | 180.1 | 440.9 / 545.5 / 599.3 | 12.2% | 149.8 | 102.6 |
| 4 | 1 | 3,113 | 182.6 | 440.4 / 531.5 / 586.6 | 7.3% | 131.4 | 36.1 |
| 4 | 2 | 3,091 | 181.0 | 440.6 / 540.2 / 594.5 | 11.0% | 145.0 | 90.1 |
| 4 | 4 | 3,046 | 178.5 | 449.0 / 555.9 / 611.5 | 9.1% | 136.8 | 103.8 |
| 16 | As drawn | 2,209 | 34.59 | 566.8 / 701.5 / 773.1 | 52.5% | 193.7 | 90.6 |
| 16 | 1 | 2,256 | 35.33 | 562.6 / 690.7 / 745.1 | 46.4% | 180.1 | 60.6 |
| 16 | 8 | 2,158 | 33.75 | 587.3 / 730.7 / 794.6 | 54.6% | 216.5 | 95.5 |
| 16 | 16 | 2,203 | 34.63 | 565.4 / 706.0 / 767.8 | 48.2% | 191.3 | 101.6 |

- **Fanout 4.** Moving key 0 from as drawn to first lowered application p95 by **13.9 ms (2.6%)** and raised goodput by **1.4%**. Positive epsilon fell from 12.2% to 7.3%, and READY-wait p95 fell from 102.6 to 36.1 ms. Putting key 0 last produced fewer positive overruns than as drawn, alongside an application p95 about 10.4 ms higher.
- **Fanout 16.** Moving key 0 from as drawn to first lowered application p95 by **10.8 ms (1.5%)** and raised goodput by **2.2%**. Positive epsilon fell from 52.5% to 46.4%, and READY-wait p95 fell from 90.6 to 60.6 ms. Position 8 had the highest application p95 at 730.7 ms. Position 16 was close to as drawn at 706.0 ms.
- **What changed on key 0 itself.** With key 0 first, it has zero predecessors within the request. None of the 144 sampled key-0 operations at fanout 4 or the 88 at fanout 16 needed final-ACK queue promotion or recorded positive epsilon. Those are key-specific trace counts. The position-1 runs completed 9,393 and 1,818 whole application requests in the measurement window, respectively. With key 0 last, 105 of 144 sampled key-0 operations at fanout 4 and 58 of 83 at fanout 16 needed promotion. Both replication rounds stayed near 145 ms at p95 across all eight runs.

Issue position changed how the hot operation waited and how delays could reach its successors. The application finishes when its slowest operation completes, and that operation's latency includes time both before and after replication. The application results showed no consistent improvement from moving the hot key progressively later. With one run per position and different numbers of requests completed under closed-loop load, the observed few-percent changes in application p95 and goodput are descriptive. Repeated runs would establish how stable those differences are.

### Sampling without replacement versus with replacement

Figure 7 already sampled **without replacement** using `client_wo_replacement: true`. The follow-up reran that baseline with the explicit workload seed and compared it with independent Zipf draws **with replacement**. At fanout 16, without replacement gives 16 distinct keys per request. Requests can still revisit the same key across time, and multiple keys in a request can share a shard. With replacement, any of the 16 draws can repeat a key already selected for that request. Each draw still becomes its own suboperation. [Figure 7 configuration](experiments/configs/recreating_figure_7.json#L96), [Microbenchmark key generation](src/store/benchmark/async/micro/micro_client.cc)

Both runs used Ellis, fanout 16, Zipf 0.99, 0% reads, and 20 closed-loop clients. Each has 70 trace files, 1-in-16 sampling, and zero reported trace drops. Application latency and goodput come from the benchmark's measurement window. Queue and ACK measurements use the sampled operations across the recorded phases. [Without-replacement run](experiments/printdbg/figure7-replacement-ellis-iocl_ct-reads0-fanout16-zipf0.99-clients20-unique-keys-20261220T182130309850Z/trace-summary.json), [With-replacement run](experiments/printdbg/figure7-replacement-ellis-iocl_ct-reads0-fanout16-zipf0.99-clients20-with-replacement-20261220T182130309850Z/trace-summary.json)

| Metric | Without replacement | With replacement |
| --- | ---: | ---: |
| Completed application requests | 1,775 | 1,766 |
| Application requests/s | 34.40 | 34.18 |
| Application latency p50 / p95 / p99 (ms) | 571.8 / 715.9 / 768.3 | 574.6 / 713.6 / 791.9 |
| Sampled operations | 2,195 | 2,173 |
| Key 0 share of sampled operations | 81/2,195 (3.69%) | 127/2,173 (5.84%) |
| Ordered insertion → replication commit p95 | 145.0 ms | 145.0 ms |
| Arrival → all first-round ACKs p95 | 341.7 ms | 341.4 ms |
| Arrival → `canAck` p95 | 375.7 ms | 401.1 ms |

| Queue or coordination metric | Without replacement | With replacement |
| --- | ---: | ---: |
| Entered POQ | 90.1% | 91.4% |
| POQ depth mean / max, among entrants | 1.36 / 12 | 1.64 / 18 |
| Mean operations ahead at POQ insertion, among entrants | 0.31 | 0.58 |
| READY wait p95, among POQ entrants | 91.6 ms | 104.3 ms |
| Final-ACK send queue depth mean / max, all operations | 1.07 / 9 | 1.26 / 15 |
| Promoted from `fackSendQ`, all operations | 189 (8.61%) | 266 (12.24%) |
| Key 0 mean operations ahead in `fackSendQ` | 1.73 | 3.44 |
| Key 0 promoted from `fackSendQ` | 50/81 (61.7%) | 99/127 (78.0%) |
| Key 0 send-queue wait p95, among promoted | 152.1 ms | 197.9 ms |
| Operations with ε > 0 | 53.44% | 55.91% |
| Mean ε across all sampled operations | 37.70 ms | 40.88 ms |
| p95 ε, positive overruns only | 202.0 ms | 198.1 ms |

**The main change was deeper hot-key queues and more frequent coordination overruns.** Key 0 had about twice as many operations ahead in `fackSendQ`, and its p95 wait among promoted operations rose by about 46 ms. The fraction of all operations with positive ε rose by 2.47 percentage points. Mean ε increased by 3.18 ms, while the p95 among positive overruns stayed close.

To locate the extra delay at the receiving leader, let `R` be replication commit, `F` be incoming final-ACK completion, and `C` be local `canAck`. The two time contributions in the table sum to ε for each operation. Means include zeros.

| Receiving-leader measurement | Without replacement | With replacement |
| --- | ---: | ---: |
| Only incoming final ACKs late | 1,096 | 1,096 |
| Only local `canAck` late | 35 | 60 |
| Both late | 42 | 59 |
| Mean incoming overrun, `max(0, F - R)` | 36.59 ms | 39.12 ms |
| Mean extra local overrun, `max(0, C - max(F, R))` | 1.11 ms | 1.76 ms |

Longer local send-queue waits explain part of the increase in how often an operation overruns replication. Most of the increase in **mean ε** appears as later incoming ACK completion at the receiver. Those ACKs can carry delay from a predecessor's `fackSendQ`. Establishing the upstream contribution would require matching the ACK that completed the receiver's gate to the predecessor's send and queue history.

**Application-level changes were modest in this pair of runs.** Goodput fell about 0.7%, application p95 stayed within 2.4 ms, and application p99 rose 23.6 ms. The queueing changes are clearer than the differences in throughput or application p95. There is one run per arm.

In the partial raw traces, zero of 595 without-replacement requests with at least two observed suboperations showed a repeated key. Five of 572 with-replacement requests did, four on key 0. These counts are lower bounds on observed repeats because unsampled suboperations can hide duplicates. Independent draws at this alpha and fanout give a theoretical probability of about 22% that key 0 occurs at least twice in a request. Sampling with replacement changes both within-request repetition and the pooled frequency of hot keys, as the increase in key 0's share shows. Isolating repetition alone would require matching aggregate key frequencies across arms.

## Spanner

### Coverage and curation

The archive contains 14 completed runs with a `trace-summary.json` in each run directory. Coverage includes all six 0%-read settings, all six 50%-read settings, and both fanout-1 90%-read settings. The four 90%-read settings at fanouts 4 and 16 remain absent from the archive. The 0%-read, fanout-1, Zipf-0.99 run has 329 of its expected 330 trace files because client `client-0-0` process slot 32 has no collected trace. The other 13 runs have the expected client count plus ten traced shard leaders. Every collected file used 1-in-16 sampling and reported zero trace drops. [Spanner run archive](experiments/printdbg/instrumentation_results/spanner), [Summary for the run with 329 files](experiments/printdbg/instrumentation_results/spanner/figure7-spanner-reads0-fanout1-zipf0.99-clients320-20261220T152504804328Z/trace-summary.json)

The latency and goodput table uses the benchmark's `out/stats.json`. Retry chains, wait durations, and transaction touches come from the archived `trace-summary.json` files. Lock waits attributed to key 0 and the observed read mix come from the raw trace CSVs.

The client sample unit is a logical transaction and all its attempts. The server samples individual attempts. Consequently, per-shard wait events and tracked client retries describe related populations but cannot be divided by one another to estimate a probability. The trace includes terminal failures and warmup/cooldown, while the independent benchmark CDF covers successful transactions in its measurement window. Success-only goodput is the benchmark's logical transactions per second. [Spanner trace schema](experiments/protocol_trace.md#spanner)

### Latency, goodput, and retry chains

| Nominal reads | Zipf | Fanout | Sampled finished | Successful txn p50 / p95 / p99 (ms) | Commits/s | Finished with retry | Committed after retry | Terminal failures | Aborts per finished txn mean / max |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 0% | 0.80 | 1 | 3,464 | 298.1 / 562.4 / 707.7 | 763.6 | 35 (1.0%) | 31 | 4 | 0.14 / 20 |
| 0% | 0.80 | 4 | 317 | 530.9 / 4,206.8 / 22,227.8 | 60.4 | 19 (6.0%) | 18 | 1 | 0.51 / 19 |
| 0% | 0.80 | 16 | 78 | 657.6 / 3,106.5 / 3,706.9 | 18.7 | 1 (1.3%) | 1 | 0 | 0.01 / 1 |
| 0% | 0.99 | 1 | 636 | 346.1 / 15,966.3 / 47,686.8 | 89.5 | 61 (9.6%) | 46 | 16 | 1.55 / 31 |
| 0% | 0.99 | 4 | 49 | 914.7 / 38,874.8 / 44,916.4 | 7.1 | 28 (57.1%) | 26 | 2 | 8.24 / 28 |
| 0% | 0.99 | 16 | 15 | 7,399.5 / 9,244.2 / 9,765.5 | 2.7 | 2 (13.3%) | 2 | 0 | 0.20 / 2 |
| 50% | 0.80 | 1 | 4,320 | 297.9 / 562.2 / 586.3 | 1,063.5 | 9 (0.2%) | 9 | 0 | 0.003 / 4 |
| 50% | 0.80 | 4 | 523 | 530.6 / 862.3 / 2,829.0 | 131.1 | 0 (0.0%) | 0 | 0 | 0.00 / 0 |
| 50% | 0.80 | 16 | 96 | 657.2 / 2,427.6 / 3,534.1 | 22.7 | 3 (3.1%) | 3 | 0 | 0.03 / 1 |
| 50% | 0.99 | 1 | 2,941 | 334.0 / 1,323.1 / 3,421.0 | 701.7 | 173 (5.9%) | 173 | 0 | 0.24 / 14 |
| 50% | 0.99 | 4 | 223 | 666.6 / 5,655.5 / 8,722.6 | 47.4 | 19 (8.5%) | 19 | 0 | 0.36 / 10 |
| 50% | 0.99 | 16 | 19 | 4,174.4 / 6,530.5 / 7,181.8 | 5.0 | 3 (15.8%) | 3 | 0 | 0.21 / 2 |
| 90% | 0.80 | 1 | 4,404 | 297.8 / 562.1 / 586.2 | 1,083.6 | 0 (0.0%) | 0 | 0 | 0.00 / 0 |
| 90% | 0.99 | 1 | 4,356 | 297.3 / 562.2 / 586.2 | 1,076.5 | 12 (0.3%) | 12 | 0 | 0.01 / 6 |

### Server lock waits and client retry backoff

Depth is the number of active per-key waiters observed on lock attempts that returned WAIT. These are lock-attempt snapshots. Read-for-update can emit two lock snapshots, and several GETs in one transaction can wait in parallel. A resumed or aborted GET is one wait episode. The shard-commit wait total merges overlapping intervals for a given attempt on a given shard. Backoff is measured on the client from scheduling to timer execution. All times are milliseconds.

| Nominal reads | Zipf | Fanout | Per-key waiters mean / max | GET resumed n, p50 / p95 | GET aborted n, p50 / p95 | Shard-commit lock wait p95 | Retries started n, backoff p50 / p95 |
| --- | --- | --- | --- | --- | --- | --- | --- |
| 0% | 0.80 | 1 | 9.43 / 22 | 113, 150.7 / 417.6 | 375, 84.1 / 184.1 | 422.1 | 475, 313.9 / 2,500.1 |
| 0% | 0.80 | 4 | 4.87 / 12 | 72, 148.6 / 663.0 | 159, 150.7 / 401.4 | 1,245.6 | 162, 185.8 / 1,968.8 |
| 0% | 0.80 | 16 | 2.88 / 8 | 40, 1,096.9 / 2,744.8 | 1, 113.4 / 113.4 | 2,744.8 | 1, 50.1 / 50.1 |
| 0% | 0.99 | 1 | 15.47 / 37 | 177, 152.7 / 666.7 | 1,065, 83.2 / 185.2 | 1,227.6 | 970, 530.3 / 2,500.2 |
| 0% | 0.99 | 4 | 5.30 / 17 | 131, 120.7 / 642.0 | 283, 115.9 / 278.7 | 2,490.7 | 402, 408.0 / 2,500.1 |
| 0% | 0.99 | 16 | 3.80 / 14 | 50, 5,730.4 / 8,208.4 | 10, 56.1 / 217.3 | 8,208.4 | 3, 50.1 / 65.1 |
| 50% | 0.80 | 1 | 2.58 / 9 | 81, 175.4 / 537.8 | 21, 87.5 / 188.8 | 537.8 | 13, 50.1 / 110.0 |
| 50% | 0.80 | 4 | 4.16 / 19 | 31, 892.1 / 3,036.8 | — | 3,036.8 | — |
| 50% | 0.80 | 16 | 2.05 / 6 | 36, 560.2 / 2,405.7 | 1, 214.4 / 214.4 | 2,405.7 | 3, 50.1 / 50.1 |
| 50% | 0.99 | 1 | 14.93 / 81 | 405, 213.4 / 1,361.4 | 860, 80.8 / 206.1 | 1,405.1 | 707, 84.6 / 408.0 |
| 50% | 0.99 | 4 | 9.52 / 44 | 103, 1,766.9 / 4,999.4 | 80, 121.6 / 301.8 | 5,197.1 | 80, 110.0 / 408.0 |
| 50% | 0.99 | 16 | 4.51 / 14 | 67, 3,214.0 / 5,756.3 | 18, 75.9 / 1,035.6 | 5,890.4 | 4, 50.1 / 65.1 |
| 90% | 0.80 | 1 | 2.16 / 4 | 11, 231.0 / 684.0 | — | 684.0 | — |
| 90% | 0.99 | 1 | 9.63 / 46 | 28, 213.8 / 687.3 | 38, 77.2 / 272.9 | 687.3 | 32, 65.1 / 142.9 |

### Key skew and observed read mix

The shard range counts distinct sampled logical transactions touching each shard. A transaction can contribute to multiple shards. A key touch is deduplicated within each logical transaction. Lock-wait share uses wait snapshots from shard leaders. Observed GET fraction uses traced distinct-key accesses issued on the initial attempt, including accesses observed on attempts that aborted early.

| Nominal reads | Zipf | Fanout | Txn touches per shard min–max | Key 0 / shard 0 txn touches | Key 0 / all lock-wait snapshots | Observed first-attempt GETs |
| --- | --- | --- | --- | --- | --- | --- |
| 0% | 0.80 | 1 | 309–369 | 34/352 (9.7%) | 870/976 (89.1%) | 0.0% |
| 0% | 0.80 | 4 | 95–127 | 6/104 (5.8%) | 266/462 (57.6%) | 0.0% |
| 0% | 0.80 | 16 | 60–68 | 12/68 (17.6%) | 26/82 (31.7%) | 0.0% |
| 0% | 0.99 | 1 | 45–78 | 35/78 (44.9%) | 1774/2484 (71.4%) | 0.0% |
| 0% | 0.99 | 4 | 13–22 | 13/22 (59.1%) | 448/828 (54.1%) | 0.0% |
| 0% | 0.99 | 16 | 11–15 | 6/11 (54.5%) | 14/120 (11.7%) | 0.0% |
| 50% | 0.80 | 1 | 405–451 | 30/443 (6.8%) | 76/186 (40.9%) | 40.9% |
| 50% | 0.80 | 4 | 158–198 | 17/192 (8.9%) | 22/50 (44.0%) | 62.1% |
| 50% | 0.80 | 16 | 74–81 | 7/74 (9.5%) | 12/63 (19.0%) | 40.6% |
| 50% | 0.99 | 1 | 246–322 | 142/304 (46.7%) | 1142/2355 (48.5%) | 47.3% |
| 50% | 0.99 | 4 | 68–84 | 41/76 (53.9%) | 120/313 (38.3%) | 63.2% |
| 50% | 0.99 | 16 | 12–18 | 12/17 (70.6%) | 29/140 (20.7%) | 57.9% |
| 90% | 0.80 | 1 | 402–479 | 29/409 (7.1%) | 8/19 (42.1%) | 92.6% |
| 90% | 0.99 | 1 | 405–459 | 230/441 (52.2%) | 50/118 (42.4%) | 97.4% |

Across the four nominal 50%-read configurations at fanout 4 or 16, the trace had 861 fully observed initial attempts and 0 that mixed GET and GET-for-update within an attempt. The microbenchmark calls `srand(time(0))` on each issued operation, so operations issued in the same second on different clients can select the same access type. Treat the results as nominal read settings with time-correlated access types and avoid treating the 50% arm as an independently mixed workload. [Transaction workload code](src/store/benchmark/async/micro/big_transaction.cc#L53)

### Trends at fixed skew

- **0% reads, Zipf 0.80.** Successful transaction median rose from **298 ms to 531 ms to 658 ms**. The p95 was **562 ms, 4.21 s, and 3.11 s**. Fanout 4 showed many more retry chains than fanout 16 (19 of 317 finished versus 1 of 78). The sampled per-key depth dropped further by fanout 16, while the median resumed GET wait increased to **1.10 s**. A smaller number of contenders per snapshot can coexist with longer holds. These runs also moved from 320 to 80 to 20 concurrent application requests.
- **0% reads, Zipf 0.99.** This is the sharpest separation of failure modes. At fanout 4, **28/49** sampled finished transactions retried and 404 attempt outcomes were system aborts. Successful p95 was **38.87 s**. At fanout 16, **2/15** sampled finished transactions retried, yet the median successful transaction reached **7.40 s** and the median resumed GET wait was **5.73 s**. The median scheduled backoff was just **50 ms** in that fanout-16 sample. That points to waiting on locks as a major part of the observed delay in that cell, alongside the smaller sample. The fanout-16 p95 fell relative to fanout 4 even as median latency rose and goodput fell from **7.1 to 2.7 commits/s**. Fewer retry outliers and a much slower typical transaction can occur together.
- **50% reads, Zipf 0.80.** The successful median still increased from **298 to 531 to 657 ms**, but retries were sparse in the samples. At fanout 4 all 523 tracked transactions finished with zero retries. The GET wait sample still had a **3.04 s** p95 among resumed waits. Those are conditional wait episodes alongside many accesses that proceeded immediately. At fanout 16 the transaction p95 rose to **2.43 s**, versus **0.86 s** at fanout 4.
- **50% reads, Zipf 0.99.** The successful median rose from **334 ms to 667 ms to 4.17 s**. Resumed GET wait medians rose from **213 ms to 1.77 s to 3.21 s**. The observed GET share varied substantially between cells, so some of the change can reflect which access types were actually issued during each run.
- **90% reads.** At fanout 1 the two skew settings were close on the successful CDF, about **297–298 ms at p50 and 562 ms at p95**. The Zipf 0.99 trace still had more lock-wait events and retries than Zipf 0.80. The available sample has no cross-fanout comparison at this read setting.

No sampled prepare-wait interval or prepare recheck was reported in these runs. The visible lock queueing is in the GET/GET-for-update path. For example, the 0%-read, Zipf-0.99, fanout-16 sample had p95 **8.21 s** of merged lock waiting on attempts that proceeded to shard commit and p95 **8.95 s** from their first wait to the shard's commit. Those measures are shard-local. Adding them across concurrently accessed shards would overcount elapsed transaction time. GETs that aborted typically left their waits faster than successful queued GETs in the write-heavy high-skew run. Client retry backoff adds a separate delay. At 0% reads, Zipf 0.99, and fanout 4, the scheduled and observed backoff p95 were both about 2.5 s, consistent with the configured cap.

### What compares cleanly across the protocols

Compare the 0%-read application-request and committed-transaction results at the same fanout and skew. Under alpha 0.99, Ellis application-request p95 was **462 ms, 551 ms, and 713 ms** at fanouts 1, 4, and 16. The corresponding Spanner successful-transaction p95 values were **15.97 s, 38.87 s, and 9.24 s**. At fanout 4, Ellis also completed **179.5 app requests/s** versus **7.1 Spanner commits/s** under this configured closed-loop load. IOCL_CT executes related operations as linearizable individual operations, while Spanner commits atomic multi-key transactions. The figures characterize the end-to-end cost of those two workload paths. The traces identify different gates behind that cost, with ACK overlap and key-local ordering in Ellis and lock waits and retry chains in Spanner.

## Proposed IOCL_CT straggler benchmark

The useful distinction is **which dependency becomes late**. A slow replica can change the time replication commits. A slow predecessor leader or coordination message can change the arrival time of final ACKs. If replication itself gets slower, measured epsilon can *shrink* while application latency grows, because the later replication finish leaves more time for ACKs to arrive. Report end-to-end latency and both underlying milestones for every arm.

| Arm | Where to inject delay | Main question | Expected diagnostic |
| --- | --- | --- | --- |
| No injected delay | Existing Figure 7 WAN and placement | How much delay and tail variation exists already? | Baseline replication stages, signed ACK slack, queue depths, goodput, CPU and scheduling lag |
| One slow follower | One follower's replication path for one shard, with the leader and other followers unchanged | Can the leader finish a quorum without that follower, and does it change which followers determine the quorum? | Compare unordered and ordered quorum times. Record responding replica IDs and the quorum-closing reply. Include a follower that is usually on the quorum path and one that rarely is. |
| Slow quorum path | Delay enough follower paths on one shard that a delayed response is needed, or target the measured quorum-closing path | How sensitive is each replication phase when a straggler lies on the winning quorum path? | Longer admission-to-persist or order-to-commit. Epsilon may be smaller on the delayed shard and larger on successor shards. |
| First-round coordination straggler | Delay only first-round predecessor replies on a selected edge | How much of the extra time can overlap unordered persistence, and when does it delay ordering? | Arrival-to-first-ACK completion and POQ dwell rise. READY residence can stay flat if the operation spends the added time waiting to become READY. |
| Final-ACK straggler | Delay only final-ACK delivery from one predecessor leader to successor leaders | Where does the overlap window run out, and how far does the delay propagate? | For isolated messages, local replication timing should stay near baseline. The signed `F - R` distribution should move right. Same-key final-ACK queues can propagate the effect downstream. |
| Slow leader or host | Add controlled leader CPU contention or scheduling delay, separately on the shard hosting key 0 and on a comparison shard | How does whole-process contention affect each protocol stage? | Leader scheduler lag, event-loop processing time, and multiple stage latencies may rise together. Compare key 0 against other keys on that same leader and against other leaders. |

The implementation initializes its follower acknowledgment threshold to `QuorumSize() - 1` in both replication rounds. In the five-replica configuration, a leader needs two follower acknowledgments. A follower commonly in the first two can still be replaced by a faster third reply, so measure which reply closed each quorum before interpreting the slow-follower arm. The first- and second-round coordination handlers and the replication handlers are separate code paths. [IOCL_CT replica stages](src/replication/iocl_ct/replica.cc)

### Suggested first experiment

1. **Start with typed final-ACK delay.** Run the seeded, distinct-key, alpha-0.99 workload at fanouts 4 and 16. Use 0, 25, 75, and 150 ms of *additional one-way delay* on one selected predecessor-to-successor edge. The steps bracket the roughly 72–145 ms replication timing range in the current topology and sample the slack distribution at several points. The relevant slack for a specific operation is its observed `R - F`, not one cluster-wide WAN delay.
2. **Separate hot-key exposure from shard exposure.** Hold topology fixed. Compare targeted final-ACK delay for key-0 operations on shard 0, targeted delay for other operations on shard 0, and delay on another leader with similar baseline WAN latency. If a typed hook can select the source key, use it for the first two arms. For the key-0 cohort, first-versus-last positions test whether reducing the number of downstream successors changes the propagation. Keep the untouched requests in the run and report them as a separate cohort.
3. **Test persistent and bursty stragglers separately.** Use a persistent delay first to establish the mechanism. Then inject delay on a deterministic subset of eligible messages, for example 1% and 5%, and separately inject brief bursts. Log the intended delay, actual release time, message class, source and destination, and operation tag. Pair runs by workload and injection seeds and use multiple run pairs. Preserve the per-path ordering guarantees of the original transport when constructing a delay queue.
4. **Use separate controls for network and CPU.** The existing WAN launcher shapes by peer IP, so a peer-level change can delay replication and coordination together. That is useful for a host or link straggler. Use a message-type-aware timer or transport queue for an isolated first-ACK or final-ACK intervention. Avoid sleeping inside the leader's message handler because that stalls unrelated operations. Use per-core utilization, process CPU time, run-queue or scheduling lag, and event-loop timer lag to characterize a separate CPU straggler arm. Replica and client placement should stay fixed across that comparison. [Existing WAN shaping](experiments/utils/remote_util.py)
5. **Report timing and load together.** Record application-request and operation latency p50/p95/p99, application goodput, both replication stages, first-ACK completion, READY wait, final-ACK send-queue depth and wait, `F - R`, `C - R`, and epsilon frequency and conditional p95. Break results down by directly delayed operations, their successors, and unexposed operations. Also report timeouts, incomplete traces, and any view change separately. Closed-loop runs can reduce their offered rate as latency rises. A matched fixed-offered-rate arm can measure backlog at the same arrival rate once the generator is verified to issue requests independently of completions.

As a simple check on the injection, for one final ACK that determines `F`, adding delay `d` should give `max(0, max(F + d, C) - R)` if all other milestones stay fixed. For an operation whose local `canAck` already precedes commit, the positive overrun starts once the added delay exceeds its original final-ACK slack. Departures from that check can reveal dependency propagation, queueing, or a change in the replication timeline. Keep the clean message-delay runs below timeout and failover regimes first. A recovery or leader replacement experiment would answer a separate question.

## Reproducing trace summaries

Run the analyzer once per completed subrun. The recursive pattern below picks up client and server CSVs for repetition zero. The sweep destinations contain an extra nesting level for the generated configuration.

```bash
run="experiments/printdbg/<saved-subrun>"
shopt -s globstar
python3 experiments/summarize_protocol_trace.py \
  "$run"/**/out/*/*-trace-0.*.csv > trace-summary.json
```

The additional IOCL_CT checks in this report joined stage rows by shard and operation tag, keeping clock deltas within a leader file. The conditional epsilon table retained positive overruns only. The Spanner client read-mix check grouped `spanner_touch` events by attempt, kept initial attempts, and used full distinct-key sets when checking whether an attempt mixed access types. Source key 0 appears as `0000000000` in the benchmark and as an integer in the IOCL_CT trace.

