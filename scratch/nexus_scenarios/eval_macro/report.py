#!/usr/bin/env python3
"""Publish independent experiment tables and quality-gate outcomes."""
import argparse
import csv
from collections import defaultdict
from pathlib import Path
from statistics import mean

POLICIES = ("b1", "b2", "b3", "nexus", "b4")
LABEL = dict(zip(POLICIES, ("B1", "B2", "B3", "Nexus-v2", "B4")))
TITLE = {"e1": "Agentic RL 与分级 KV 池化", "e2": "训练、存储与 ZeRO 卸载",
         "e3": "多 GPU 共享 NIC 推理", "e4": "阶跃恢复与持续高压",
         "e5": "硬件、网络和本地负载单因素扫描", "e6": "Leaf–Spine 级联与跨 Leaf 租户"}


def read(path):
    if not path.is_file():
        return []
    with path.open(newline="") as stream:
        return list(csv.DictReader(stream))


def write(path, rows):
    if rows:
        fields = list(dict.fromkeys(key for row in rows for key in row))
        with path.open("w", newline="") as stream:
            writer = csv.DictWriter(stream, fieldnames=fields, lineterminator="\n")
            writer.writeheader()
            writer.writerows(rows)


def num(row, key):
    value = row.get(key)
    return float(value) if value not in ("", None) else None


def fmt(value, decimals=2):
    return "—" if value is None else f"{value:,.{decimals}f}"


def ratio(numerator, denominator, factor=1):
    return factor * numerator / denominator if numerator is not None and denominator else None


def reduction(numerator, denominator):
    value = ratio(numerator, denominator, 100)
    return 100 - value if value is not None else None


def aggregate(rows, key):
    values = [num(r, key) for r in rows if r["status"] == "exited" and num(r, key) is not None]
    return mean(values) if values else None


def grouped(rows, fields):
    result = defaultdict(list)
    for row in rows:
        result[tuple(row[k] for k in fields)].append(row)
    return result


def table(headers, rows):
    return "\n".join(["| " + " | ".join(headers) + " |",
                      "| " + " | ".join(["---"] * len(headers)) + " |",
                      *["| " + " | ".join(map(str, row)) + " |" for row in rows]])


def calculations(rows):
    groups = grouped(rows, ("experiment", "variant", "workload", "rng_run", "baseline"))
    for row in rows:
        exp, variant, work, seed, policy = (row[k] for k in
                                            ("experiment", "variant", "workload", "rng_run", "baseline"))
        row["acceptance"] = ("pass" if row["status"] == "exited" and
                             num(row, "runtime_drops") == 0 and num(row, "repeated_tp_receives") == 0 and
                             (policy != "nexus" or num(row, "incomplete_tasks") == 0) else "fail")
        if row["status"] != "exited":
            continue

        def ref(baseline, group=variant):
            return next(iter(groups.get((exp, group, work, seed, baseline), [])), {})

        oracle, fifo, hostcc = ref("b4"), ref("b1"), ref("b2")
        if exp == "e5" and not variant.startswith("hp-"):
            if variant.startswith("hw-"):
                hp_variant = variant.replace("hw-", "hp-")
            elif variant in ("rtt-8us", "rtt-32us"):
                hp_variant = variant.replace("rtt-", "hp-")
            else:
                hp_variant = "hp-gen5_400g"
            row.update(hp_b4_pct=ratio(num(row, "hp_gbps"), num(oracle, "hp_gbps"), 100),
                       hp_only_pct=ratio(num(row, "hp_gbps"), num(ref("b4", hp_variant), "hp_gbps"), 100),
                       hp_p99_speedup_over_b4=ratio(num(oracle, "hp_fct_p99_us"), num(row, "hp_fct_p99_us")),
                       hp_p99_speedup_over_b2=ratio(num(hostcc, "hp_fct_p99_us"), num(row, "hp_fct_p99_us")),
                       rnic_pfc_removed_vs_b1_pct=reduction(num(row, "rnic_tx_pfc"), num(fifo, "rnic_tx_pfc")),
                       rnic_pfc_removed_vs_b2_pct=reduction(num(row, "rnic_tx_pfc"), num(hostcc, "rnic_tx_pfc")))
        if exp == "e6":
            for layer in ("leaf_to_spine", "spine_to_leaf"):
                row[f"{layer}_tx_pfc_kpps"] = ratio(num(row, f"{layer}_tx_pfc"),
                                                     num(row, "load_end_us"), 1000)
                row[f"{layer}_removed_vs_b1_pct"] = reduction(num(row, f"{layer}_tx_pfc"),
                                                              num(fifo, f"{layer}_tx_pfc"))
            for b in ("b1", "b3"):
                row[f"victim_p99_speedup_over_{b}"] = ratio(num(ref(b), "victim_fct_p99_us"),
                                                            num(row, "victim_fct_p99_us"))
            row["victim_p99_vs_b4"] = ratio(num(row, "victim_fct_p99_us"), num(oracle, "victim_fct_p99_us"))
        if exp == "e3":
            row["h2d_only_pct"] = ratio(num(row, "qwen_h2d_gbps"),
                                        num(ref("b4", "h2d-only"), "qwen_h2d_gbps"), 100)


