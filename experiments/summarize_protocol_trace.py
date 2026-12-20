#!/usr/bin/env python3
"""Summarize one benchmark run's protocol trace CSVs as JSON."""

import argparse
from collections import Counter, defaultdict, namedtuple
import csv
import json
import math
import sys


Event = namedtuple("Event", "name ns shard replica id a b c key")
FINAL_SEND_EVENTS = {"iocl_final_send", "iocl_final_send_late"}


def read_trace(path):
    with open(path, newline="") as trace:
        header = trace.readline()
        if not header.startswith("# sample_every="):
            raise ValueError("{} is not a protocol trace".format(path))
        metadata = dict(field.split("=", 1) for field in header[2:].split())
        events = [Event(row[0], *map(int, row[1:8]), row[8])
                  for row in trace_rows(trace)]
    return {key: int(value) for key, value in metadata.items()}, events


def trace_rows(trace):
    rows = csv.reader(trace)
    if next(rows) != ["event", "ns", "shard", "replica", "id", "a", "b", "c", "key_hex"]:
        raise ValueError("Unrecognized protocol trace columns")
    yield from rows


def latency_summary(values):
    values = sorted(values)
    return {
        "count": len(values),
        "mean": sum(values) / len(values),
        **{"p{}".format(p): values[math.ceil(p / 100 * len(values)) - 1]
           for p in (50, 95, 99)},
        "max": values[-1],
    }


def add_delta(metrics, name, start, end):
    if start and end and end.ns >= start.ns:
        metrics[name].append(end.ns - start.ns)


def summarize_iocl(events, metrics, histograms, counts, keys):
    operations = defaultdict(dict)
    outgoing = []
    early_first_acks = defaultdict(dict)

    for event in events:
        if event.name == "iocl_early_first_ack":
            early_first_acks[event.shard, event.id].setdefault(event.a, event.ns)
            continue
        if event.name in FINAL_SEND_EVENTS:
            outgoing.append(event)
            continue
        shard = event.a if event.name.startswith("iocl_client_") else event.shard
        stages = operations[shard, event.id]
        if event.name in stages:
            counts["duplicate_stage_events"] += 1
        stages.setdefault(event.name, event)

    for (shard, tag), stages in operations.items():
        ingress = stages.get("iocl_ingress")
        arrival = stages.get("iocl_arrive")
        if ingress or arrival:
            keys[shard][str((ingress or arrival).a)] += 1
        add_delta(metrics, "client_op_ns", stages.get("iocl_client_send"),
                  stages.get("iocl_client_reply"))
        if not arrival:
            continue

        start = ingress or arrival
        counts["admitted"] += 1
        add_delta(metrics, "ingress_to_admission_ns", ingress, arrival)
        add_delta(metrics, "admission_to_persist_ns", arrival, stages.get("iocl_persist"))
        histograms["predecessors"][arrival.b] += 1

        first_acks = stages.get("iocl_first_acks")
        final_acks = stages.get("iocl_final_acks")
        ready = stages.get("iocl_ready")
        poq = stages.get("iocl_poq_enter")
        ordered = stages.get("iocl_ordered")
        can_ack = stages.get("iocl_can_ack")
        replicated = stages.get("iocl_replicated")
        executed = stages.get("iocl_execute")

        if first_acks:
            completion_ns = first_acks.ns
            if not arrival.b:
                completion_ns = start.ns
            elif first_acks.a == 0:
                buffered = early_first_acks.get((shard, tag), {})
                if len(buffered) == arrival.b:
                    completion_ns = max(buffered.values())
            metrics["arrival_to_all_predecessor_acks_ns"].append(max(0, completion_ns - start.ns))
        add_delta(metrics, "arrival_to_can_ack_ns", start, can_ack)
        add_delta(metrics, "poq_dwell_ns", poq, ordered)
        if poq:
            histograms["poq_depth_at_insert"][poq.a] += 1
            histograms["poq_ahead_at_insert"][poq.b] += 1
            histograms["predecessor_acks_at_poq_insert"][poq.c] += 1
            if ready:
                add_delta(metrics, "ready_in_poq_ns", max(poq, ready, key=lambda e: e.ns), ordered)
        elif ordered:
            counts["poq_bypassed"] += 1

        if ordered:
            histograms["fack_send_queue_ahead_at_ordering"][ordered.b] += 1
            histograms["fack_send_queue_depth_at_ordering"][ordered.c] += 1
            add_delta(metrics, "ordering_to_replication_ns", ordered, replicated)
            if ordered.b:
                add_delta(metrics, "fack_send_queue_wait_ns", ordered, can_ack)
        if can_ack:
            counts["can_ack_from_queue" if can_ack.a else "can_ack_at_append"] += 1
            counts["final_ack_sends_from_queue" if can_ack.a else
                   "final_ack_sends_at_append"] += can_ack.b
        if replicated:
            histograms["final_acks_at_replication_commit"][replicated.a] += 1
            histograms["committed_same_key_ahead"][replicated.b] += 1
            add_delta(metrics, "replication_to_execution_ns", replicated, executed)
        if replicated and can_ack and final_acks:
            coordination_ns = max(can_ack.ns, final_acks.ns)
            metrics["coordination_over_replication_ns"].append(max(0, coordination_ns - replicated.ns))
            counts["positive_coordination_overrun"] += coordination_ns > replicated.ns
            metrics["final_acks_minus_replication_ns"].append(final_acks.ns - replicated.ns)
            metrics["can_ack_minus_replication_ns"].append(can_ack.ns - replicated.ns)
            counts["replication_waited_for_incoming_final_acks"] += final_acks.ns > replicated.ns
            counts["replication_waited_for_can_ack"] += can_ack.ns > replicated.ns
            if executed and executed.ns >= max(coordination_ns, replicated.ns):
                metrics["execution_prefix_tail_ns"].append(executed.ns - max(coordination_ns, replicated.ns))
        if not executed:
            counts["admitted_without_execution_event"] += 1

    for send in outgoing:
        source = operations.get((send.shard, send.b), {})
        replication = source.get("iocl_replicated")
        if replication:
            metrics["final_send_minus_sender_replication_ns"].append(send.ns - replication.ns)
        if send.name == "iocl_final_send_late" and source.get("iocl_arrive"):
            counts["final_ack_sends_after_can_ack"] += 1


