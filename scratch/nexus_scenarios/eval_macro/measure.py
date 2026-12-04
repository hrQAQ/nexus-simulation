#!/usr/bin/env python3
"""Measure Wave-4B outcomes from native traces and preserve per-case quality evidence."""
import argparse
import csv
import json
import sys
import time
from collections import Counter, defaultdict
from concurrent.futures import ProcessPoolExecutor
from pathlib import Path
from statistics import mean

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from generate_scenarios import read_csv
from long_window import analyze as long_metrics
from parse_metrics import PS_PER_MS, PS_PER_US, collect_tasks, percentile
from report import write

NETWORK_ROLES = {"HP", "LP", "victim"}


def release_us(delay):
    return int(delay[:-2]) / 1000 if delay.endswith("ns") else int(delay[:-2])


def distributions(case, tasks, labels, traffic):
    groups = defaultdict(list)
    by_id = {task[0]: task for task in tasks}
    for task_id, label in labels.items():
        task = by_id[task_id]
        iteration = label.get("collective_iter")
        if iteration:
            kind = iteration.split(":")[0]
            groups["moe_cct" if kind == "moe" else "allreduce_cct", iteration].append(task)
        req_id = label.get("req_id")
        if req_id and task[2] == "HP":
            groups["request_kv", req_id].append(task)
        if req_id and task[4] in ("pd_kv", "pool_write", "qwen_kv"):
            groups["all_network_kv", req_id].append(task)
    rows = []
    for (kind, name), members in groups.items():
        complete = all(task[11] is not None for task in members)
        duration = None
        if complete:
            first = (min(task[9] for task in members) if kind.endswith("_cct") else
                     min(release_us(traffic[task[0]]["delay"]) for task in members))
            duration = max(task[10] for task in members) - first
        rows.append(dict(kind=kind, sample=name, duration_us=duration, completed=complete))
    rows.extend(dict(kind="victim_fct", sample=task[0], duration_us=task[11],
                     completed=task[11] is not None) for task in tasks if task[2] == "victim")
    return rows


def payloads(runlog, tasks_by_id, window, stop):
    received = Counter()
    duplicates = 0
    for path in runlog.glob("NexusRx_node_*.csv"):
        source = int(path.stem.rsplit("_", 1)[1])
        seen = set()
        with path.open() as stream:
            data = csv.reader(stream)
            fields = next(data)
            stamp, tpn, psn, task_id, size = [fields.index(key) for key in
                                               ("time_ps", "src_tpn", "psn", "task_id", "size_bytes")]
            for row in data:
                if int(row[stamp]) > stop:
                    break
                if not row[psn] or not int(row[size]):
                    continue
                key = (int(row[tpn]), int(row[psn]))
                if key in seen:
                    duplicates += 1
                    continue
                seen.add(key)
                task = tasks_by_id[int(row[task_id])]
                if task[5] != source:
                    raise ValueError(f"Source mismatch in {path} for task {task[0]}")
                if task[2] in NETWORK_ROLES:
                    received["total_stop"] += int(row[size])
                    if int(row[stamp]) < window:
                        received[task[2]] += int(row[size])
                        received[task[4]] += int(row[size])
    return received, duplicates