FIELDS = {
    "e1": (("moe_cct_mean_us", "MoE 均值 µs"), ("moe_cct_p99_us", "MoE P99 µs"),
           ("request_kv_p99_us", "HP KV P99 µs"), ("hp_gbps", "HP Gb/s"),
           ("rnic_tx_pfc", "RNIC PAUSE"), ("vc0_below_pkt_pct", "VC0 低信用 %"),
           ("tool_selected_hit_pct", "KV 命中 %"), ("tool_pd_mib", "PD MiB")),
    "e2": (("allreduce_cct_mean_us", "AllReduce 均值 µs"), ("allreduce_cct_p99_us", "AllReduce P99 µs"),
           ("hp_gbps", "HP Gb/s"), ("checkpoint_gbps", "Checkpoint Gb/s"), ("rnic_tx_pfc", "RNIC PAUSE"),
           ("zero_d2h_gbps", "ZeRO D2H Gb/s"), ("zero_d2h_completion_pct", "ZeRO D2H 完成 %")),
    "e3": (("hp_gbps", "Chat Gb/s"), ("request_kv_p99_us", "Chat KV P99 µs"), ("rnic_tx_pfc", "RNIC PAUSE"),
           ("vc0_below_pkt_pct", "VC0 低信用 %"), ("qwen_h2d_gbps", "H2D Gb/s"),
           ("h2d_only_pct", "H2D 保留 %"), ("qwen_h2d_p99_us", "H2D P99 µs")),
    "e5": (("hp_gbps", "HP Gb/s"), ("hp_b4_pct", "HP/B4 %"), ("hp_only_pct", "HP/HP-only %"),
           ("hp_fct_p99_us", "HP P99 µs"), ("hp_p99_speedup_over_b4", "P99 B4/本方案"),
           ("hp_p99_speedup_over_b2", "P99 B2/本方案"), ("rnic_tx_pfc", "RNIC PAUSE"),
           ("rnic_pfc_removed_vs_b1_pct", "PFC 较 B1 下降 %"), ("rnic_pfc_removed_vs_b2_pct", "PFC 较 B2 下降 %")),
    "e6": (("leaf_to_spine_tx_pfc", "Leaf→Spine PAUSE"), ("spine_to_leaf_tx_pfc", "Spine→Leaf PAUSE"),
           ("leaf_to_spine_removed_vs_b1_pct", "Leaf→Spine 压制 %"),
           ("spine_to_leaf_removed_vs_b1_pct", "Spine→Leaf 压制 %"),
           ("victim_fct_p99_us", "租户 P99 µs"), ("victim_p99_speedup_over_b1", "租户 P99 B1/本方案"),
           ("victim_p99_speedup_over_b3", "租户 P99 B3/本方案"), ("cluster_gbps", "总 Gb/s"),
           ("hp_gbps", "HP Gb/s"), ("allreduce_cct_mean_us", "Ring 均值 µs"), ("moe_cct_mean_us", "MoE 均值 µs"),
           ("combined_cct_mean_us", "合并 CCT 均值 µs")),
}