def union_duration(intervals):
    total = 0
    latest_end = 0
    for start, end in sorted(intervals):
        total += max(0, end - max(start, latest_end))
        latest_end = max(latest_end, end)
    return total


def summarize_spanner(events, metrics, histograms, counts, touches):
    get_waits = {}
    prepare_waits = {}
    retry_waits = {}
    first_wait = {}
    wait_intervals = defaultdict(list)
    shard_outcomes = {}
    active = {}

    for event in events:
        name, tid = event.name, event.id
        if name == "spanner_touch":
            touches.add((tid, event.c, event.a, event.key))
        elif name == "spanner_begin":
            active.setdefault(tid, event)
        elif name == "spanner_attempt":
            histograms["attempt_status"][event.c] += 1
        elif name == "spanner_finish":
            add_delta(metrics, "logical_transaction_ns", active.pop(tid, None), event)
            histograms["terminal_status"][event.b] += 1
            histograms["retries_per_finished_transaction"][event.a - 1] += 1
            histograms["aborts_per_finished_transaction"][event.a - (event.b == 0)] += 1
            if event.b == 0:
                histograms["retries_before_commit"][event.a - 1] += 1
        elif name == "spanner_retry_wait":
            retry_waits[tid, event.a] = event
            metrics["scheduled_backoff_ns"].append(event.b * 1000)
        elif name == "spanner_retry_start":
            add_delta(metrics, "observed_backoff_ns", retry_waits.pop((tid, event.a), None), event)
        elif name == "spanner_lock_wait":
            histograms["active_key_waiters_at_wait"][event.a] += 1
        elif name == "spanner_get_wait":
            get_waits[tid, event.a] = event
            first_wait.setdefault(tid, event)
            histograms["pending_gets_for_transaction"][event.b] += 1
        elif name in ("spanner_get_resume", "spanner_get_abort"):
            outcome = "resumed" if name == "spanner_get_resume" else "aborted"
            start = get_waits.pop((tid, event.a), None)
            if start:
                add_delta(metrics, "get_wait_{}_ns".format(outcome), start, event)
                wait_intervals[tid].append((start.ns, event.ns))
        elif name == "spanner_prepare_wait":
            prepare_waits.setdefault(tid, event)
            first_wait.setdefault(tid, event)
        elif name == "spanner_prepare_recheck":
            counts["prepare_lock_rechecks"] += 1
        elif name in ("spanner_prepare_acquired", "spanner_abort"):
            outcome = "acquired" if name == "spanner_prepare_acquired" else "aborted"
            start = prepare_waits.pop(tid, None)
            if start:
                add_delta(metrics, "prepare_wait_{}_ns".format(outcome), start, event)
                wait_intervals[tid].append((start.ns, event.ns))

        if name in ("spanner_commit", "spanner_abort"):
            outcome = "commit" if name == "spanner_commit" else "abort"
            start = first_wait.pop(tid, None)
            if start:
                add_delta(metrics, "first_wait_to_shard_{}_ns".format(outcome), start, event)
                shard_outcomes[tid] = (outcome, event.ns)

    for tid, (outcome, terminal_ns) in shard_outcomes.items():
        intervals = [(start, min(end, terminal_ns)) for start, end in wait_intervals[tid]]
        if intervals:
            metrics["total_lock_wait_before_shard_{}_ns".format(outcome)].append(union_duration(intervals))

    counts["unfinished_transactions"] += len(active)
    counts["waiting_attempts_without_shard_outcome"] += len(first_wait)
    counts["unfinished_get_waits"] += len(get_waits)
    counts["unfinished_prepare_waits"] += len(prepare_waits)
    counts["unfinished_backoffs"] += len(retry_waits)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("traces", nargs="+", help="CSV trace files from one run")
    args = parser.parse_args()

    metadata = {}
    metrics = defaultdict(list)
    histograms = defaultdict(Counter)
    counts = Counter()
    iocl_keys = defaultdict(Counter)
    spanner_attempt_keys = defaultdict(Counter)
    spanner_transaction_keys = defaultdict(Counter)
    touches = set()

    for path in args.traces:
        info, events = read_trace(path)
        metadata[path] = info
        if info["dropped"]:
            print("{} dropped {} events. Counts and tails are incomplete.".format(path, info["dropped"]),
                  file=sys.stderr)
        summarize_iocl((e for e in events if e.name.startswith("iocl_")),
                       metrics, histograms, counts, iocl_keys)
        summarize_spanner((e for e in events if e.name.startswith("spanner_")),
                          metrics, histograms, counts, touches)

    attempts_by_shard = set()
    transactions_by_shard = set()
    transaction_touches = set()
    for attempt, root, shard, key in touches:
        spanner_attempt_keys[shard][key] += 1
        attempts_by_shard.add((attempt, shard))
        transaction_touches.add((root, shard, key))
    for root, shard, key in transaction_touches:
        spanner_transaction_keys[shard][key] += 1
        transactions_by_shard.add((root, shard))

    print(json.dumps({
        "files": metadata,
        "counts": counts,
        "latencies_ns": {name: latency_summary(values) for name, values in metrics.items()},
        "histograms": histograms,
        "iocl_operations_by_shard": {shard: sum(keys.values()) for shard, keys in iocl_keys.items()},
        "iocl_operations_by_shard_and_key": iocl_keys,
        "spanner_attempts_by_shard": Counter(shard for _, shard in attempts_by_shard),
        "spanner_attempts_by_shard_and_key_hex": spanner_attempt_keys,
        "spanner_transactions_by_shard": Counter(shard for _, shard in transactions_by_shard),
        "spanner_transactions_by_shard_and_key_hex": spanner_transaction_keys,
    }, indent=2, sort_keys=True))


if __name__ == "__main__":
    main()
