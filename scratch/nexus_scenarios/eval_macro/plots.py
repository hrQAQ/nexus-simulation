#!/usr/bin/env python3
"""Produce publication-size PNG and vector PDF panels for E1–E6."""
import argparse
from pathlib import Path

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
import numpy as np
from matplotlib.lines import Line2D
from matplotlib.patches import Patch

from report import LABEL, POLICIES, aggregate, calculations, grouped, num, read

COLORS = dict(zip(POLICIES, ("#536881", "#ab5d3a", "#8c6eb1", "#00775f", "#2c9cc1")))
WIDTH = 0.16

plt.rcParams.update({"font.family": "DejaVu Sans", "font.size": 9, "pdf.fonttype": 42,
                     "axes.spines.top": False, "axes.spines.right": False,
                     "xtick.major.size": 2.5, "ytick.major.size": 2.5})


def chart(nrows, ncols, width, height):
    fig, axes = plt.subplots(nrows, ncols, figsize=(width, height), squeeze=False,
                             constrained_layout=True)
    return fig, axes


def axis_style(ax, ylabel):
    ax.set_ylabel(ylabel)
    ax.grid(axis="y", alpha=0.22)
    ax.set_axisbelow(True)


def save(fig, path, lines=False):
    handles = [(Line2D([0], [0], color=COLORS[b], lw=1.8) if lines else
                Patch(facecolor=COLORS[b])) for b in POLICIES]
    # An invisible layout panel reserves a consistent legend above the axes.
    fig.legend(handles, [LABEL[b] for b in POLICIES], loc="upper center",
               bbox_to_anchor=(0.5, 1.055), ncol=5, frameon=False)
    for extension in ("png", "pdf"):
        fig.savefig(path.with_suffix("." + extension), dpi=350, bbox_inches="tight",
                    pad_inches=0.12, facecolor="white")
    plt.close(fig)


def bars(ax, subset, variants, key, ylabel, *, labels=None, ref=None):
    groups = grouped(subset, ("variant", "baseline"))
    for j, baseline in enumerate(POLICIES):
        for i, variant in enumerate(variants):
            runs = groups.get((variant, baseline), [])
            avg = aggregate(runs, key)
            if avg is None:
                continue
            values = [num(r, key) for r in runs if r["status"] == "exited" and num(r, key) is not None]
            x = i + (j - 2) * WIDTH
            interval = [[avg - min(values)], [max(values) - avg]] if len(values) > 1 else None
            ax.bar(x, avg, WIDTH * 0.93, color=COLORS[baseline], yerr=interval,
                   capsize=2, error_kw={"lw": 0.7})
            if avg == 0:
                ax.scatter(x, 0, marker="_", color=COLORS[baseline], s=24, linewidths=1.4,
                           zorder=4, clip_on=False)
    if ref is not None:
        ax.axhline(ref, color="#242424", ls="--", lw=0.8)
    ax.set_xticks(range(len(variants)))
    ax.set_xticklabels(labels or variants)
    axis_style(ax, ylabel)


def cdf(ax, samples, mapping, variant, kind):
    curves = {}
    for r in samples:
        row = mapping[r["run_id"]]
        if row["variant"] == variant and r["kind"] == kind and r["duration_us"]:
            curves.setdefault(row["baseline"], []).append(float(r["duration_us"]))
    for baseline in POLICIES:
        values = sorted(curves.get(baseline, []))
        if values:
            ax.step([values[0], *values], np.arange(len(values) + 1) / len(values), where="post",
                    color=COLORS[baseline], lw=1.5, marker="o" if len(values) < 4 else None, ms=3)
    axis_style(ax, "Empirical CDF")
    ax.set_ylim(0, 1.04)


