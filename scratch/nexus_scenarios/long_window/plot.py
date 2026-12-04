#!/usr/bin/env python3
"""Render publication-size views of the long-window results using Matplotlib."""
import csv
import sys
from collections import defaultdict
from pathlib import Path

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt
from matplotlib.lines import Line2D

COLORS = dict(b1="#3a5674", b2="#c05727", b3="#07827c", b4="#8054aa")
LABELS = dict(b1="B1 DCQCN + PFC", b2="B2 HostCC", b3="B3 VOQ", b4="B4 Multi-VC")
STYLE = {"b1": "-", "b2": "--", "b3": "-.", "b4": ":"}
plt.rcParams.update({"font.size": 8, "pdf.fonttype": 42, "axes.spines.top": False,
                     "axes.spines.right": False, "axes.labelcolor": "#242b31"})


def read(path):
    with path.open() as stream:
        return list(csv.DictReader(stream))


def value(r, field):
    return float(r[field]) if r.get(field) else float("nan")


def curves(ax, rows, field, override=None):
    for baseline in COLORS:
        selection = [r for r in rows if r["baseline"] == baseline]
        if selection:
            x = [(float(r["begin_us"]) + float(r["end_us"])) / 2000 for r in selection]
            y = [value(r, override if baseline == "b4" and override else field) for r in selection]
            ax.plot(x, y, linestyle=STYLE[baseline], color=COLORS[baseline], linewidth=1.3)


def decorate(ax, ylabel):
    ax.set_ylabel(ylabel)
    ax.grid(axis="y", alpha=0.2)
    ax.set_axisbelow(True)


def finish(fig, path, legend=True):
    if legend:
        handles = [Line2D([0], [0], color=COLORS[b], linestyle=STYLE[b], label=LABELS[b])
                   for b in COLORS]
        fig.legend(handles=handles, loc="upper center", ncol=4, frameon=False)
    for suffix in ("png", "pdf"):
        fig.savefig(path.with_suffix("." + suffix), dpi=300, bbox_inches="tight")
    plt.close(fig)


def step_plot(rows, dest, name, panels):
    fig, axes = plt.subplots(len(panels), 3, figsize=(10, len(panels) * 1.65 + 0.55),
                             sharex=True, sharey="row")
    fig.subplots_adjust(top=0.86 if len(panels) == 2 else 0.90, wspace=0.20, hspace=0.2)
    for col, workload in enumerate(("w1", "w2", "w3")):
        data = [r for r in rows if r["group"] == "step" and r["workload"] == workload
                and float(r["begin_us"]) < 10000]
        for i, (field, label, override) in enumerate(panels):
            ax = axes[i, col]
            ax.axvspan(2, 7, color="#dce5eb", alpha=0.55, linewidth=0)
            curves(ax, data, field, override)
            decorate(ax, label if col == 0 else "")
            ax.set_xlim(0, 10)
            if i == 0:
                ax.set_title(workload.upper(), fontweight="bold")
            if i == len(panels) - 1:
                ax.set_xlabel("Simulated time (ms)")
    finish(fig, dest / name)


def long_plot(rows, dest, group, workloads, panels, name):
    fig, axes = plt.subplots(len(panels), len(workloads), squeeze=False, sharex="col",
                             figsize=(4.8 * len(workloads), 1.62 * len(panels) + 0.65))
    fig.subplots_adjust(top=0.86, wspace=0.27, hspace=0.22)
    for col, workload in enumerate(workloads):
        data = [r for r in rows if r["group"] == group and r["workload"] == workload]
        if not data:
            continue
        load_ms = 20 if group == "sustained" else 2 if group == "cluster-2ms" else 5
        data = [r for r in data if float(r["begin_us"]) < load_ms * 1000]
        for i, (field, ylabel, override) in enumerate(panels):
            ax = axes[i, col]
            curves(ax, data, field, override)
            decorate(ax, ylabel)
            ax.set_xlim(0, load_ms)
            if i == 0:
                ax.set_title(workload.upper(), fontweight="bold")
            if i == len(panels) - 1:
                ax.set_xlabel("Simulated time (ms)")
    finish(fig, dest / name)


def performance_plot(rows, dest):
    sizes = [("short", 0.12), ("perf5", 5), ("perf10", 10), ("sustained", 20)]
    data = []
    for group, ms in sizes:
        row = next((r for r in rows if r["group"] == group and r["workload"] == "w1"
                    and r["baseline"] == "b2" and r["status"] == "exited"), None)
        if row:
            data.append((ms, row))
    fig, axes = plt.subplots(1, 3, figsize=(8.1, 2.55), layout="constrained")
    for ax, field, label, divisor in zip(axes, ("wall_s", "rss_kib", "trace_bytes"),
                                        ("Wall time (s)", "Peak RSS (MiB)", "Trace (MiB)"),
                                        (1, 1024, 2**20)):
        ax.plot([ms for ms, _ in data], [value(row, field) / divisor for _, row in data],
                "o-", color=COLORS["b2"])
        decorate(ax, label)
        ax.set_xlabel("Injection duration (ms)")
    finish(fig, dest / "simulation_cost", legend=False)


