#!/usr/bin/env python3
"""Verify pair identity and extract native ns-3 measurements for Wave-4A."""
import argparse
from collections import Counter, defaultdict
import csv
import hashlib
from itertools import groupby
import json
from pathlib import Path
import re
from statistics import mean, pstdev
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from parse_metrics import collect_tasks, percentile

PS_PER_US = 10**6


def rows(path):
    if path.is_file():
        with path.open(newline="") as source:
            yield from csv.DictReader(source)


def load_json(path):
    return json.loads(path.read_text())


def write_csv(path, records):
    if not records:
        return
    fields = list(dict.fromkeys(key for row in records for key in row))
    with path.open("w", newline="") as stream:
        writer = csv.DictWriter(stream, fields)
        writer.writeheader()
        writer.writerows(records)


def check_pair(cases):
    hashes = {}
    attributes = {}
    for case, _ in cases:
        inputs = ("node.csv", "node_labels.csv", "topology.csv", "routing_table.csv",
                  "traffic.csv", "flow_labels.csv", "port_fc.csv")
        hashes[case.name] = tuple(hashlib.sha256((case / name).read_bytes()).digest()
                                  for name in inputs)
        attributes[case.name] = dict(line.split(" ", 2)[1:]
                                     for line in (case / "network_attribute.txt").read_text().splitlines())
    if len(set(hashes.values())) != 1:
        raise ValueError(f"Input mismatch in {cases[0][0].parent}")
    if len(cases) < 2:
        raise ValueError(f"Missing treatment in {cases[0][0].parent}")
    ref = "causal" if "causal" in attributes else cases[0][0].name
    for name, params in attributes.items():
        reference = attributes[ref]
        if name != ref and (params.keys() != reference.keys() or
                            sum(params[k] != reference[k] for k in params) != 1):
            raise ValueError(f"{cases[0][0].parent}/{name}: expected one attribute delta")


def time_us(row):
    return int(row["time_ns"]) / 1000


def time_ps_us(row):
    return int(row["time_ps"]) / PS_PER_US


def state_duration(events, start, end):
    previous = start
    state = False
    active = 0.0
    for stamp, current in events:
        if stamp > end:
            break
        if stamp > start:
            active += state * (stamp - previous)
            previous = stamp
        state = current
    return active + state * (end - previous)


def union_pause(trace, start, end):
    active = set()
    positions = []
    for row in trace:
        action, priority = row["action"], row["priority"]
        if action == "PAUSE":
            active.add(priority)
        elif action == "RESUME":
            active.discard(priority)
        else:
            continue
        positions.append((time_ps_us(row), bool(active)))
    return 100 * state_duration(positions, start, end) / (end - start)