def comparison_table(rows, fields):
    groups = grouped(rows, ("variant", "baseline"))
    listings = []
    for variant in dict.fromkeys(row["variant"] for row in rows):
        for baseline in POLICIES:
            subset = groups.get((variant, baseline))
            if not subset:
                continue
            unfinished = [num(r, "incomplete_tasks") for r in subset if num(r, "incomplete_tasks") is not None]
            listings.append([variant, LABEL[baseline], sum(r["status"] == "exited" for r in subset),
                             *[fmt(aggregate(subset, k)) for k, _ in fields],
                             int(sum(unfinished)) if unfinished else "—",
                             ", ".join(sorted({r["status"] for r in subset}))])
    return table(["组合", "方案", "有效 runs", *[label for _, label in fields], "停止时未完成", "状态"], listings)


def phase_table(phases):
    fields = (("hp_gbps", "HP Gb/s"), ("hp_p99_fct_us", "HP P99 µs"), ("hp_tasks", "HP 下发"),
              ("hp_completed_in_phase", "HP 阶段内完成"), ("hp_incomplete", "HP 停止时未完成"),
              ("rnic_tx_pause_kpps", "RNIC PAUSE kpps"), ("hp_cut_recover_cut_cycles", "HP 降速循环"),
              ("lp_cut_recover_cut_cycles", "LP 降速循环"), ("vc0_max_below_full_pkt_pct", "VC0 低信用 %"))
    return table(["形态", "负载", "方案", "阶段", *[label for _, label in fields]],
                 [[p["group"], p["workload"].upper(), LABEL[p["baseline"]], p["phase"],
                   *[fmt(num(p, k), 0 if ("complete" in k or k.endswith(("cycles", "tasks"))) else 2)
                     for k, _ in fields]] for p in phases])