def dcqcn_zoom(events, dest):
    fig, axes = plt.subplots(2, 1, figsize=(7.3, 4.9), layout="constrained")
    for ax, group in zip(axes, ("step", "sustained")):
        episodes = defaultdict(list)
        for row in events:
            if (row["group"], row["workload"], row["baseline"], row["role"]) == (group, "w1", "b2", "HP"):
                episodes[row["source"], row["tpn"], row["episode"]].append(row)
        key, flow = max(episodes.items(), key=lambda entry: sum(bool(r["cycle_us"]) for r in entry[1]))
        cycles = [r for r in flow if r["cycle_us"]]
        if not cycles:
            continue
        center = float(cycles[len(cycles) // 2]["time_us"])
        rows = [r for r in flow if center - 1000 <= float(r["time_us"]) < center + 1000]
        x = [float(r["time_us"]) / 1000 for r in rows]
        ax.step(x, [value(r, "current_gbps") for r in rows], where="post", color=COLORS["b2"],
                linewidth=1.35, label="Current rate")
        ax.step(x, [value(r, "target_gbps") for r in rows], where="post", color="#49677e",
                linewidth=0.9, linestyle="--", label="Target rate")
        cuts = [r for r in rows if r["reason"] == "CNP_RATE_CUT"]
        ax.scatter([float(r["time_us"]) / 1000 for r in cuts],
                   [value(r, "current_gbps") for r in cuts], color=COLORS["b2"], s=12,
                   zorder=3, label="CNP cut")
        ax.set_xlim(min(x) - 0.03, max(x) + 0.03)
        ax.set_title(f"W1 B2 {'10 ms step' if group == 'step' else '20 ms sustained'} · "
                     f"sender {key[0]}, TP {key[1]}", loc="left")
        ax.set_xlabel("Simulated time (ms)")
        decorate(ax, "Sender rate (Gb/s)")
    axes[0].legend(loc="upper right", frameon=False, ncol=3)
    finish(fig, dest / "dcqcn_tp_zoom", legend=False)


def main():
    data = Path(sys.argv[1])
    dest = data / "figures"
    dest.mkdir(exist_ok=True)
    rows = read(data / "timeseries_100us.csv")
    step_plot(rows, dest, "step_goodput_and_fct", (
        ("hp_gbps", "HP goodput (Gb/s)", None),
        ("lp_gbps", "LP goodput (Gb/s)", None),
        ("hp_p99_fct_us", "HP P99 FCT (µs)", None)))
    step_plot(rows, dest, "step_flow_control", (
        ("rnic_tx_pause_kpps", "RNIC TX Pause (kpps)", None),
        ("vc0_mean_free_cells", "TX free credit (cells)", "oracle_hp_mean_free_cells"),
        ("host_bottleneck_mean_queue_bytes", "Host queue (B)", None)))
    step_plot(rows, dest, "step_dcqcn", (
        ("hp_sender_mean_gbps", "HP active rate (Gb/s)", None),
        ("hp_sender_min_gbps", "HP min. rate (Gb/s)", None),
        ("hp_rate_cuts", "HP rate cuts / bin", None)))
    long_plot(rows, dest, "sustained", ("w1", "w3"), (
        ("hp_gbps", "HP goodput (Gb/s)", None),
        ("rnic_tx_pause_kpps", "RNIC TX Pause (kpps)", None),
        ("hp_sender_mean_gbps", "HP active rate (Gb/s)", None)), "sustained_20ms")
    for group in ("cluster", "cluster-2ms"):
        if any(r["group"] == group for r in rows):
            long_plot(rows, dest, group, ("cluster",), (
                ("rnic_tx_pause_kpps", "RNIC TX Pause (kpps)", None),
                ("leaf_uplink_tx_pause_kpps", "Leaf→Spine TX Pause (kpps)", None),
                ("spine_tx_pause_kpps", "Spine→Leaf TX Pause (kpps)", None),
                ("victim_gbps", "Cross-leaf victim (Gb/s)", None)), group + "_cascade")
    dcqcn_zoom(read(data / "dcqcn_rate_events.csv"), dest)
    performance_plot(read(data / "performance.csv"), dest)


if __name__ == "__main__":
    main()
