#!/usr/bin/env python3
"""Render the three standard report tables from the analyzed CSVs."""
import csv
import sys
from pathlib import Path


def read(path):
    with path.open() as stream:
        return list(csv.DictReader(stream))


def number(row, key, decimals=1):
    value = row.get(key)
    return f"{float(value):,.{decimals}f}" if value else "—"


def table(headers, rows):
    print("| " + " | ".join(headers) + " |")
    print("| " + " | ".join("---" for _ in headers) + " |")
    for row in rows:
        print("| " + " | ".join(row) + " |")
    print()


def condition(row):
    return row["workload"].upper(), row["baseline"].upper()


def step(rows):
    columns = ("HP Gb/s", "HP P99 µs", "HP 未完成/任务", "LP Gb/s", "RNIC Pause 帧",
               "RNIC kpps", "Pause %", "VC0 不足 %", "HP 速率最低/均值 Gb/s")
    print("## 10 ms 阶跃实验\n")
    for phase in ("A", "B", "C"):
        print(f"### Phase {phase}\n")
        data = []
        for r in rows:
            if r["group"] != "step" or r["phase"] != phase:
                continue
            data.append((*condition(r), number(r, "hp_gbps"), number(r, "hp_p99_fct_us", 2),
                         f"{r['hp_incomplete']}/{r['hp_tasks']}", number(r, "lp_gbps"),
                         number(r, "rnic_tx_pause_frames", 0), number(r, "rnic_tx_pause_kpps"),
                         number(r, "rnic_max_pause_pct", 2), number(r, "vc0_max_below_full_pkt_pct"),
                         f"{number(r, 'hp_sender_min_gbps')}/{number(r, 'hp_sender_mean_gbps')}"))
        table(("场景", "基线", *columns), data)


def sustained(rows):
    print("## 20 ms 持续拥塞\n")
    for phase, title in (("load", "0–20 ms"), ("last_2ms", "末段 18–20 ms")):
        print(f"### {title}\n")
        data = []
        for r in rows:
            if r["group"] != "sustained" or r["phase"] != phase:
                continue
            data.append((*condition(r), number(r, "hp_gbps"), number(r, "lp_gbps"),
                         number(r, "hp_p99_fct_us", 2), f"{r['hp_incomplete']}/{r['hp_tasks']}",
                         number(r, "rnic_tx_pause_kpps"), number(r, "rnic_max_pause_pct", 2),
                         number(r, "vc0_max_below_full_pkt_pct"),
                         f"{number(r, 'hp_sender_min_gbps')}/{number(r, 'hp_sender_mean_gbps')}",
                         r["hp_cut_recover_cut_cycles"]))
        table(("场景", "基线", "HP Gb/s", "LP Gb/s", "HP P99 µs", "HP 未完成/任务", "RNIC kpps",
               "Pause %", "VC0 不足 %", "HP 速率最低/均值 Gb/s", "HP 完整降速周期"), data)


def cluster(rows):
    print("## 16-host Cluster\n")
    data = []
    for r in rows:
        if r["group"] not in ("cluster", "cluster-probe", "cluster-2ms") or r["phase"] != "load":
            continue
        data.append((f"{float(r['end_us']) / 1000:g}", r["baseline"].upper(), number(r, "hp_gbps"),
                     number(r, "victim_gbps"), number(r, "victim_p99_fct_us", 2),
                     f"{r['victim_incomplete']}/{r['victim_tasks']}", number(r, "rnic_tx_pause_kpps"),
                     number(r, "leaf_host_tx_pause_kpps"), number(r, "leaf_uplink_tx_pause_kpps"),
                     number(r, "spine_tx_pause_kpps")))
    table(("ms", "基线", "HP Gb/s", "跨 Leaf 租户 Gb/s", "租户 P99 µs", "租户未完成/任务",
           "RNIC kpps", "Leaf→Host kpps", "Leaf→Spine kpps", "Spine→Leaf kpps"), data)


def performance(rows):
    print("## 仿真成本\n")
    lookup = {r["run_id"]: r for r in rows}
    ids = ("short-w1-b2", "perf5-w1-b2", "perf10-w1-b2", "sustained-w1-b2", "short-full-w1-b2")
    data = []
    for name in ids:
        r = lookup[name]
        data.append((r["load_end_us"], r["stop_ms"], r["tasks"], number(r, "wall_s", 2),
                     f"{float(r['rss_kib']) / 1024:.2f}", f"{float(r['trace_bytes']) / 2**20:.2f}",
                     r["incomplete_tasks"], "完整" if name.startswith("short-full") else "精简"))
    table(("注入 µs", "stop ms", "任务数", "wall s", "RSS MiB", "trace MiB", "未完成", "trace"), data)


def main():
    source = Path(sys.argv[1])
    rows = read(source / "phase_summary.csv")
    step(rows)
    sustained(rows)
    cluster(rows)
    performance(read(source / "performance.csv"))


if __name__ == "__main__":
    main()
