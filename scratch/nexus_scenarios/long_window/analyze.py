#!/usr/bin/env python3
"""Aggregate Nexus traces into process, phase, per-port and 100-us summaries."""
import argparse
import csv
import json
import re
import sys
from bisect import bisect_right
from collections import Counter, defaultdict
from pathlib import Path
from statistics import mean

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from generate_scenarios import read_csv
from parse_metrics import collect_tasks, percentile

US = 1_000_000
MS = 1000 * US
INITIAL_CREDIT = 400 * 160
NETWORK_ROLES = ("HP", "LP", "victim")


def save_csv(path, rows):
    if not rows:
        return
    fields = list(dict.fromkeys(key for row in rows for key in row))
    with path.open("w", newline="") as stream:
        writer = csv.DictWriter(stream, fieldnames=fields)
        writer.writeheader()
        writer.writerows(rows)


def port_key(path):
    return tuple(map(int, re.findall(r"\d+", path.stem)))


def phase_windows(config):
    end = config["load_end_us"]
    if config["group"] == "step":
        return [("A", 0, 2000), ("B", 2000, 7000), ("C", 7000, 10000)]
    windows = [("load", 0, end)]
    if end >= 5000:
        windows += [("first_2ms", 0, 2000), ("last_2ms", end - 2000, end)]
    return windows


class Bin:
    def __init__(self):
        self.counts = Counter()
        self.payload = Counter()
        self.tasks = Counter()
        self.fct = defaultdict(list)
        self.port_pfc = Counter()
        self.port_pause = Counter()
        self.credit_integral = Counter()
        self.credit_min = {}
        self.credit_low = Counter()
        self.rate_integral = Counter()
        self.rate_duration = Counter()
        self.rate_min = {}
        self.rate_events = Counter()
        self.queue_sum = Counter()
        self.queue_samples = Counter()
        self.queue_max = Counter()


class Windows:
    def __init__(self, config):
        stop = config["stop_ms"] * 1000
        load = config["load_end_us"]
        edges = sorted({*range(0, stop, 100), load, stop})
        self.edges = [stamp * US for stamp in edges]
        self.bins = [Bin() for _ in edges[:-1]]
        self.phases = [(label, begin * US, end * US, Bin())
                       for label, begin, end in phase_windows(config)]

    def event(self, stamp):
        idx = bisect_right(self.edges, stamp) - 1
        if 0 <= idx < len(self.bins):
            yield self.bins[idx]
        for _, begin, end, bucket in self.phases:
            if begin <= stamp < end:
                yield bucket

    def spans(self, start, end):
        if start >= end:
            return
        idx = max(0, bisect_right(self.edges, start) - 1)
        while idx < len(self.bins) and self.edges[idx] < end:
            duration = min(end, self.edges[idx + 1]) - max(start, self.edges[idx])
            if duration > 0:
                yield self.bins[idx], duration
            idx += 1
        for _, begin, finish, bucket in self.phases:
            duration = min(finish, end) - max(begin, start)
            if duration > 0:
                yield bucket, duration


def task_metrics(case, windows, stop):
    task_rows, _ = collect_tasks(case, stop)
    release = {int(r["taskId"]): int(r["delay"][:-2]) * US for r in read_csv(case / "traffic.csv")}
    roles = {(row[5], row[0]): row[2] for row in task_rows}
    for task in task_rows:
        role, fct = task[2], task[11]
        for bucket in windows.event(release[task[0]]):
            bucket.tasks[role] += 1
            if fct is not None:
                bucket.fct[role].append(fct)
    return task_rows, roles