def conclusions(rows, phases):
    groups = grouped(rows, ("experiment", "variant", "baseline"))

    def m(exp, group, baseline, key):
        return aggregate(groups.get((exp, group, baseline), []), key)

    def t(exp, group, baseline, key, decimals=2):
        return fmt(m(exp, group, baseline, key), decimals)

    def comparison(exp, group, key):
        return "，".join(f"{LABEL[b]} {t(exp, group, b, key)}" for b in POLICIES)

    def spread(values):
        clean = [v for v in values if v is not None]
        if not clean:
            return "—"
        low, high = fmt(min(clean)), fmt(max(clean))
        return low if low == high else f"{low}–{high}"

    variants = ("ring-ali", "ring-fb", "rhd-ali", "rhd-fb")
    rec = [r for r in phases if r["group"] == "step" and r["phase"] == "C"]
    recovery = "，".join(w.upper() + " " + "、".join(
        f"{LABEL[b]} {r['hp_completed_in_phase']}/{r['hp_tasks']}"
        for b in ("b2", "nexus") for r in rec if r["workload"] == w and r["baseline"] == b)
        for w in ("w1", "w2", "w3"))
    steady = [num(r, "hp_gbps") for r in phases if r["group"] == "sustained" and
              r["phase"] == "last_2ms" and r["baseline"] == "nexus"]
    steady_runs = [r for r in rows if r["experiment"] == "e4" and r["variant"] == "sustained" and
                   r["baseline"] == "nexus"]
    steady_misses = "、".join(f"{r['workload'].upper()} {r['incomplete_tasks']}" for r in steady_runs)
    sweep = [r for r in rows if r["experiment"] == "e5" and r["baseline"] == "nexus"]
    return {
        "e1": (f"三种子 MoE 平均 CCT 为 {comparison('e1', 'main', 'moe_cct_mean_us')} µs。"
               f"Nexus 的 HP KV P99 为 {t('e1', 'main', 'nexus', 'request_kv_p99_us')} µs，"
               f"完整网络 KV P99 为 {t('e1', 'main', 'nexus', 'all_network_kv_p99_us')} µs，"
               f"HP 吞吐 {t('e1', 'main', 'nexus', 'hp_gbps')} Gb/s，"
               f"RNIC 平均发送 {t('e1', 'main', 'nexus', 'rnic_tx_pfc')} 帧 PAUSE。"),
        "e2": ("Ring/Ali、Ring/Fb、RHD/Ali、RHD/Fb 下 Nexus 平均 AllReduce CCT 依次为 "
               + "、".join(t('e2', v, 'nexus', 'allreduce_cct_mean_us') for v in variants) +
               " µs，同序 B4 为 " + "、".join(t('e2', v, 'b4', 'allreduce_cct_mean_us') for v in variants) +
               f" µs。Nexus 的 RNIC 平均 PAUSE 计数为 "
               f"{spread([m('e2', v, 'nexus', 'rnic_tx_pfc') for v in variants])} 帧，ZeRO D2H 完成率为 "
               f"{spread([m('e2', v, 'nexus', 'zero_d2h_completion_pct') for v in variants])}%。"),
        "e3": (f"零 DRAM RDMA 场景中，Chat 吞吐为 {comparison('e3', 'main', 'hp_gbps')} Gb/s。"
               f"Nexus 的 Chat KV P99 为 {t('e3', 'main', 'nexus', 'request_kv_p99_us')} µs，"
               f"同窗 H2D 吞吐保留 {t('e3', 'main', 'nexus', 'h2d_only_pct')}%，"
               f"RNIC 发送 {t('e3', 'main', 'nexus', 'rnic_tx_pfc', 0)} 帧 PAUSE。"),
        "e4": (f"10 ms 阶跃在 Phase C 结束前的新增 HP 完成数为 {recovery}。"
               f"20 ms 持续窗最后 2 ms 的 Nexus HP 吞吐为 {spread(steady)} Gb/s，"
               f"到 22 ms 时仍有 LP 任务未完成（{steady_misses}）。"),
        "e5": (f"三个单因素扫描中 Nexus 的 HP 吞吐为各档 B4 的 "
               f"{spread([num(r, 'hp_b4_pct') for r in sweep])}%，"
               f"HP P99 为 {spread([num(r, 'hp_fct_p99_us') for r in sweep])} µs，"
               f"Gen3 2× 档 750 µs 内的 Nexus HP 接收吞吐为 "
               f"{t('e5', 'hw-u250_gen3', 'nexus', 'hp_gbps')} Gb/s。"
               f"0× 本地争用时 Nexus 的 HP P99 为 {t('e5', 'local-0x', 'nexus', 'hp_fct_p99_us')} µs，"
               f"同档 B4 为 {t('e5', 'local-0x', 'b4', 'hp_fct_p99_us')} µs。"),
        "e6": (f"16 节点 5 ms 压力窗内，Nexus 的 Leaf→Spine / Spine→Leaf PAUSE 为 "
               f"{t('e6', 'cascade-16', 'nexus', 'leaf_to_spine_tx_pfc', 0)} / "
               f"{t('e6', 'cascade-16', 'nexus', 'spine_to_leaf_tx_pfc', 0)} 帧，"
               f"无关租户 P99 为 {t('e6', 'cascade-16', 'nexus', 'victim_fct_p99_us')} µs，"
               f"同窗 B1 与 B4 分别为 {t('e6', 'cascade-16', 'b1', 'victim_fct_p99_us')}、"
               f"{t('e6', 'cascade-16', 'b4', 'victim_fct_p99_us')} µs。"
               f"750 µs 真实混合窗中 Nexus 的 16-rank Ring 与 4-rank MoE 平均 CCT 为 "
               f"{t('e6', 'real-16', 'nexus', 'allreduce_cct_mean_us')} / "
               f"{t('e6', 'real-16', 'nexus', 'moe_cct_mean_us')} µs。"),
    }


