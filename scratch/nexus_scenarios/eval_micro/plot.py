#!/usr/bin/env python3
"""Render one standalone PNG/PDF figure per ablation from verified case traces."""
import argparse
from pathlib import Path

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
import numpy as np

from analyze import rows

COLORS = ("#536b86", "#007b78", "#ba532e", "#815f93")
LINESTYLES = ("-", "--", "-.", ":")
TITLES = {
    1: ("trigger_mode", "Destination trigger modes"),
    2: ("rtt_floor", "RTT floor under reverse-path pollution"),
    3: ("probe_epoch", "Probe-epoch lock"),
    4: ("credit_rebound", "Credit rebound after a synchronized burst"),
    5: ("direct_cnp", "Direct CNP sender response"),
    6: ("dynamic_threshold", "Dynamic VOQ threshold"),
    7: ("shared_hop", "Shared-hop linkage"),
    8: ("hp_guard", "HP emergency guard"),
    9: ("causal_attribution", "Causal host yield"),
    10: ("split_mode", "Local copy splitting"),
}
plt.rcParams.update({
    "font.family": "DejaVu Sans",
    "font.size": 9,
    "axes.spines.top": False,
    "axes.spines.right": False,
    "axes.axisbelow": True,
    "axes.titlelocation": "left",
    "axes.titleweight": "bold",
    "legend.frameon": False,
    "pdf.fonttype": 42,
    "figure.dpi": 125,
})


def number(row, field):
    value = row[field]
    return float(value) if value else np.nan


def items(data, variant):
    return [r for r in data if r["variant"] == variant]


def series(root, row, kind):
    source = (root/"series"/f"mb{int(row['group']):02}"/row["point"]/row["variant"]/(kind+".csv"))
    return list(rows(source))


def frame(count=2):
    fig, axes = plt.subplots(1, count, figsize=(3.65*count, 2.75), layout="constrained")
    return fig, np.ravel(axes)


def key(data, point, variant):
    return next(r for r in data if r["point"] == point and r["variant"] == variant)


def bars(ax, data, field, variants, points, labels=None):
    x = np.arange(len(points))
    width = .76/len(variants)
    for i, variant in enumerate(variants):
        y = [number(key(data, point, variant), field) for point in points]
        ax.bar(x + (i-(len(variants)-1)/2)*width, y, width*.91, color=COLORS[i],
               label=labels[i] if labels else variant)
    ax.set_xticks(x)


def traces(ax, records, time, value, *, factor=1, div=1, label=None, color=None, style="-",
           step=False, offset=0):
    x = [float(r[time])/div-offset for r in records]
    y = [float(r[value])*factor if r[value] else np.nan for r in records]
    ax.plot(x, y, color=color, label=label, lw=1.1, ls=style,
            drawstyle="steps-post" if step else "default")