def receive_metrics(runlog, windows, roles, compact):
    flow_roles = {}
    received = Counter()
    repeats = 0
    patterns = "NexusRx_node_*.csv" if compact else "AllPacketTrace_PKT_node_*.csv"
    for path in runlog.glob(patterns):
        src = port_key(path)[0]
        seen = set()
        with path.open() as stream:
            rows = csv.reader(stream)
            fields = next(rows)
            stamp_idx, tpn_idx, psn_idx, task_idx, size_idx = (
                fields.index(name) for name in ("time_ps", "src_tpn", "psn", "task_id", "size_bytes"))
            for row in rows:
                if not row[psn_idx] or not int(row[size_idx]):
                    continue
                stamp, tpn, psn, task, size = (int(row[i]) for i in
                                                  (stamp_idx, tpn_idx, psn_idx, task_idx, size_idx))
                key = (tpn, psn)
                if key in seen:
                    repeats += 1
                    continue
                seen.add(key)
                role = roles.get((src, task))
                if role is None and size:
                    raise ValueError(f"{path} has unclassified payload task {task}")
                if role not in NETWORK_ROLES:
                    continue
                previous = flow_roles.setdefault((src, tpn), role)
                if previous != role:
                    raise ValueError(f"{path} mixes roles on TPN {tpn}")
                received[role] += size
                for bucket in windows.event(stamp):
                    bucket.payload[role] += size
    return flow_roles, received, repeats


def sender_metrics(runlog, windows, flow_roles, stop, compact, identity):
    events = []
    for path in sorted(runlog.glob("DcqcnSenderTrace_node_*_tpn_*.csv")):
        key = port_key(path)
        role = flow_roles.get(key)
        if role is None:
            continue
        previous_time, previous_rate = 0, None
        last_cut = None
        resumed = False
        episode = 0
        for row in read_csv(path):
            stamp, rate = int(row["time_ps"]), int(row["current_rate_bps"])
            reason = row["reason"]
            if compact and previous_rate is not None:
                for bucket, duration in windows.spans(previous_time, stamp):
                    bucket.rate_integral[role] += previous_rate * duration
                    bucket.rate_duration[role] += duration
                    bucket.rate_min[role] = min(bucket.rate_min.get(role, previous_rate), previous_rate)
            cycle_us = None
            if reason == "START":
                episode += 1
            if reason in ("START", "IDLE"):
                last_cut, resumed = None, False
            if reason.endswith("_RECOVERY") and previous_rate is not None and rate > previous_rate:
                resumed = True
            if reason == "CNP_RATE_CUT":
                if last_cut is not None and resumed:
                    cycle_us = (stamp - last_cut) / US
                last_cut, resumed = stamp, False
            previous_time, previous_rate = stamp, None if reason == "IDLE" else rate
            for bucket in windows.event(stamp):
                bucket.rate_events[role, reason] += 1
                if cycle_us is not None:
                    bucket.rate_events[role, "CUT_RECOVER_CUT"] += 1
                # A cut can be followed by IDLE at the same simulation timestamp.
                if reason == "CNP_RATE_CUT":
                    bucket.rate_min[role] = min(bucket.rate_min.get(role, rate), rate)
            if reason not in ("START", "IDLE", "ALPHA_DECAY"):
                events.append(dict(identity, time_us=stamp / US, source=key[0], tpn=key[1],
                                   role=role, episode=episode, reason=reason, current_gbps=rate / 1e9,
                                   target_gbps=int(row["target_rate_bps"]) / 1e9,
                                   alpha=row["alpha"], cycle_us=cycle_us))
        if compact and previous_rate is not None:
            for bucket, duration in windows.spans(previous_time, stop):
                bucket.rate_integral[role] += previous_rate * duration
                bucket.rate_duration[role] += duration
                bucket.rate_min[role] = min(bucket.rate_min.get(role, previous_rate), previous_rate)
    return events


