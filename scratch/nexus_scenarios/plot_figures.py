#!/usr/bin/env python3
"""Render headless PDF and 300 DPI PNG figures from parse_metrics.py tables."""
import argparse
from pathlib import Path

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt
import pandas as pd
import seaborn as sns
from matplotlib.lines import Line2D
from matplotlib.patches import Patch
from matplotlib.ticker import PercentFormatter

TITLES = {
    "w1_agentic_rl_single_host": "W1 · Agentic RL and KV pooling",
    "w2_offload_storage_single_host": "W2 · Offload and checkpointing",
    "w3_multi_gpu_shared_nic": "W3 · Shared NIC across GPUs",
    "cluster_16node_leaf_spine": "16-host leaf-spine",
}
ROLE_COLORS = dict(zip(("HP", "LP", "victim", "local"), sns.color_palette("colorblind", 4)))
VARIANT = ["profile", "vc_mode", "fc_model"]


def panels(scenarios):
    cols = min(2, len(scenarios))
    rows = (len(scenarios) + cols - 1) // cols
    fig, axes = plt.subplots(rows, cols, figsize=(5.3 * cols, 3.6 * rows),
                             squeeze=False, layout="constrained")
    for ax in list(axes.flat)[len(scenarios):]:
        ax.set_visible(False)
    for scenario, ax in zip(scenarios, axes.flat):
        ax.set_title(TITLES.get(scenario, scenario), loc="left")
    return fig, dict(zip(scenarios, axes.flat))


def save(fig, output, name):
    for suffix in ("png", "pdf"):
        fig.savefig(output / f"{name}.{suffix}", dpi=300, bbox_inches="tight")
    plt.close(fig)


def variant_label(key, separator="\n"):
    profile, vc_mode, fc_model = key
    return separator.join((profile, vc_mode)) + (separator + fc_model if fc_model != "s1-port-fc" else "")


def throughput(output, flows, scenarios):
    fig, axes = panels(scenarios)
    for scenario, ax in axes.items():
        rows = flows[flows.scenario == scenario]
        if rows.empty:
            ax.text(0.5, 0.5, "No completed runs", transform=ax.transAxes, ha="center")
            continue
        rates = rows.groupby([*VARIANT, "run_id", "role"]).window_goodput_gbps.sum()
        average = rates.groupby(level=[0, 1, 2, 4]).mean().unstack("role", fill_value=0)
        average.plot.bar(ax=ax, color=[ROLE_COLORS[role] for role in average],
                         width=0.8, legend=False)
        ax.set_xticklabels([variant_label(key) for key in average.index], rotation=0)
        ax.set_xlabel("")
        ax.set_ylabel("Payload goodput (Gbps)")
    roles = [Patch(color=color, label=role) for role, color in ROLE_COLORS.items()
             if role in set(flows.role)]
    if roles:
        fig.legend(handles=roles, loc="outside lower center", frameon=False, ncols=len(roles))
    save(fig, output, "throughput")


def fct(output, tasks, scenarios):
    fig, axes = panels(scenarios)
    styles = ("-", "--", "-.", ":")
    variants = sorted(set(tasks[VARIANT].itertuples(index=False, name=None)))
    variant_styles = {variant: styles[i % len(styles)] for i, variant in enumerate(variants)}
    for scenario, ax in axes.items():
        rows = tasks[(tasks.scenario == scenario) & (tasks.fct_us > 0)]
        if rows.empty:
            ax.text(0.5, 0.5, "No completed tasks", transform=ax.transAxes, ha="center")
            continue
        for key, frame in rows.groupby([*VARIANT, "role"]):
            variant, role = key[:-1], key[-1]
            values = frame.fct_us.sort_values().to_numpy()
            ax.step(values, (1 + pd.RangeIndex(len(values))) / len(values), where="post",
                    color=ROLE_COLORS[role], linestyle=variant_styles[variant], alpha=0.8)
        ax.set_xscale("log")
        ax.set_xlabel("Flow completion time (µs)")
        ax.set_ylabel("Empirical CDF")
    roles = [Patch(color=color, label=role) for role, color in ROLE_COLORS.items()
             if role in set(tasks.role)]
    modes = [Line2D([], [], color="black", linestyle=style,
                    label=variant_label(variant, " / ")) for variant, style in variant_styles.items()]
    if roles or modes:
        fig.legend(handles=roles + modes, loc="outside lower center", frameon=False, ncols=4)
    save(fig, output, "fct_cdf")