NOTES = {
    "e1": "三种子表格为每种子指标的算术均值。KV P99 只含 HP 入站 KV，完整网络 KV 见 CSV。上下文是 token 上限。缓存档改变模型的三层 LRU 容量。P/D 按 D/P 缩放 PD KV 字节，是入站负载模型。子扫固定请求 ID、释放时刻和集合通信 DAG，单用种子 1。long-* 取独立的后预热长请求 10648，锚定同一记录回放 8K/32K/64K 的实际裁剪和 64K 下的容量对照，长请求档单列。某档无需网络 KV 传输时对应延迟留空。",
    "e2": "CCT 从本轮首个网络成员发出到最后完成。GPU COMPUTE 释放本轮 AllReduce 和 ZeRO。两个 CDF 共用采样节奏，D2H 与 C2M 保持不变。",
    "e3": "用 Coder 的缓存读回量建模本地 H2D LoRA/KV 读入。H2D 保留是混载与 H2D-only 的窗内完成字节吞吐之比。公开 trace 时间精度限制请求样本数，单请求时 P99 等于该请求耗时。",
    "e4": "A/B/C 为 [0,2)、[2,7)、[7,10) ms。HP FCT 和完成数按任务释放阶段分组，吞吐和 PFC 按事件时间分桶。阶段内完成与最终未完成分别列出。持续窗以 18–20 ms 为末段，CUT→RECOVER→CUT 判定为一次循环。",
    "e5": "RTT 档为两跳网络纯传播 RTT，额外串行化和主机延迟由模型产生。Gen3/4/5 为 100/200/400 Gb/s、50/200/400 cells。0× 移除本地 C2M/D2H，保留远端 LP。HP-only 同时移除两者。P99 加速是参考延迟/当前延迟。PFC 参考为零时压制率留空。初跑沿用 Wave-2 的每端口 64/128 KiB headroom，发生 ingress buffer full。以最大档单条网络链路的往返传播时间 16 µs 和 400 Gb/s 算得 800 kB 在途数据，重跑统一采用每端口 1 MiB。初跑状态与丢包随表归档。",
    "e6": "5 ms 和 750 µs 窗分别使用周期压力和真实 Mooncake conversation、16-rank Ring、4-rank Top-2 MoE。规模扩展使用 750 µs 周期负载。16 节点为 4 Leaf/2 Spine，32/64 节点为 8 Leaf/4 Spine，64 节点每 Leaf 两组。PFC 方向由实际端口邻居确定。",
}