def pause_metrics(runlog, windows, pfc_ports, stop):
    for path in runlog.glob("FlowControlSample_node_*.csv"):
        key = port_key(path)
        if key not in pfc_ports:
            continue
        previous = 0
        for row in read_csv(path):
            count = int(row["tx_pfc_pause_frames"])
            if count != previous:
                assert count == previous + 1, (path, previous, count)
                for bucket in windows.event(int(row["time_ps"])):
                    bucket.port_pfc[key] += 1
                previous = count

    for path in runlog.glob("PfcTrace_node_*.csv"):
        key = port_key(path)
        paused = set()
        onset = 0
        for row in read_csv(path):
            stamp, pri = int(row["time_ps"]), int(row["priority"])
            if row["action"] == "PAUSE":
                if not paused:
                    onset = stamp
                paused.add(pri)
            elif pri in paused:
                paused.remove(pri)
                if not paused:
                    for bucket, duration in windows.spans(onset, stamp):
                        bucket.port_pause[key] += duration
        if paused:
            for bucket, duration in windows.spans(onset, stop):
                bucket.port_pause[key] += duration


def credit_events(path, lane):
    if not path.is_file():
        return
    with path.open() as stream:
        rows = csv.reader(stream)
        fields = next(rows)
        indices = [fields.index(field) for field in
                   ("time_ps", "vl", "available_credit_bytes", "delta_credit_bytes")]
        action_idx = fields.index("action") if "action" in fields else None
        for row in rows:
            if action_idx is not None and row[action_idx] != "CREDIT_LEVEL":
                continue
            if int(row[indices[1]]) == lane:
                yield int(row[indices[0]]), int(row[indices[2]]), int(row[indices[3]])


def credit_metrics(runlog, windows, pcie_ports, stop, baseline, compact):
    lanes = (1, 7) if baseline == "b4" else (0,)
    observed_budgets = {}
    for port in pcie_ports:
        prefix = "NexusCredit" if compact else "CbfcTrace"
        path = runlog / f"{prefix}_node_{port[0]}_port_{port[1]}.csv"
        for lane in lanes:
            budget = max((-delta for _, _, delta in credit_events(path, lane)), default=0)
            key = (*port, lane)
            observed_budgets[key] = budget
            previous_stamp, previous_credit = 0, INITIAL_CREDIT
            for stamp, value, delta in credit_events(path, lane):
                if previous_credit + delta != value:
                    raise ValueError(f"Discontinuous credits in {path}, lane {lane}")
                for bucket, duration in windows.spans(previous_stamp, stamp):
                    add_credit(bucket, key, previous_credit, budget, duration)
                previous_stamp, previous_credit = stamp, value
            for bucket, duration in windows.spans(previous_stamp, stop):
                add_credit(bucket, key, previous_credit, budget, duration)
    return observed_budgets


def add_credit(bucket, key, value, budget, duration):
    bucket.credit_min[key] = min(bucket.credit_min.get(key, value), value)
    bucket.credit_integral[key] += value * duration
    if value < budget:
        bucket.credit_low[key] += duration


def queue_metrics(runlog, windows, queues):
    for path in runlog.glob("QueueTrace_node_*.csv"):
        key = port_key(path)
        if key not in queues:
            continue
        for row in read_csv(path):
            if row["source"] != "SAMPLE":
                continue
            size = int(row["total_bytes"])
            for bucket in windows.event(int(row["time_ps"])):
                bucket.queue_sum[key] += size
                bucket.queue_samples[key] += 1
                bucket.queue_max[key] = max(bucket.queue_max[key], size)