def read_packet_rx(runlog, flows, begin, end):
    received = defaultdict(Counter)
    duplicates = 0
    count = 0
    for path in runlog.glob("NexusRx_node_*.csv"):
        seen = set()
        for row in rows(path):
            if not int(row["size_bytes"]):
                continue
            task = int(row["task_id"])
            packet = (row["src_tpn"], row["psn"])
            duplicates += packet in seen
            seen.add(packet)
            count += 1
            stamp = time_ps_us(row)
            if begin <= stamp < end and task in flows:
                bucket = int((stamp-begin)//10)
                received[flows[task]][bucket] += int(row["size_bytes"])
    return received, count, duplicates if count else None


def extract(case, meta, output):
    run = load_json(case / "run.json")
    trace = case / "runlog"
    g = meta["group"]
    start, end = meta["start_us"], meta["end_us"]
    duration = end - start
    primary = "healthy" if g in (1, 2, 4, 5) else "hp"
    tasks, _ = collect_tasks(case, meta["stop_ms"] * 1000 * PS_PER_US)
    by_flow = defaultdict(list)
    flow_labels = {}
    for task in tasks:
        task_id, _, _, _, flow, _, _, _, payload, t0, t1, fct, _ = task
        by_flow[flow].append((task_id, payload, t0, t1, fct))
        flow_labels[task_id] = flow

    def goodput(flow, begin=start, finish=end):
        return 0.008 * sum(payload for _, payload, _, t1, _ in by_flow[flow]
                           if t1 is not None and begin <= t1 < finish) / (finish-begin)

    def p99(flow, window=True):
        return percentile([fct for _, _, t0, t1, fct in by_flow[flow]
                           if fct is not None and (not window or start <= t0 < end)], 99)

    completed = sum(t[-2] is not None for t in tasks)
    agent = list(rows(trace / f"NexusAgentTrace_node_{meta['rnic']}.csv"))
    domains = meta["domains"]
    target_d = str(domains[meta["target"]])
    healthy_d = str(domains["GPU_0"])
    watched = healthy_d if g in (1, 2, 4, 5, 7) else target_d
    target = [r for r in agent if r["domain_id"] == target_d]
    watch = [r for r in agent if r["domain_id"] == watched]
    track_start, track_end = (20, 1100) if g == 2 else (start, end)
    tc = [(time_us(r), r["congested"] == "1") for r in watch]
    tg = [(time_us(r), r["gated"] == "1") for r in watch]
    target_window = [r for r in target if start <= time_us(r) < end]
    watch_window = [r for r in watch if track_start <= time_us(r) < track_end]
    pfc_name = f"node_{meta['rnic']}_port_0.csv"
    pfc = list(rows(trace / ("PfcTrace_" + pfc_name)))
    fc = list(rows(trace / ("FlowControlSample_" + pfc_name)))
    tor_q = list(rows(trace / f"QueueTrace_node_{meta['tor']}_port_{meta['tor_port']}.csv"))
    shared_q = list(rows(trace / f"QueueTrace_node_{meta['shared_node']}_port_{meta['shared_port']}.csv"))
    loop3 = list(rows(trace / f"NexusLoop3Trace_node_{meta['rnic']}.csv"))
    target_hop_rows = [r for r in loop3 if float(r["cap_gbps"]) <= 64.0]
    if g in (9, 10):
        # The other DRAM hop is identical but unused. Identify the active target hop.
        deficit_hops = Counter(r["hop_id"] for r in target_hop_rows
                               if float(r["delta_r_need_gbps"]) or float(r["rho_local"]))
        if deficit_hops:
            hop = deficit_hops.most_common(1)[0][0]
            target_hop_rows = [r for r in target_hop_rows if r["hop_id"] == hop]
    cuts = defaultdict(list)
    node_names = {r["nodeId"]: r["name"] for r in rows(case / "node_labels.csv")}
    for path in trace.glob("DcqcnSenderTrace_node_*.csv"):
        node_id = re.search(r"_node_(\d+)", path.name)[1]
        name = node_names[node_id]
        if name.startswith("Sender_"):
            cuts[name].extend((time_ps_us(r), int(r["current_rate_bps"])/1e9) for r in rows(path)
                              if r["reason"] == "CNP_RATE_CUT")
    packet_rx, rx_count, dup = read_packet_rx(trace, flow_labels, start, end)
    bucket_count = int(duration // 10)
    receiver_bins = [0.0008 * packet_rx[primary][i] for i in range(bucket_count)]
    cnps = lambda rs, key: max((int(r[key]) for r in rs), default=0)
    incast_rows = [r for r in target if 100 <= time_us(r) < 250]
    final_window = [r for r in target_window if time_us(r) >= end - 100]
    by_stamp = defaultdict(dict)
    for row in agent:
        t = time_us(row)
        if start <= t < end:
            by_stamp[t][row["domain_id"]] = int(row["voq_bytes"])
    full_snapshots = [(t, q) for t, q in by_stamp.items() if len(q) == len(domains)]
    peak_bank = max((sum(q.values()) for _, q in full_snapshots), default=0)
    active_jain = []
    for t, q in full_snapshots:
        if end - 100 <= t < end and sum(q.values()):
            active_jain.append(sum(q.values())**2 / (len(q)*sum(v*v for v in q.values())))
    caps = [(time_us(r), float(r["cap_gbps"])) for r in target_hop_rows]
    active_caps = [cap for _, cap in caps if cap < 64]
    overhead = max((float(r["launch_overhead_us"]) for r in target_hop_rows), default=0)
    tested_copies = {int(r["taskId"]) for r in rows(case / "traffic.csv")
                     if float(r["delay"][:-2]) >= 350} if g == 10 else None
    local_bytes = sum(item[1] for item in by_flow["local"] if item[-2] is not None
                      and (tested_copies is None or item[0] in tested_copies))
    local_wire = local_bytes*0.000125 if local_bytes else 0 # 8 bits/byte / 64 Gb/s, in µs
    first_lp_cut = min((t for name in ("Sender_1", "Sender_2") for t, _ in cuts[name]
                        if t >= start), default=None)
    forward_alarm = next((time_us(r)-start for r in watch if time_us(r) >= start
                         and int(r["congested"])), None)
    # A high level at pulse onset is a pre-existing alarm, so record censoring alongside latency.
    alarm_before_forward = next((int(r["congested"]) for r in reversed(watch)
                                 if time_us(r) < start), None)
    health_cnp_keys = ("cnp_lp_sent", "cnp_hp_sent")
    rec = dict(group=g, point=meta["point"], variant=meta["variant"],
               run_path=str(case.resolve()), stop_ms=meta["stop_ms"], seed=17,
               binary_sha256=run["binary_sha256"], exit=run["returncode"], drops=run["drops"], rx_packets=rx_count, duplicate_psn=dup,
               runner_completed=run["completed"], deadlock_messages=run["deadlock_messages"],
               tasks=len(tasks), tasks_finished=completed, primary_flow=primary,
               primary_gbps=goodput(primary), primary_p99_us=p99(primary),
               primary_rx_gbps=mean(receiver_bins) if receiver_bins else None,
               primary_rx_cv_pct=100*pstdev(receiver_bins)/mean(receiver_bins)
               if receiver_bins and mean(receiver_bins) > 0 else None,
               lp_gbps=goodput("aggressor"), healthy_gbps=goodput("healthy", track_start, track_end),
               healthy_cut_count=len(cuts["Sender_0"]), local_gbps=goodput("local"),
               local_p99_us=p99("local", False), incast_p99_us=p99("incast", False),
               watch_cnp=sum(cnps(watch, k) for k in health_cnp_keys),
               incast_cnp=sum(cnps(incast_rows,k) for k in health_cnp_keys),
               target_lp_cnp=cnps(target, "cnp_lp_sent"), target_hp_cnp=cnps(target, "cnp_hp_sent"),
               linked_lp_cnp=cnps([r for r in agent if r["domain_id"]==str(domains["DRAM_1"])],
                                  "cnp_lp_sent"),
               alarm_time_pct=100*state_duration(tc, track_start, track_end)/(track_end-track_start),
               gate_time_pct=100*state_duration(tg, track_start, track_end)/(track_end-track_start),
               alarm_flips=sum(a[1] != b[1] for a,b in zip(tc, tc[1:]) if start <= b[0] < end),
               gate_flips=sum(a[1] != b[1] for a,b in zip(tg, tg[1:]) if start <= b[0] < end),
               watch_rtt_p99_ns=percentile([int(r["rtt_ns"]) for r in watch_window
                                           if int(r["rtt_ns"]) > 0], 99),
               watch_floor_max_ns=max((int(r["rtt_floor_ns"]) for r in watch_window), default=None),
               first_alarm_after_pulse_us=forward_alarm,
               alarm_before_forward=alarm_before_forward,
               minimum_vc0_ratio=min((float(r["vc0_ratio"]) for r in agent), default=None),
               ties=cnps(agent, "tie_breaker_count"),
               first_tie_us=next((time_us(r)-start for r in agent if int(r["tie_breaker_count"])), None),
               target_voq_peak_kib=max((int(r["voq_bytes"]) for r in target_window), default=0)/1024,
               target_voq_steady_kib=mean([int(r["voq_bytes"]) for r in final_window])/1024 if final_window else None,
               bank_snapshot_peak_kib=peak_bank/1024, bank_jain_last_100us=mean(active_jain) if active_jain else None,
               tor_peak_kib=max((int(r["total_bytes"] or 0) for r in tor_q), default=0)/1024,
               shared_peak_kib=max((int(r["total_bytes"] or 0) for r in shared_q), default=0)/1024,
               pfc=cnps(fc, "tx_pfc_pause_frames"), xoff_pct=union_pause(pfc, start, end),
               first_lp_cut_us=first_lp_cut-start if first_lp_cut is not None else None,
               local_share_mean_pct=100*mean([float(r["rho_local"]) for r in target_hop_rows
                                              if start <= time_us(r) < end]) if target_hop_rows else None,
               capped_samples=len(active_caps),
               cap_tightenings=sum(a[1] > b[1] for a, b in zip(caps, caps[1:])),
               cap_min_gbps=min(active_caps, default=None),
               max_deficit_gbps=max((float(r["delta_r_need_gbps"]) for r in target_hop_rows), default=0),
               split_state=max((int(r["yield_state"]) for r in target_hop_rows), default=0),
               overhead_us=overhead,
               overhead_pct=100*overhead/(local_wire+overhead) if local_wire else None)
    series = {
        "target_agent": target, "watch_agent": watch,
        "pfc": fc, "tor_queue": tor_q, "shared_queue": shared_q,
        "cuts": [{"sender": name, "time_us": t, "gbps": rate}
                 for name, values in cuts.items() for t, rate in values],
        "rx": [{"time_us": start+10*i, "Gbps": rate} for i, rate in enumerate(receiver_bins)],
        "local": target_hop_rows,
    }
    raw = output / "series" / f"mb{g:02}" / meta["point"] / meta["variant"]
    raw.mkdir(parents=True, exist_ok=True)
    for key, data in series.items():
        write_csv(raw / (key + ".csv"), data)
    return rec


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("runs", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--shared-runs", type=Path, help="Optional MB07 rerun root")
    args = parser.parse_args()
    files = sorted(args.runs.glob("mb*/*/*/micro.json"))
    if args.shared_runs:
        files = sorted([f for f in files if f.parents[2].name != "mb07"] +
                       list(args.shared_runs.glob("mb07/*/*/micro.json")))
    cases = sorted(((file.parent, load_json(file)) for file in files),
                   key=lambda c: (c[1]["group"], c[1]["point"], c[1]["variant"]))
    if not cases:
        parser.error("no case inputs found")
    args.output.mkdir(parents=True, exist_ok=True)
    matrix = []
    for (group, point), pairs in groupby(cases, lambda c: (c[1]["group"], c[1]["point"])):
        pairs = list(pairs)
        check_pair(pairs)
        for case, meta in pairs:
            matrix.append(extract(case, meta, args.output))
            print(group, point, case.name, flush=True)
    write_csv(args.output / "microbenchmarks_summary.csv", matrix)
    for group, paired in groupby(matrix, lambda r: r["group"]):
        write_csv(args.output / f"mb{group:02}_data.csv", list(paired))


if __name__ == "__main__":
    main()