def e1(rows, dest):
    fig, axes = chart(2, 2, 7.6, 4.8)
    for ax, key, label in zip(axes.flat,
                              ("moe_cct_mean_us", "request_kv_p99_us", "hp_gbps", "rnic_tx_pfc"),
                              ("MoE mean CCT (µs)", "HP request KV P99 (µs)", "HP goodput (Gb/s)",
                               "RNIC TX PAUSE frames")):
        ref = aggregate([r for r in rows if r["variant"] == "hp-only"], key) if key == "hp_gbps" else None
        bars(ax, rows, ("main",), key, label, labels=["ToolAgent + MoE + local eviction"], ref=ref)
    save(fig, dest / "e1_agentic_rl")

    fig, axes = chart(2, 3, 10.2, 4.9)
    axes_config = [(("context-8k", "context-32k", "context-64k"), ("8K", "32K", "64K"), "Max context"),
                   (("cache-50pct", "cache-100pct", "cache-200pct"), ("0.5×", "1×", "2×"), "KV cache capacity"),
                   (("1p1d", "1p2d", "2p1d"), ("1P1D", "1P2D", "2P1D"), "Prefill / decode")]
    for col, (variants, labels, title) in enumerate(axes_config):
        axes[0, col].set_title(title)
        for row, key, label in ((0, "moe_cct_mean_us", "MoE mean CCT (µs)"),
                                (1, "request_kv_p99_us", "HP request KV P99 (µs)")):
            bars(axes[row, col], rows, variants, key, label, labels=labels)
    save(fig, dest / "e1_kv_sweeps")


    fig, axes = chart(2, 2, 7.9, 4.8)
    for col, (variants, labels, title) in enumerate((
            (("long-context-8k", "long-context-32k", "long-context-64k"), ("8K", "32K", "64K"), "Context length"),
            (("long-cache-100pct", "long-cache-400pct", "long-cache-800pct"), ("1×", "4×", "8×"), "KV cache capacity"))):
        axes[0, col].set_title(title)
        bars(axes[0, col], rows, variants, "moe_cct_mean_us", "MoE mean CCT (µs)", labels=labels)
        bars(axes[1, col], rows, variants, "request_kv_p99_us", "HP request KV P99 (µs)", labels=labels)
    save(fig, dest / "e1_long_context")


def e2(rows, dest):
    fig, axes = chart(2, 2, 9.5, 5.0)
    variants = ("ring-ali", "ring-fb", "rhd-ali", "rhd-fb")
    names = ("Ring / Ali", "Ring / Fb", "RHD / Ali", "RHD / Fb")
    for ax, (key, label) in zip(axes.flat, (
            ("allreduce_cct_mean_us", "AllReduce mean CCT (µs)"),
            ("checkpoint_gbps", "Checkpoint goodput (Gb/s)"),
            ("rnic_tx_pfc", "RNIC TX PAUSE frames"),
            ("zero_d2h_gbps", "ZeRO D2H goodput (Gb/s)"))):
        bars(ax, rows, variants, key, label, labels=names)
    save(fig, dest / "e2_training_offload")


def e3(rows, samples, dest):
    fig, axes = chart(2, 2, 7.6, 5.0)
    for ax, key, label in zip(axes.flat, ("hp_gbps", "rnic_tx_pfc", "h2d_only_pct"),
                              ("Chat goodput (Gb/s)", "RNIC TX PAUSE frames",
                               "H2D / H2D-only goodput (%)")):
        ref = (aggregate([r for r in rows if r["variant"] == "hp-only"], key) if key == "hp_gbps"
               else 100 if key == "h2d_only_pct" else None)
        bars(ax, rows, ("main",), key, label, labels=["Qwen Chat + Coder"], ref=ref)
    cdf(axes[1, 1], samples, {r["run_id"]: r for r in rows}, "main", "request_kv")
    axes[1, 1].set_xlabel("Chat request KV completion time (µs)")
    save(fig, dest / "e3_shared_nic_inference")


def e4(series, phases, dest):
    panels = (("hp_gbps", "HP goodput (Gb/s)"), ("rnic_tx_pause_kpps", "RNIC PAUSE (kpps)"),
              ("vc0_max_below_full_pkt_pct", "VC0 below budget (%)"),
              ("hp_sender_mean_gbps", "Active HP rate (Gb/s)"))
    for group, workloads, end_ms in (("step", ("w1", "w2", "w3"), 10),
                                     ("sustained", ("w1", "w3"), 20)):
        fig, axes = chart(len(panels), len(workloads), 3.5 * len(workloads), 7.5)
        for col, workload in enumerate(workloads):
            axes[0, col].set_title(workload.upper())
            for row_idx, (key, label) in enumerate(panels):
                ax = axes[row_idx, col]
                if group == "step":
                    ax.axvspan(2, 7, color="#e5e9ed", alpha=0.7, zorder=0)
                else:
                    ax.axvspan(18, 20, color="#e5e9ed", alpha=0.7, zorder=0)
                for b in POLICIES:
                    rows = [r for r in series if r["workload"] == workload and r["group"] == group
                            and r["baseline"] == b and float(r["begin_us"]) < end_ms * 1000]
                    if rows:
                        x = [(float(r["begin_us"]) + float(r["end_us"])) / 2000 for r in rows]
                        y = [num(r, key) if num(r, key) is not None else np.nan for r in rows]
                        ax.plot(x, y, color=COLORS[b], lw=1.4 if b == "nexus" else 0.95,
                                linestyle="--" if b == "b4" else "-", alpha=0.95)
                if group == "step" and row_idx == 0:
                    flow = {r["baseline"]: r for r in phases if r["group"] == group and
                            r["workload"] == workload and r["phase"] == "C"}
                    comparisons = [f"{LABEL[b]} {flow[b]['hp_completed_in_phase']}/{flow[b]['hp_tasks']}"
                                   for b in ("nexus", "b2") if b in flow]
                    ax.set_title(workload.upper() + "\nPhase C  " + " · ".join(comparisons), fontsize=9)
                axis_style(ax, label if col == 0 else "")
                ax.set_xlim(0, end_ms)
                if row_idx == len(panels) - 1:
                    ax.set_xlabel("Simulated time (ms)")
        save(fig, dest / f"e4_{group}_100us", lines=True)