def make_row(bucket, begin, end, base, pfc_ports, pcie_ports, queues):
    duration = end - begin
    row = dict(base, begin_us=begin / US, end_us=end / US)
    for role, label in (("HP", "hp"), ("LP", "lp"), ("victim", "victim"), ("local", "local")):
        fct = bucket.fct[role]
        row.update({f"{label}_tasks": bucket.tasks[role],
                    f"{label}_incomplete": bucket.tasks[role] - len(fct),
                    f"{label}_p99_fct_us": percentile(fct, 99)})
        if role in NETWORK_ROLES:
            row[f"{label}_gbps"] = 8000 * bucket.payload[role] / duration
            weight = bucket.rate_duration[role]
            minimum = bucket.rate_min.get(role)
            row.update({
                f"{label}_sender_mean_gbps": bucket.rate_integral[role] / weight / 1e9 if weight else None,
                f"{label}_sender_min_gbps": minimum / 1e9 if minimum is not None else None,
                f"{label}_sender_active_us_sum": weight / US,
                f"{label}_rate_cuts": bucket.rate_events[role, "CNP_RATE_CUT"],
                f"{label}_cut_recover_cut_cycles": bucket.rate_events[role, "CUT_RECOVER_CUT"],
                f"{label}_start_events": bucket.rate_events[role, "START"],
                f"{label}_idle_events": bucket.rate_events[role, "IDLE"],
                f"{label}_recovery_events": sum(count for (r, kind), count in bucket.rate_events.items()
                                                if r == role and "RECOVERY" in kind),
            })
    for layer in ("rnic", "tor", "leaf_host", "leaf_uplink", "spine"):
        keys = [key for key, value in pfc_ports.items() if value == layer]
        row[f"{layer}_tx_pause_frames"] = sum(bucket.port_pfc[key] for key in keys)
        row[f"{layer}_tx_pause_kpps"] = row[f"{layer}_tx_pause_frames"] * MS / duration
        row[f"{layer}_max_pause_pct"] = max((100 * bucket.port_pause[key] / duration
                                            for key in keys), default=None)
    row["rnic_pcie_ecn_marks"] = bucket.counts["rnic_pcie_ecn_marks"]
    for lane, label in ((0, "vc0"), (1, "oracle_hp"), (7, "oracle_lp")):
        keys = [(*key, lane) for key in pcie_ports if (*key, lane) in bucket.credit_min]
        row[f"{label}_mean_free_cells"] = (mean(bucket.credit_integral[key] / duration
                                                 for key in keys) / 160 if keys else None)
        row[f"{label}_min_free_cells"] = min((bucket.credit_min[key] / 160 for key in keys),
                                            default=None)
        row[f"{label}_max_below_full_pkt_pct"] = max((100 * bucket.credit_low[key] / duration
                                                     for key in keys), default=None)
    for queue_type in ("rnic_pcie", "host_bottleneck"):
        keys = [key for key, label in queues.items() if label == queue_type]
        count = sum(bucket.queue_samples[key] for key in keys)
        row[f"{queue_type}_mean_queue_bytes"] = (sum(bucket.queue_sum[key] for key in keys) / count
                                                  if count else None)
        row[f"{queue_type}_max_queue_bytes"] = max((bucket.queue_max[key] for key in keys),
                                                   default=None) if count else None
    return row


