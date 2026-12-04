#!/usr/bin/env python3
"""Summarize and plot the B1–B4 Nexus experiments from native runtime traces."""
import argparse
import json
import re
from collections import Counter, defaultdict
from pathlib import Path
from statistics import mean

from generate_scenarios import BASELINES, PROFILES, SCENARIOS, read_csv, write_csv
from workloads import REAL_SCENARIOS
from parse_metrics import (PS_PER_MS, PS_PER_US, case_dirs, collect_pfc, collect_s1_samples,
                           collect_tasks, percentile, trace_rows)

ROLE_NAMES = {"HP": "hp", "LP": "lp", "victim": "cross_leaf"}
PORT_FIELDS = (
    "scenario,profile,baseline,rng_run,node,port,metric,scope,value"
)
SCENARIO_NAMES = {
    name: label
    for scenarios in (SCENARIOS, REAL_SCENARIOS)
    for name, label in zip(scenarios, ("W1", "W2", "W3", "Cluster"))
}


def receive_payload(case, window, roles):
    received = Counter()
    seen = set()
    repeats = 0
    flow_classes = {}
    paths = sorted((case / "runlog").glob("AllPacketTrace_PKT_node_*.csv"))
    if not paths:
        raise ValueError(f"No packet-receive traces in {case}")
    for path in paths:
        for packet in trace_rows(path):
            if not packet["psn"]:  # Non-TP traffic, including local memory work.
                continue
            key = tuple(packet[field] for field in ("src", "src_tpn", "psn"))
            if key in seen:
                repeats += 1
                continue
            seen.add(key)
            task = (int(packet["src"]), int(packet["task_id"]))
            role = roles.get(task)
            if role:
                flow_classes[int(packet["src"]), int(packet["src_tpn"])] = role
                if int(packet["time_ps"]) <= window:
                    received[role] += int(packet["size_bytes"])
    return received, repeats, flow_classes


def sender_cuts(case, window, flow_classes):
    cuts = defaultdict(list)
    for path in sorted((case / "runlog").glob("DcqcnSenderTrace_node_*_tpn_*.csv")):
        node, tpn = map(int, re.findall(r"\d+", path.stem))
        role = flow_classes.get((node, tpn))
        if role:
            for row in trace_rows(path):
                if int(row["time_ps"]) <= window and row["reason"] == "CNP_RATE_CUT":
                    cuts[role].append(int(row["current_rate_bps"]) / 1e9)
    return cuts


def credit_metrics(path, window, initial, lane):
    """Time-weight the exact TX credit states (including time before the first change)."""
    last_time = zero_time = below_packet_time = 0
    free = minimum = initial
    events = []
    full_packet_budget = 0
    blocks = Counter()
    for row in trace_rows(path):
        stamp = int(row["time_ps"])
        if stamp > window:
            break
        if row["action"] == "BLOCK":
            blocks[int(row["vl"])] += 1
        if row["action"] == "CREDIT_LEVEL" and int(row["vl"]) == lane:
            available = int(row["available_credit_bytes"])
            delta = int(row["delta_credit_bytes"])
            if not events and available - delta != initial:
                raise ValueError(f"Observed initial credit does not match the input budget: {path}")
            events.append((stamp, available))
            full_packet_budget = max(full_packet_budget, -delta)
    for stamp, available in (*events, (window, free)):
        duration = stamp - last_time
        zero_time += duration if free == 0 else 0
        below_packet_time += duration if free < full_packet_budget else 0
        free = available
        minimum = min(minimum, free)
        last_time = stamp
    return minimum / initial, zero_time / window, below_packet_time / window, blocks, full_packet_budget


def actual_pause_frames(pfc):
    # A port without a counter row has never transmitted a pause frame.
    return pfc[9] or 0


def application_metrics(case, tasks):
    """Measure whole collectives and requests only after every labeled task completes."""
    tasks_by_id = {task[0]: task for task in tasks}
    releases = {int(row["taskId"]): int(row["delay"][:-2]) / 1000
                for row in read_csv(case / "traffic.csv") if not row["dependOnPhases"]}
    grouped = defaultdict(list)
    for label in read_csv(case / "flow_labels.csv"):
        for key in ("collective_iter", "req_id"):
            if label.get(key):
                grouped[key, label[key]].append(tasks_by_id[int(label["taskId"])])
    durations = defaultdict(list)
    for (key, group), members in grouped.items():
        if any(task[11] is None for task in members):
            continue
        if key == "req_id":
            start = min(releases[task[0]] for task in members)
        else:
            start = min(task[9] for task in members)
            durations[group.split(":", 1)[0]].append(max(task[10] for task in members) - start)
        durations[key].append(max(task[10] for task in members) - start)
    result = {}
    for key, prefix in (("collective_iter", "cct"), ("ring", "ring_cct"), ("moe", "moe_cct"),
                        ("req_id", "req_kv")):
        values = durations[key]
        result.update({
            f"{prefix}_complete_groups": len(values),
            f"{prefix}_mean_us": mean(values) if values else None,
            f"{prefix}_p95_us": percentile(values, 95),
            f"{prefix}_p99_us": percentile(values, 99),
        })
    return result