def produce(data_dir):
    rows = read(data_dir / "macro_summary.csv")
    phases = read(data_dir / "phases.csv")
    calculations(rows)
    ccts = defaultdict(list)
    for sample in read(data_dir / "samples.csv"):
        if sample["kind"] in ("allreduce_cct", "moe_cct") and sample["duration_us"]:
            ccts[sample["run_id"]].append(float(sample["duration_us"]))
    for row in rows:
        if row["experiment"] == "e6" and ccts.get(row["run_id"]):
            row["combined_cct_mean_us"] = mean(ccts[row["run_id"]])
    write(data_dir / "macro_summary.csv", rows)
    counts = {k: sum((num(r, k) or 0) for r in rows)
              for k in ("runtime_drops", "repeated_tp_receives")}
    fail = [r for r in rows if r["acceptance"] != "pass"]
    unfinished = [r for r in rows if r["baseline"] == "nexus" and (num(r, "incomplete_tasks") or 0) > 0]
    lines = ["# Nexus Wave-4B 宏观实验报告", "",
             "远端运行记录位于 186-tcloud 的 wt-eval-macro/scratch/nexus_scenarios/runs/wave4-macro。", "",
             "仿真器基于 7fa0cc1f，GCC 12 Release。B1 为 DCQCN+PFC，B2 为 HostCC-Style，"
             "B3 为 VOQ-Only，Nexus-v2 使用完整三环及单 VC0，B4 为 Ideal Multi-VC Oracle。", "",
             f"已记录 {len(rows)} 次运行，质量门禁通过 {len(rows)-len(fail)} 次，"
             f"可统计丢包 {counts['runtime_drops']:.0f} 个，重复 TP {counts['repeated_tp_receives']:.0f} 个。"
             f"停止时有任务未完成的 Nexus 运行共 {len(unfinished)} 次。"
             "CCT/FCT 只使用已完成样本。", ""]
    texts = conclusions(rows, phases)
    for experiment, title in TITLE.items():
        lines += [f"## {experiment.upper()} {title}", "", texts[experiment], "", NOTES[experiment], ""]
        subset = [r for r in rows if r["experiment"] == experiment]
        lines += [phase_table(phases) if experiment == "e4" else
                  comparison_table(subset, FIELDS[experiment]), ""]
        figures = sorted(data_dir.glob(f"{experiment}_*.png"))
        lines += [" · ".join(f"[{img.stem}]({img.name}) ([PDF]({img.stem}.pdf))" for img in figures), ""]
    lines += ["## 质量门禁明细", ""]
    if fail:
        lines += [table(["运行", "状态", "丢包", "重复 TP", "未完成", "错误"],
                        [[r["run_id"], r["status"], fmt(num(r, "runtime_drops"), 0),
                          fmt(num(r, "repeated_tp_receives"), 0), fmt(num(r, "incomplete_tasks"), 0),
                          r.get("error", "").replace("|", "/")] for r in fail]), ""]
    initial = read(data_dir / "e5_initial_headroom.csv")
    if initial:
        failed = [r for r in initial if r["status"] != "exited"]
        drops = sum(num(r, "runtime_drops") or 0 for r in initial)
        lines += ["## E5 首轮 headroom 结果", "",
                  f"初跑 {len(initial)} 次，{len(failed)} 次提前停止，共记录 {drops:.0f} 个模拟器丢包。"
                  "该批次与 1 MiB 主结果分别保存。", "", "[E5 首轮完整记录](e5_initial_headroom.csv)", ""]
    diagnostics = read(data_dir / "deadline_diagnostics.csv")
    if diagnostics:
        lines += ["## 额外排空验证", "",
                  "在未通过截止门禁的 Nexus 高压与扫描场景中逐字节复用同一输入，只延长仿真停止时间。"
                  "原截止时刻的门禁结果保留。", "",
                  table(["运行", "原停止 ms", "新停止 ms", "原未完成 HP", "新未完成 HP", "原未完成 LP", "新未完成 LP", "丢包", "重复 TP"],
                        [[r["run_id"], r["original_stop_ms"], r["extended_stop_ms"],
                          r["original_hp_unfinished"], r["extended_hp_unfinished"],
                          r["original_lp_unfinished"], r["extended_lp_unfinished"], r["runtime_drops"],
                          r.get("repeated_tp_receives", "—")] for r in diagnostics]), ""]
    lines += ["[逐运行完整指标](macro_summary.csv) · [E4 阶段](phases.csv) · "
              "[E4 100 µs 时序](bins.csv) · [样本分布](samples.csv) · [端口计数](ports.csv)", ""]
    (data_dir / "MACRO_WORKLOAD_REPORT.md").write_text("\n".join(lines))
    write(data_dir / "experiment_conclusions.csv",
          [dict(experiment=e.upper(), conclusion=sentence) for e, sentence in texts.items()])
    return texts


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("results", type=Path)
    for exp, conclusion in produce(parser.parse_args().results).items():
        print(exp.upper(), conclusion)