def measure(case):
    config = json.loads((case / "run.json").read_text())
    ident = {k: config[k] for k in ("run_id", "group", "workload", "baseline", "rng_run")}
    perf = dict(ident, **{k: config.get(k) for k in
                          ("load_end_us", "stop_ms", "tasks", "status", "wall_s", "elapsed_s",
                           "rss_kib", "trace_bytes", "runtime_drops")})
    if config["status"] != "exited":
        return perf, [], [], [], []
    windows = Windows(config)
    stop = windows.edges[-1]
    compact = config["group"] != "short-full"
    names = {int(row["nodeId"]): row["name"] for row in read_csv(case / "node_labels.csv")}
    pfc = {}
    pcie = []
    for row in read_csv(case / "port_fc.csv"):
        node, port = int(row["nodeId"]), int(row["portId"])
        name = names[node]
        if row["fcType"] == "PFC_DYNAMIC":
            if name.endswith("RNIC"):
                pfc[node, port] = "rnic"
            elif name.startswith("Leaf_"):
                pfc[node, port] = "leaf_uplink" if port < 2 else "leaf_host"
            else:
                pfc[node, port] = "spine" if name.startswith("Spine_") else "tor" if name == "ToR" else "endpoint"
        elif name.endswith("RNIC") and row["fcType"].startswith("CBFC"):
            pcie.append((node, port))
    bottleneck = {"w1": ("MC_0", "DRAM_0"), "w2": ("PCIe_Switch", "RC_IIO"),
                  "w3": ("PCIe_Switch", "GPU_0"), "cluster": ("MC_0", "DRAM_0")}[config["workload"]]
    queues = {key: "rnic_pcie" for key in pcie}
    for row in read_csv(case / "topology.csv"):
        left, right = int(row["nodeId1"]), int(row["nodeId2"])
        for node, dst, port in ((left, right, row["portId1"]), (right, left, row["portId2"])):
            if names[node].endswith(bottleneck[0]) and names[dst].endswith(bottleneck[1]):
                queues[node, int(port)] = "host_bottleneck"
    runlog = case / "runlog"
    tasks, roles = task_metrics(case, windows, stop)
    flow_roles, received, repeats = receive_metrics(runlog, windows, roles, compact)
    sent = Counter()
    for task in tasks:
        if task[11] is not None and task[2] in NETWORK_ROLES:
            sent[task[2]] += task[8]
    settings = (case / "network_attribute.txt").read_text()
    retrans = re.search(r'ns3::UbTransportChannel::EnableRetrans "([^"]+)"', settings)
    log = (case / "simulator.log").read_text(errors="replace")
    progress = re.findall(r"Simulation time progress: ([0-9.]+) (ms|us)", log)
    last_progress = float(progress[-1][0]) * (1000 if progress[-1][1] == "ms" else 1)
    perf.update(retrans_enabled=retrans[1] if retrans else None, last_progress_us=last_progress,
                incomplete_tasks=sum(task[11] is None for task in tasks), repeated_tp_receives=repeats,
                receive_completed_payload_difference=sum(received.values()) - sum(sent.values()))
    events = sender_metrics(runlog, windows, flow_roles, stop, compact, ident)
    pause_metrics(runlog, windows, pfc, stop)
    for node, port in pcie:
        marks = runlog / f"DcqcnMarkTrace_node_{node}_port_{port}.csv"
        if marks.is_file():
            for row in read_csv(marks):
                for bucket in windows.event(int(row["time_ps"])):
                    bucket.counts["rnic_pcie_ecn_marks"] += 1
    budgets = credit_metrics(runlog, windows, pcie, stop, config["baseline"], compact)
    queue_metrics(runlog, windows, queues)
    summary = [make_row(bucket, begin, end, dict(ident, phase=phase), pfc, pcie, queues)
               for phase, begin, end, bucket in windows.phases]
    series = [make_row(bucket, begin, end, ident, pfc, pcie, queues)
              for begin, end, bucket in zip(windows.edges, windows.edges[1:], windows.bins)]
    ports = []
    for phase, begin, end, bucket in windows.phases:
        for key, layer in pfc.items():
            frames = bucket.port_pfc[key]
            ports.append(dict(ident, phase=phase, node=names[key[0]], port=key[1], layer=layer,
                              tx_pause_frames=frames, tx_pause_kpps=frames * MS / (end - begin),
                              pause_pct=100 * bucket.port_pause[key] / (end - begin)))
        for key, budget in budgets.items():
            ports.append(dict(ident, phase=phase, node=names[key[0]], port=key[1], lane=key[2],
                              full_packet_debit_bytes=budget, min_free_cells=bucket.credit_min[key] / 160,
                              below_pkt_pct=100 * bucket.credit_low[key] / (end - begin)))
    return perf, summary, series, events, ports


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("runs", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--jobs", type=int, choices=range(1, 5), default=2)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    cases = sorted(path.parent for path in args.runs.glob("*/run.json"))
    if not cases:
        parser.error("No run manifests found")
    from concurrent.futures import ProcessPoolExecutor
    output = [[], [], [], [], []]
    with ProcessPoolExecutor(max_workers=args.jobs) as pool:
        for case, result in zip(cases, pool.map(measure, cases)):
            for target, rows in zip(output, ([result[0]], *result[1:])):
                target.extend(rows)
            print(case.name, result[0]["status"], flush=True)
    for filename, rows in zip(("performance.csv", "phase_summary.csv", "timeseries_100us.csv",
                               "dcqcn_rate_events.csv", "phase_ports.csv"), output):
        save_csv(args.output / filename, rows)


if __name__ == "__main__":
    main()