def pfc_pause(output, pfc, scenarios):
    fig, axes = panels(scenarios)
    for scenario, ax in axes.items():
        rows = pfc[(pfc.scenario == scenario) & (pfc.priority == "all")].dropna(
            subset=["pause_fraction"]
        )
        if rows.empty:
            ax.text(0.5, 0.5, "No PFC observations", transform=ax.transAxes, ha="center")
            continue
        per_run = rows.groupby([*VARIANT, "run_id"]).agg(
            pause_fraction=("pause_fraction", "max"),
            pause_frames=("estimated_tx_pause_frames", "sum"),
        )
        average = per_run.groupby(level=[0, 1, 2]).mean()
        positions = list(range(len(average)))
        ax.bar(positions, average.pause_fraction, width=0.56, color=sns.color_palette("colorblind")[0])
        ax.set_xticks(positions, [variant_label(key) for key in average.index])
        ax.set_ylim(0, min(1.15, max(0.1, 1.22 * average.pause_fraction.max())))
        ax.yaxis.set_major_formatter(PercentFormatter(1.0))
        ax.set_ylabel("Max port pause fraction")
        for index, (fraction, frames) in enumerate(average.itertuples(index=False, name=None)):
            ax.annotate(f"≈ {frames:.0f} frames", (index, fraction), xytext=(0, 4),
                        textcoords="offset points", ha="center", fontsize=8)
    save(fig, output, "pfc_pause")


def credits(output, credit):
    fig, axes = panels(list(dict.fromkeys(credit.scenario)))
    for scenario, ax in axes.items():
        rows = credit[credit.scenario == scenario]
        groups = rows.groupby(["run_id", "node_id", "port_id"])
        for (_, node, port), frame in groups:
            frame = frame.sort_values("time_us", kind="stable")
            profile, seed = frame.iloc[0][["profile", "rng_run"]]
            label = f"{profile} · {node}:{port}"
            if pd.notna(seed):
                label += f" · seed {int(seed)}"
            ax.step(frame.time_us, frame.available_credit_bytes / 1024, where="post",
                    linewidth=1, alpha=0.75, label=label)
        ax.set_xlabel("Simulation time (µs)")
        ax.set_ylabel("VC0 remaining credit (KiB)")
        if groups.ngroups <= 8:
            ax.legend(fontsize=7, frameon=False, ncols=2, loc="upper center",
                      bbox_to_anchor=(0.5, -0.19))
    save(fig, output, "vc0_credit")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("metrics", type=Path)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--credit-port", metavar="NODE:PORT", nargs="+",
                        help="Optional node:port filter on the VC0 panel")
    args = parser.parse_args()
    tables = {name: pd.read_csv(args.metrics / f"{name}.csv")
              for name in ("runs", "flows", "tasks", "pfc", "vc0_credit")}
    sns.set_theme(style="ticks", context="paper", font_scale=1.25,
                  rc={"pdf.fonttype": 42, "axes.spines.top": False, "axes.spines.right": False})
    args.output.mkdir(parents=True, exist_ok=False)
    valid_status = ("exited", "manual")
    flows = tables["flows"][tables["flows"].status.isin(valid_status)]
    tasks = tables["tasks"][tables["tasks"].status.isin(valid_status)]
    pfc = tables["pfc"][tables["pfc"].status.isin(valid_status)]
    profiles = tables["runs"].profile.unique()
    for profile in profiles:
        runs = tables["runs"][tables["runs"].profile == profile]
        scenarios = [name for name in TITLES if name in set(runs.scenario)]
        output = args.output if len(profiles) == 1 else args.output / profile
        output.mkdir(exist_ok=True)
        throughput(output, flows[flows.profile == profile], scenarios)
        fct(output, tasks[tasks.profile == profile], scenarios)
        pfc_pause(output, pfc[pfc.profile == profile], scenarios)
    credit = tables["vc0_credit"]
    if args.credit_port:
        credit = credit[(credit.node_id.astype(str) + ":" + credit.port_id.astype(str))
                        .isin(args.credit_port)]
    if not credit.empty:
        credits(args.output, credit)


if __name__ == "__main__":
    main()