def pfc_and_credit(case, config, window, stop):
    names = {int(row["nodeId"]): row["name"] for row in read_csv(case / "node_labels.csv")}
    peers = {}
    for row in read_csv(case / "topology.csv"):
        node1, node2 = int(row["nodeId1"]), int(row["nodeId2"])
        peers[node1, int(row["portId1"])] = names[node2]
        peers[node2, int(row["portId2"])] = names[node1]
    frames = Counter()
    ports = []
    lows = []
    runlog = case / "runlog"
    for row in read_csv(case / "port_fc.csv"):
        node, port = int(row["nodeId"]), int(row["portId"])
        name = names[node]
        peer = peers[node, port]
        if row["fcType"] == "PFC_DYNAMIC":
            if name.endswith("RNIC"):
                layer = "rnic"
            elif name.startswith("Leaf_"):
                layer = "leaf_to_spine" if peer.startswith("Spine_") else "leaf_to_host"
            elif name.startswith("Spine_"):
                layer = "spine_to_leaf"
            else:
                layer = "other"
            path = runlog / f"FlowControlSample_node_{node}_port_{port}.csv"
            count = total = 0
            if path.is_file():
                for sample in read_csv(path):
                    stamp = int(sample["time_ps"])
                    if stamp > stop:
                        break
                    total = int(sample["tx_pfc_pause_frames"])
                    if stamp < window:
                        count = total
            frames[layer] += count
            ports.append(dict(node=name, peer=peer, port=port, layer=layer, frames=count,
                              frames_until_stop=total))
        elif name.endswith("RNIC") and row["fcType"] == "CBFC_SINGLE_VC0":
            path = runlog / f"NexusCredit_node_{node}_port_{port}.csv"
            changes = list(stamp for stamp in long_metrics.credit_events(path, 0) if stamp[0] < window)
            if changes:
                budget = max(-delta for _, _, delta in changes)
                free = int(row["param"]) * 160
                previous = low = 0
                for stamp, value, delta in changes:
                    if free + delta != value:
                        raise ValueError(f"Discontinuous credit events in {path}")
                    if free < budget:
                        low += stamp - previous
                    previous, free = stamp, value
                if free < budget:
                    low += window - previous
                pct = 100 * low / window
                lows.append(pct)
                ports.append(dict(node=name, peer=peer, port=port, layer="vc0",
                                  below_pkt_pct=pct, packet_budget_bytes=budget))
            else:
                lows.append(0.0)
    return dict(rnic_tx_pfc=frames["rnic"], leaf_to_host_tx_pfc=frames["leaf_to_host"],
                leaf_to_spine_tx_pfc=frames["leaf_to_spine"],
                spine_to_leaf_tx_pfc=frames["spine_to_leaf"],
                vc0_below_pkt_pct=max(lows, default=None)), ports


def local_metrics(tasks, work, window_us):
    group = [task for task in tasks if task[4] == work]
    if not group:
        return {}
    done = [task for task in group if task[11] is not None]
    within = [task for task in done if task[10] < window_us]
    return {f"{work}_tasks": len(group), f"{work}_completed": len(done),
            f"{work}_completion_pct": len(done) * 100 / len(group),
            f"{work}_window_completed": len(within),
            f"{work}_gbps": 8 * sum(task[8] for task in within) / (1000 * window_us),
            f"{work}_p99_us": percentile([task[11] for task in done], 99)}


def short_case(case, config, tasks, labels, traffic, window, stop):
    received, repeats = payloads(case / "runlog", {task[0]: task for task in tasks}, window, stop)
    if not any((case / "runlog").glob("NexusRx_node_*.csv")) and any(
            task[11] is not None and task[2] in NETWORK_ROLES for task in tasks):
        raise ValueError(f"Missing TP receive logs for completed traffic in {case}")
    sent = sum(task[8] for task in tasks if task[11] is not None and task[2] in NETWORK_ROLES)
    sample_rows = distributions(case, tasks, labels, traffic)
    counters, ports = pfc_and_credit(case, config, window, stop)
    factor = 8000 / window
    metrics = dict(counters, repeated_tp_receives=repeats, received_network_bytes_until_stop=received["total_stop"],
                   received_minus_completed_bytes=received["total_stop"] - sent,
                   hp_gbps=received["HP"] * factor, lp_gbps=received["LP"] * factor,
                   victim_gbps=received["victim"] * factor,
                   cluster_gbps=sum(received[role] for role in NETWORK_ROLES) * factor,
                   checkpoint_gbps=received["checkpoint"] * factor,
                   hp_fct_p99_us=percentile([t[11] for t in tasks if t[2] == "HP" and
                                              t[11] is not None], 99))
    if config["experiment"] == "e5":
        for role in ("HP", "LP", "local"):
            metrics[f"{role.lower()}_offered_gbps"] = sum(t[8] for t in tasks if t[2] == role) * factor
    for work in ("zero_d2h", "zero_c2m", "qwen_h2d"):
        metrics.update(local_metrics(tasks, work, window / PS_PER_US))
    for kind in sorted({row["kind"] for row in sample_rows}):
        selected = [row for row in sample_rows if row["kind"] == kind]
        values = [row["duration_us"] for row in selected if row["completed"]]
        metrics.update({f"{kind}_mean_us": mean(values) if values else None,
                        f"{kind}_p99_us": percentile(values, 99),
                        f"{kind}_completed": len(values), f"{kind}_offered": len(selected)})
    if (case / "trace_audit.json").is_file():
        audit = json.loads((case / "trace_audit.json").read_text())
        tool = audit["used_traces"].get("toolagent_trace.jsonl", {})
        if tool:
            metrics.update(tool_context_cap=tool.get("context_token_cap"),
                           tool_selected_hit_pct=100 * (1 - tool["selected_hits"]["miss"]),
                           tool_selected_local_hit_pct=100 * (tool["selected_hits"]["hbm"] +
                                                              tool["selected_hits"]["dram"]),
                           tool_pd_mib=tool["pd_bytes"] / 2**20)
    return metrics, sample_rows, ports