def draw(group, data, root):
    binary = ("false", "true")
    labels = ("Off", "On")
    if group == 1:
        fig, axes = plt.subplots(2, 2, figsize=(7.3, 4.5), layout="constrained")
        axes = axes.ravel()
        variants = ("RTT_ONLY", "VOQ_ONLY", "GLOBAL_CREDIT_OR", "DUAL_GATE")
        layout = (("alarm_time_pct", "Healthy alarm time (%)"), ("healthy_gbps", "Healthy goodput (Gb/s)"),
                  ("watch_cnp", "Healthy direct CNPs"), ("xoff_pct", "RNIC XOFF time (%)"))
        for ax, (field, title) in zip(axes, layout):
            bars(ax, data, field, variants, ("healthy-5GBps", "healthy-8GBps"),
                 ("RTT only", "VOQ only", "Global credit OR", "Dual gate"))
            ax.set(xticklabels=["5 GB/s", "8 GB/s"], ylabel=title)
        axes[0].legend(fontsize=7, ncols=2, loc="upper center", bbox_to_anchor=(.5, 1.17))
    elif group == 2:
        fig, axes = frame()
        for index, v in enumerate(binary):
            row = key(data, "PERIODIC_BURST", v)
            trace = series(root, row, "watch_agent")
            if index == 0:
                traces(axes[0], trace, "time_ns", "rtt_ns", div=1000, factor=.001,
                       label="RTT (floor off)", color="#987963")
            traces(axes[0], trace, "time_ns", "rtt_floor_ns", div=1000, factor=.001,
                   label=f"Floor {labels[index].lower()}", color=COLORS[index])
        axes[0].set(xlim=(0, 1400), xlabel="Time (µs)", ylabel="Probe RTT (µs)", title="Periodic +4 µs")
        axes[0].axvspan(1120, 1160, color="#ddd6bd", alpha=.65)
        axes[0].legend(fontsize=7)
        bars(axes[1], data, "alarm_time_pct", binary,
             ("CONSTANT", "PERIODIC_BURST", "D2H_LOAD_COUPLED"), labels)
        axes[1].set(xticklabels=["Constant", "Periodic", "Load-coupled"], ylabel="Alarm time before pulse (%)")
        axes[1].legend()
    elif group == 3:
        fig, axes = frame()
        for i, v in enumerate(binary):
            trace = series(root, key(data, "main", v), "rx")
            traces(axes[0], trace, "time_us", "Gbps", label=labels[i], color=COLORS[i],
                   style=LINESTYLES[i], step=True)
        axes[0].set(xlim=(100, 360), xlabel="Time (µs)", ylabel="HP payload (Gb/s per 10 µs)")
        axes[0].legend()
        vals = [(number(key(data, "main", v), "gate_flips"), COLORS[i]) for i, v in enumerate(binary)]
        axes[1].bar(labels, [value for value, _ in vals], color=[c for _, c in vals], width=.52)
        axes[1].set(ylabel="Gate transitions", title="100–650 µs")
    elif group == 4:
        fig, axes = frame()
        offset = number(key(data, "main", "true"), "first_tie_us") + 100
        for i, v in enumerate(binary):
            row = key(data, "main", v)
            traces(axes[0], series(root, row, "target_agent"), "time_ns", "vc0_ratio", div=1000,
                   label=labels[i], color=COLORS[i], style=LINESTYLES[i], offset=offset)
            traces(axes[1], series(root, row, "watch_agent"), "time_ns", "gated", div=1000,
                   label=labels[i], color=COLORS[i], style=LINESTYLES[i], offset=offset, step=True)
        for ax in axes:
            ax.axvline(0, color="#555", lw=.7, ls=":")
            ax.set(xlim=(-5, 25), xlabel="Time relative to first enabled trial (µs)")
        axes[0].set(ylabel="Free VC0 fraction")
        axes[1].set(yticks=[0, 1], yticklabels=["Open", "Gated"], ylabel="Co-burst GPU gate")
        axes[0].legend()
    elif group == 5:
        fig, axes = frame(3)
        for i, v in enumerate(binary):
            row = key(data, "main", v)
            cuts = [r for r in series(root, row, "cuts") if r["sender"] == "Sender_1"]
            axes[0].scatter([float(r["time_us"]) for r in cuts], [float(r["gbps"]) for r in cuts],
                            color=COLORS[i], s=12, label=labels[i], marker=("o", "^")[i])
            traces(axes[1], series(root, row, "tor_queue"), "time_ps", "total_bytes",
                   div=1e6, factor=1/1024, color=COLORS[i], style=LINESTYLES[i])
            pause = [{"time_ps": 0, "tx_pfc_pause_frames": 0}, *series(root, row, "pfc")]
            pause.append({"time_ps": max(650e6, float(pause[-1]["time_ps"])),
                          "tx_pfc_pause_frames": pause[-1]["tx_pfc_pause_frames"]})
            traces(axes[2], pause, "time_ps", "tx_pfc_pause_frames", div=1e6,
                   color=COLORS[i], style=LINESTYLES[i], step=True)
        for ax in axes:
            ax.axvline(100, color="#555", lw=.7, ls=":")
            ax.set(xlim=(90, 650), xlabel="Time (µs)")
        axes[0].set(ylabel="LP rate at CNP cut (Gb/s)")
        axes[0].legend()
        axes[1].set(ylabel="ToR egress queue (KiB)")
        axes[2].set(ylabel="Cumulative RNIC PFC frames")
    elif group == 6:
        fig, axes = frame(3)
        for ax, field, title in zip(axes, ("incast_cnp", "incast_p99_us", "bank_jain_last_100us"),
                                    ("Burst-window CNPs", "Incast P99 FCT (µs)", "Queue Jain index")):
            bars(ax, data, field, binary, ("burst-8", "burst-16"), ("Static", "Dynamic"))
            ax.set(xticklabels=["8 senders", "16 senders"], ylabel=title)
        axes[0].legend()
        axes[-1].set_ylim(0, 1)
    elif group == 7:
        fig, axes = frame(3)
        metrics = (("primary_p99_us", "Shared-path HP P99 (µs)"),
                   ("first_lp_cut_us", "Shared-path LP first cut (µs)"),
                   ("healthy_gbps", "Independent GPU LP goodput (Gb/s)"))
        for ax, (field, title) in zip(axes, metrics):
            ax.bar(labels, [number(key(data, "main", v), field) for v in binary], color=COLORS[:2], width=.5)
            ax.set(ylabel=title)
    elif group == 8:
        fig, axes = frame(3)
        overload = [100, 125, 150, 200]
        for i, v in enumerate(binary):
            selection = [key(data, f"load-{load}", v) for load in overload]
            for ax, field, title in zip(axes, ("pfc", "primary_rx_gbps", "target_voq_steady_kib"),
                                        ("RNIC PFC frames", "HP receiver payload (Gb/s)", "VOQ in last 100 µs (KiB)")):
                ax.plot(overload, [number(row, field) for row in selection], marker=("o", "^")[i],
                        color=COLORS[i], ls=LINESTYLES[i], label=labels[i])
                ax.set(xlabel="Offered/bottleneck rate (%)", ylabel=title, xticks=overload)
        axes[0].legend()
    elif group == 9:
        fig, axes = frame(3)
        shares = list(range(0, 81, 20))
        for i, v in enumerate(("never-yield", "always-yield", "causal")):
            selected = [key(data, f"local-{share}", v) for share in shares]
            for ax, field, ylabel in zip(axes, ("local_gbps", "primary_gbps", "primary_p99_us"),
                                         ("Local goodput (Gb/s)", "HP goodput (Gb/s)", "HP P99 FCT (µs)")):
                ax.plot(shares, [number(row, field) for row in selected], marker=("o", "^", "D")[i],
                        ls=LINESTYLES[i], color=COLORS[i], label=v)
                ax.set(xlabel="Offered local share (%)", ylabel=ylabel, xticks=shares)
        axes[0].legend(fontsize=8)
        axes[2].set_yscale("log")
    else:
        fig, axes = frame()
        sizes = (256, 1024, 4096, 16384)
        for i, v in enumerate(("NO_SPLIT", "FIXED_CHUNK", "ADAPTIVE")):
            label = ("No split", "Fixed 256 KiB", "Adaptive")[i]
            high = [key(data, f"{size}KiB-high", v) for size in sizes]
            low = [key(data, f"{size}KiB-low", v) for size in sizes]
            axes[0].plot(sizes, [number(row, "overhead_pct") for row in high],
                         marker=("o", "^", "D")[i], ls=LINESTYLES[i], color=COLORS[i], label=label)
            axes[1].plot(sizes, [number(row, "primary_p99_us") for row in high],
                         marker=("o", "^", "D")[i], ls=LINESTYLES[i], color=COLORS[i])
            axes[1].plot(sizes, [number(row, "primary_p99_us") for row in low],
                         marker=("o", "^", "D")[i], ls=LINESTYLES[i], color=COLORS[i])
        for ax in axes:
            ax.set_xscale("log", base=2)
            ax.set(xticks=sizes, xticklabels=("256 KiB", "1 MiB", "4 MiB", "16 MiB"))
        axes[0].axhline(5, color="#555", lw=.7, ls=":")
        axes[0].set(ylabel="Simulated launch cost (%)", title="High HP deficit")
        axes[0].legend(fontsize=8)
        axes[1].set(yscale="log", ylabel="HP P99 FCT (µs)", title="High and low HP deficit")
        axes[1].text(.02, .9, "High deficit", transform=axes[1].transAxes)
        axes[1].text(.02, .06, "Low deficit", transform=axes[1].transAxes)
    for ax in axes:
        ax.grid(axis="y", color="#dce2e8", linewidth=.65, alpha=.85)
    return fig


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("results", type=Path)
    args = parser.parse_args()
    for group, (suffix, title) in TITLES.items():
        data = list(rows(args.results / f"mb{group:02}_data.csv"))
        fig = draw(group, data, args.results)
        fig.suptitle(f"µB{group}  {title}", fontsize=13, weight="bold", ha="left", x=.015)
        for extension in ("png", "pdf"):
            fig.savefig(args.results / f"mb{group:02}_{suffix}.{extension}", dpi=400)
        plt.close(fig)


if __name__ == "__main__":
    main()