def summarize(case):
    config = json.loads((case / "run.json").read_text())
    scenario, profile, baseline, seed = ident = tuple(
        config[key] for key in ("scenario", "profile", "baseline", "rng_run")
    )
    window = config["load_end_us"] * PS_PER_US
    stop = config["stop_ms"] * PS_PER_MS
    if config["status"] != "exited":
        raise ValueError(f"{case} ended with status {config['status']}")
    log = (case / "simulator.log").read_text(errors="replace")
    drops = re.search(r"Runtime packet drops:\s*(\d+)", log)
    if not drops:
        raise ValueError(f"Run lacks final drop statistics: {case}")
    names = {int(row["nodeId"]): row["name"] for row in read_csv(case / "node_labels.csv")}
    tasks, _ = collect_tasks(case, stop)
    task_roles = {(t[5], t[0]): t[2] for t in tasks}
    received, repeated_packets, flow_classes = receive_payload(case, window, task_roles)
    cuts = sender_cuts(case, window, flow_classes)
    result = dict(scenario=scenario, profile=profile, baseline=baseline, rng_run=seed,
                  runtime_drops=int(drops[1]), repeated_tp_receives=repeated_packets,
                  load_end_us=config["load_end_us"],
                  incomplete_tasks=sum(task[11] is None for task in tasks))
    for role, prefix in ROLE_NAMES.items():
        group = [t for t in tasks if t[2] == role]
        fct = [t[11] for t in group if t[11] is not None]
        result.update({
            f"{prefix}_tasks": len(group),
            f"{prefix}_completed": len(fct),
            f"{prefix}_gbps": 8000 * received[role] / window if group else None,
            f"{prefix}_fct_mean_us": mean(fct) if fct else None,
            f"{prefix}_fct_p99_us": percentile(fct, 99),
            f"{prefix}_sender_cut_events": len(cuts[role]),
            f"{prefix}_min_cut_rate_gbps": min(cuts[role], default=None),
        })

    rows = []
    pause = {(r[0], r[1]): r for r in
             collect_pfc(case, window, "exited", collect_s1_samples(case, window))
             if r[2] == "all" and r[3] == "PFC_DYNAMIC"}
    rnic_pause = []
    leaf_frames = leaf_uplink_frames = 0
    credit_results = []
    host_cc_marks = 0
    for (node, port), item in pause.items():
        name = names[node]
        frames = actual_pause_frames(item)
        rows.extend(((*ident, name, port, "TX_PFC_PAUSE_FRAMES", "all", frames),
                     (*ident, name, port, "PFC_PAUSE_FRACTION", "any-vl", item[7])))
        if name.endswith("RNIC"):
            rnic_pause.append((frames, item[7]))
        elif name.startswith("Leaf_"):
            leaf_frames += frames
            # The generator connects the two spines before adding each leaf's hosts.
            if port < 2:
                leaf_uplink_frames += frames

    for node, name in names.items():
        if not name.endswith("RNIC"):
            continue
        # Locate PCIe by the installed model, independently of RNIC port numbering.
        pcie, = [int(row["portId"]) for row in read_csv(case / "port_fc.csv")
                 if int(row["nodeId"]) == node and row["fcType"].startswith("CBFC")]
        runlog = case / "runlog"
        trace = runlog / f"CbfcTrace_node_{node}_port_{pcie}.csv"
        marks = runlog / f"DcqcnMarkTrace_node_{node}_port_{pcie}.csv"
        if marks.is_file():
            host_cc_marks += sum(int(row["time_ps"]) <= window for row in trace_rows(marks))
        lane = 1 if baseline == "b4" else 0
        initial = PROFILES[profile]["credit_cells"] * 160
        minimum, zero, below, blocks, packet_budget = credit_metrics(trace, window, initial, lane)
        credit_results.append((minimum, zero, below, blocks[1], blocks[7]))
        for metric, value in (("CREDIT_MIN_FRACTION", minimum), ("CREDIT_ZERO_FRACTION", zero),
                              ("CREDIT_BELOW_PACKET_FRACTION", below),
                              ("CREDIT_LARGEST_PACKET_DEBIT_BYTES", packet_budget)):
            rows.append((*ident, name, pcie, metric, f"vl{lane}", value))
        for vl, count in sorted(blocks.items()):
            rows.append((*ident, name, pcie, "CREDIT_BLOCK_EVENTS", f"vl{vl}", count))

    frames = sum(n for n, _ in rnic_pause)
    result.update(rnic_count=len(rnic_pause), rnic_tx_pfc_pause_frames=frames,
                  rnic_pause_fraction=max(frac for _, frac in rnic_pause),
                  rnic_pause_kpps=frames * PS_PER_MS / window,
                  leaf_tx_pfc_pause_frames=leaf_frames if scenario in (SCENARIOS[-1], REAL_SCENARIOS[-1]) else None,
                  leaf_uplink_tx_pfc_pause_frames=leaf_uplink_frames if scenario in (SCENARIOS[-1], REAL_SCENARIOS[-1]) else None,
                  rnic_host_cc_marks=host_cc_marks,
                  vc0_min_fraction=min(r[0] for r in credit_results) if baseline != "b4" else None,
                  vc0_zero_fraction=max(r[1] for r in credit_results) if baseline != "b4" else None,
                  vc0_below_packet_fraction=max(r[2] for r in credit_results) if baseline != "b4" else None,
                  oracle_hp_vl_min_fraction=min(r[0] for r in credit_results) if baseline == "b4" else None,
                  oracle_hp_vl_zero_fraction=max(r[1] for r in credit_results) if baseline == "b4" else None,
                  hp_credit_block_events=sum(r[3] for r in credit_results),
                  lp_credit_block_events=sum(r[4] for r in credit_results))
    if config.get("workload_mode") == "real_trace":
        result.update(application_metrics(case, tasks))
    return result, rows