def analyze(case, config):
    ident = {key: config.get(key) for key in
             ("run_id", "experiment", "variant", "workload", "baseline", "profile", "rng_run",
              "status", "load_end_us", "stop_ms", "e5_headroom_bytes", "runtime_drops", "elapsed_s", "rss_kib", "trace_bytes")}
    if config["status"] != "exited":
        return dict(summary=dict(ident, error=config.get("error")))
    window = config["load_end_us"] * PS_PER_US
    stop = config["stop_ms"] * PS_PER_MS
    tasks, _ = collect_tasks(case, stop)
    labels = {int(row["taskId"]): row for row in read_csv(case / "flow_labels.csv")}
    traffic = {int(row["taskId"]): row for row in read_csv(case / "traffic.csv")}
    base = dict(ident, tasks=len(tasks), incomplete_tasks=sum(task[11] is None for task in tasks),
                last_finish_us=max((task[10] or 0 for task in tasks), default=0))
    if config["experiment"] == "e4":
        perf, phases, bins, sender, ports = long_metrics.measure(case)
        for phase in phases:
            cohort = [task for task in tasks if task[2] == "HP" and
                      phase["begin_us"] <= release_us(traffic[task[0]]["delay"]) < phase["end_us"]]
            phase["hp_completed_in_phase"] = sum(t[10] is not None and t[10] < phase["end_us"]
                                                 for t in cohort)
        return dict(summary=dict(base, repeated_tp_receives=perf["repeated_tp_receives"]),
                    phases=phases, bins=bins, sender=sender, ports=ports)
    metrics, samples, ports = short_case(case, config, tasks, labels, traffic, window, stop)
    return dict(summary=dict(base, **metrics), samples=samples, ports=ports)


def write_one(case, cfg, cached):
    try:
        result = analyze(case, cfg)
    except Exception as exc:
        result = dict(summary=dict(cfg, status="analysis-error", error=repr(exc)))
    dest = cached / f"{cfg['run_id']}.json"
    temp = dest.with_suffix(".tmp")
    temp.write_text(json.dumps(result, allow_nan=False))
    temp.replace(dest)
    print(f"{cfg['run_id']} {result['summary']['status']} "
          f"unfinished={result['summary'].get('incomplete_tasks')} "
          f"drops={result['summary'].get('runtime_drops')} "
          f"repeats={result['summary'].get('repeated_tp_receives')} "
          f"{result['summary'].get('error', '')}", flush=True)


def rollup(out, cached):
    sections = defaultdict(list)
    for path in sorted(cached.glob("*.json")):
        result = json.loads(path.read_text())
        summary = result["summary"]
        sections["macro_summary"].append(summary)
        for name, rows in result.items():
            if name != "summary":
                sections[name].extend(dict(run_id=summary["run_id"], **{
                    key: value for key, value in row.items() if key != "run_id"}) for row in rows)
    for name, rows in sections.items():
        write(out / f"{name}.csv", rows)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runs", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--wait-for", type=int)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    cached = args.output / ".measurements"
    cached.mkdir(exist_ok=True)
    with ProcessPoolExecutor(max_workers=2) as pool:
        while True:
            futures = []
            for path in sorted(args.runs.glob("*/run.json")):
                if (cached / f"{path.parent.name}.json").exists():
                    continue
                try:
                    cfg = json.loads(path.read_text())
                except json.JSONDecodeError:
                    continue
                futures.append(pool.submit(write_one, path.parent, cfg, cached))
            for future in futures:
                future.result()
            rollup(args.output, cached)
            if not args.wait_for or len(list(cached.glob("*.json"))) >= args.wait_for:
                break
            time.sleep(5)


if __name__ == "__main__":
    main()