def e5(rows, dest):
    configs = (
        (("hw-u250_gen3", "hw-gen4_200g", "hw-gen5_400g"), ("Gen3", "Gen4", "Gen5"), "Hardware generation"),
        (("rtt-8us", "rtt-16us", "rtt-32us"), ("8", "16", "32"), "Network RTT (µs)"),
        (("local-0x", "local-1x", "local-2x", "local-3x"), ("0×", "1×", "2×", "3×"), "Local contention"),
    )
    fig, axes = chart(3, 3, 10.8, 6.5)
    for col, (variants, labels, title) in enumerate(configs):
        axes[0, col].set_title(title)
        for row, key, label in ((0, "hp_b4_pct", "HP goodput / B4 (%)"),
                                (1, "hp_fct_p99_us", "HP FCT P99 (µs)"),
                                (2, "rnic_tx_pfc", "RNIC TX PAUSE frames")):
            bars(axes[row, col], rows, variants, key, label, labels=labels, ref=100 if row == 0 else None)
    save(fig, dest / "e5_one_factor_sweeps")


def e6(rows, samples, dest):
    fig, axes = chart(2, 3, 10.7, 5.3)
    layers = ("rnic_tx_pfc", "leaf_to_host_tx_pfc", "leaf_to_spine_tx_pfc", "spine_to_leaf_tx_pfc")
    mapping = {r["run_id"]: r for r in rows}
    for i, (variant, title) in enumerate((("cascade-16", "16 nodes · 5 ms pressure"),
                                          ("real-16", "16 nodes · 750 µs mixed trace"))):
        ax = axes[i, 0]
        for j, b in enumerate(POLICIES):
            subset = [r for r in rows if r["variant"] == variant and r["baseline"] == b]
            values = [aggregate(subset, key) for key in layers]
            x = np.arange(len(layers)) + (j - 2) * WIDTH
            if all(v is not None for v in values):
                ax.bar(x, values, width=WIDTH * 0.94, color=COLORS[b])
        ax.set_xticks(range(len(layers)))
        ax.set_xticklabels(["RNIC", "Leaf→Host", "Leaf→Spine", "Spine→Leaf"], fontsize=7)
        ax.set_title(title)
        axis_style(ax, "TX PAUSE frames")
        cdf(axes[i, 1], samples, mapping, variant, "victim_fct")
        axes[i, 1].set_xlabel("Independent tenant FCT (µs)")
        axes[i, 1].set_xscale("log")
    scales = ("scale-16", "scale-32", "scale-64")
    bars(axes[0, 2], rows, scales, "victim_fct_p99_us", "Independent tenant P99 (µs)",
         labels=("16", "32", "64"))
    axes[0, 2].set_title("Scale-out pressure")
    bars(axes[1, 2], rows, scales, "cluster_gbps", "Cluster goodput (Gb/s)", labels=("16", "32", "64"))
    axes[1, 2].set_xlabel("Hosts")
    save(fig, dest / "e6_pfc_cascade_and_isolation")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("results", type=Path)
    dest = parser.parse_args().results
    rows = read(dest / "macro_summary.csv")
    calculations(rows)
    groups = {f"e{i}": [r for r in rows if r["experiment"] == f"e{i}"] for i in range(1, 7)}
    all_samples = read(dest / "samples.csv")

    def samples(exp):
        return [r for r in all_samples if r["run_id"].startswith(exp + "-")]

    e1(groups["e1"], dest)
    e2(groups["e2"], dest)
    e3(groups["e3"], samples("e3"), dest)
    e4(read(dest / "bins.csv"), read(dest / "phases.csv"), dest)
    e5(groups["e5"], dest)
    e6(groups["e6"], samples("e6"), dest)


if __name__ == "__main__":
    main()