def plot(results, output, profile):
    import matplotlib
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt
    from matplotlib.patches import Patch

    selected = defaultdict(list)
    for row in results:
        if row["profile"] == profile:
            selected[row["scenario"], row["baseline"]].append(row)
    scenarios = [s for s in SCENARIO_NAMES if any((s, b) in selected for b in BASELINES)]
    is_real = any(s in REAL_SCENARIOS for s in scenarios)
    colors = ("#374F67", "#A34C29", "#007E86", "#8063AD")
    panels = (
        ("hp_gbps", "HP goodput (Gb/s)", "(a)", 1),
        ("hp_fct_p99_us", "HP FCT p99 (µs)", "(b)", 1),
        ("rnic_tx_pfc_pause_frames", "RNIC TX PFC pause frames", "(c)", 1),
        ("vc0_below_packet_fraction", "VC0 below packet budget (%)", "(d)", 100),
    )
    if is_real:
        panels += (
            ("cct_mean_us", "Collective completion time (µs)", "(e)", 1),
            ("req_kv_p99_us", "Request KV p99 (µs)", "(f)", 1),
        )
    plt.rcParams.update({"font.size": 9, "pdf.fonttype": 42, "axes.spines.top": False,
                         "axes.spines.right": False, "axes.labelcolor": "#202A32"})
    figure, axes = plt.subplots(2, 3 if is_real else 2,
                                figsize=(11.2 if is_real else 7.4, 4.8), layout="constrained")
    for ax, (field, ylabel, panel, multiplier) in zip(axes.flat, panels):
        for j, (baseline, color) in enumerate(zip(BASELINES, colors)):
            for i, scenario in enumerate(scenarios):
                group = selected[scenario, baseline]
                values = [row[field] * multiplier for row in group if row.get(field) is not None]
                if not values:
                    continue
                x = i + 0.2 * (j - 1.5)
                central = mean(values)
                interval = ([central - min(values)], [max(values) - central])
                ax.bar(x, central, width=0.18, color=color, zorder=2,
                       yerr=interval if len(values) > 1 else None, capsize=2)
        ax.set_xticks(range(len(scenarios)), [SCENARIO_NAMES[name] for name in scenarios])
        ax.set_ylabel(ylabel)
        ax.set_title(panel, loc="left", fontweight="bold", fontsize=9)
        ax.grid(axis="y", alpha=0.2)
        ax.set_axisbelow(True)
    legend = ("B1 DCQCN + PFC", "B2 HostCC-style", "B3 VOQ only", "B4 Multi-VC oracle")
    figure.legend([Patch(color=c) for c in colors], legend, loc="outside upper center",
                  ncol=4, frameon=False, fontsize=8)
    for suffix in ("png", "pdf"):
        figure.savefig(output / f"baseline_comparison_{profile}.{suffix}", dpi=350)
    plt.close(figure)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("runs", type=Path, nargs="+")
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--figure-profile", nargs="+", choices=PROFILES, default=["gen5_400g"])
    args = parser.parse_args()
    cases = case_dirs(args.runs)
    if not cases:
        parser.error("No baseline runs found")
    results, ports = [], []
    for case in cases:
        summary, rows = summarize(case)
        results.append(summary)
        ports.extend(rows)
    args.output.mkdir(parents=True, exist_ok=True)
    fields = dict.fromkeys(key for row in results for key in row)
    write_csv(args.output / "baseline_summary.csv", ",".join(fields),
              ([row.get(key) for key in fields] for row in results))
    write_csv(args.output / "baseline_ports.csv", PORT_FIELDS, ports)
    figures = args.output / "figures"
    figures.mkdir(exist_ok=True)
    for profile in args.figure_profile:
        if any(r["profile"] == profile for r in results):
            plot(results, figures, profile)
    print(f"Summarized {len(results)} runs into {args.output}")


if __name__ == "__main__":
    main()
