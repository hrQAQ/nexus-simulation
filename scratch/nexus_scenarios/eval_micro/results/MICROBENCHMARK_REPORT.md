# Nexus Wave-4A 逐机制微基准

在 `186-tcloud` 实跑原生 `ub-quick-example`。基线 `7fa0cc1ff29633eb234f13b520f4b071e3ba05a9`，gcc/g++ 12 Release，编译最多 16 路、仿真最多 6 路，固定 RNG seed 17。二进制 SHA-256 为 `89ffa2f667e2ece202405a7a5df0e0bde17c65a63df9e72becae0e98232f401a`。

**73 / 73 个最终配置全部完成**，退出码均为 0，记录到 0 模拟器丢包、0 重复数据 PSN、0 潜在死锁日志。全部比较对的拓扑、流量、路由、标签和端口流控输入逐文件同哈希，网络参数快照仅有指定单属性差异。μB9 以 Causal 为参照构成两组成对比较。

仿真使用 Gen5 / 400 Gb/s 网络、机内单 VC0、固定 PFC 和原生 DCQCN。输入测试期内启动的任务可在随后排空，FCT 纳入这些完成事件，goodput 用窗口内完成任务字节数计算；接收吞吐按每 10 µs 的 TP 有效载荷计算。图中队列点来自 1 µs 端口采样或 Nexus 的原生事件/50 µs 周期快照。单 seed 数字描述已运行场景，无法推断跨种子的置信区间。

[汇总 CSV](microbenchmarks_summary.csv) 含完整数值、运行位置及各用例排空上限。原始配置、模拟器日志和 trace 位于远端 `/storage/huangr/nexus/simulation/wave4a-final/`，μB7 最终原始数据位于 `/storage/huangr/nexus/simulation/wave4a-shared-40ms/`。

## 实跑变更

- 初次试跑发现 `port_fc.csv` 的固定 PFC 名称为 `PFC`。随后采用 `UbQueueManager::AlphaShift=0` 和 256 KiB headroom，让固定暂停阈值落在可入队容量以内；丢包计数保留开启，重传关闭。
- 一般用例用 10 ms 截止上限，μB10 用 20 ms。μB7 的早期 10 ms 尝试里，打开联动侧有 12 个任务未完成；正式 A/B 统一延至 40 ms。最终报告仅使用完整复跑。
- 对照方案按本批指定机制设定。全部数据来自仿真，包括模拟探针 D2H 污染和 6 µs 提交开销。仪器与模型边界在各组说明。


## μB1 门控模式

持续 +4 µs 反向污染下，Dual-Gate 把两个健康负载点的告警时间都从 RTT-only 的 100% 降到 0%，VOQ-only 也达到 0%。四档健康 goodput 近似相同，5/8 GB/s 两档分别约 40.08/64.75 Gb/s，因而本场景支持抑制误告警，尚未复现吞吐坍塌或 Dual-Gate 相对 VOQ-only 的优势。

只变 TriggerMode。固定 RTT_floor 关闭、RO 探针和 +4 µs CONSTANT 污染，DRAM 瓶颈 64 Gb/s，另一发送端按约 131.1 Gb/s 提供 DRAM LP 任务。GPU 健康任务约 5/8 GB/s，表中 CNP 为发往健康域的直接 CNP，含短时真实排队触发。

| 工况 | 模式 | 健康告警(%) | 健康(Gb/s) | P99(µs) | 健康域CNP | PFC帧 | XOFF(%) |
| --- | --- | --- | --- | --- | --- | --- | --- |
| healthy-5GBps | DUAL_GATE | 0 | 40.0812 | 18.8884 | 1 | 5 | 16.9401 |
| healthy-5GBps | GLOBAL_CREDIT_OR | 34.9073 | 40.0812 | 18.8884 | 1 | 5 | 16.9401 |
| healthy-5GBps | RTT_ONLY | 100 | 40.0812 | 18.8884 | 1 | 5 | 16.9401 |
| healthy-5GBps | VOQ_ONLY | 0 | 40.0812 | 18.8884 | 1 | 5 | 16.9401 |
| healthy-8GBps | DUAL_GATE | 0 | 64.7466 | 26.1018 | 3 | 6 | 18.7713 |
| healthy-8GBps | GLOBAL_CREDIT_OR | 36.2878 | 64.7466 | 26.1018 | 3 | 6 | 18.7713 |
| healthy-8GBps | RTT_ONLY | 100 | 64.7466 | 26.2718 | 3 | 6 | 18.6805 |
| healthy-8GBps | VOQ_ONLY | 0 | 64.7466 | 26.1018 | 3 | 6 | 18.7713 |

[独立数据表](mb01_data.csv) · [400 DPI PNG](mb01_trigger_mode.png) · [矢量 PDF](mb01_trigger_mode.pdf)

## μB2 RTT_floor

周期污染下，RTT_floor 将正向脉冲前的告警时间从 85.14% 降至 37.50%，健康 goodput 保持 65.54 Gb/s。开启时，1120 µs 的正向脉冲在 10.43 µs 后出现告警，关闭时脉冲到达前就已处于告警状态。

每种污染波形内只变 EnableRttFloor。固定 RTT_ONLY 以直接观察 RTT 分类，模拟 +4 µs CONSTANT、200 µs 周期且 50% 占空比的 PERIODIC_BURST，以及按反向业务耦合的 D2H_LOAD_COUPLED。误判口径为 20–1100 µs 无正向脉冲窗口的告警占比，退出恢复只从未在告警中的脉冲计算检出时延。恒定模式继续注入反向偏差。

| 工况 | 模式 | 脉冲前告警(%) | 健康(Gb/s) | RTT P99(ns) | 底线峰值(ns) | 脉冲前仍报警 | 脉冲后首次见到告警(µs) |
| --- | --- | --- | --- | --- | --- | --- | --- |
| CONSTANT | false | 99.4959 | 65.536 | 4982 | 200 | 1 | 0.468 |
| CONSTANT | true | 0 | 65.536 | 5095 | 4593 | 0 | 7.553 |
| D2H_LOAD_COUPLED | false | 99.3669 | 65.536 | 9201 | 200 | 1 | 0.468 |
| D2H_LOAD_COUPLED | true | 49.8864 | 65.536 | 9246 | 8389 | 1 | 0.468 |
| PERIODIC_BURST | false | 85.1358 | 65.536 | 4982 | 200 | 1 | 0.468 |
| PERIODIC_BURST | true | 37.5017 | 65.536 | 5094 | 4571 | 0 | 10.431 |

[独立数据表](mb02_data.csv) · [400 DPI PNG](mb02_rtt_floor.png) · [矢量 PDF](mb02_rtt_floor.pdf)

## μB3 Probe-Epoch 锁

开启锁后，550 µs 内 gate 翻转由 1877 次降至 1777 次，HP 10 µs 接收吞吐变异系数由 14.49% 降到 13.44%。拥塞告警翻转由 37 次升至 41 次，HP goodput 保持 32.41 Gb/s，因而平滑幅度有限。

只变 EnableProbeEpochLock。每域 4 个在途标签、8 KiB 发包触发间隔、20 µs 锁超时，64 Gb/s 目标域先接收 HP，再在 100 µs 加入 LP；固定关闭 Direct-CNP，避免流量同时受另一反馈环干预。

| 工况 | 模式 | 门控翻转 | 报警翻转 | HP接收CV(%) | HP(Gb/s) | HP P99(µs) |
| --- | --- | --- | --- | --- | --- | --- |
| main | false | 1877 | 37 | 14.4852 | 32.4105 | 8.49635 |
| main | true | 1777 | 41 | 13.4396 | 32.4105 | 8.46735 |

[独立数据表](mb03_data.csv) · [400 DPI PNG](mb03_probe_epoch.png) · [矢量 PDF](mb03_probe_epoch.pdf)

## μB4 信用反弹归因

同步突发把最小 VC0 可用信用推到 3.47%，开启反弹试探触发了 4 次，首轮距突发开始 396.18 µs。GPU 被门控时间由 1.47% 增至 2.61%，健康流 goodput 仍为 16.44 Gb/s，这组数据未验证微秒级定责或释放健康域。

只变 EnableCreditRebound。DRAM 64 Gb/s、GPU 126 Gb/s，两个远端 LP 向 DRAM 突发，另一个远端 LP 向 GPU 同步突发，GPU 持续接收探测 HP。双告警条件由真实排队触发。原生 trace 提供试探触发计数、门控位和信用比例，未暴露试探完成的归因结果，因此首次试探时间仅代表尝试开始。图以该时刻为零点。

| 工况 | 模式 | 最小VC0比例 | 试探次数 | 首次试探距阶跃(µs) | GPU门控(%) | GPU HP(Gb/s) | GPU HP P99(µs) |
| --- | --- | --- | --- | --- | --- | --- | --- |
| main | false | 0.034722 | 0 | — | 1.46855 | 16.4436 | 3.68999 |
| main | true | 0.034722 | 4 | 396.181 | 2.60909 | 16.4436 | 4.14313 |

[独立数据表](mb04_data.csv) · [400 DPI PNG](mb04_credit_rebound.png) · [矢量 PDF](mb04_credit_rebound.pdf)

## μB5 Direct-CNP

开启 Direct-CNP 将 LP 首次降速从阶跃后 29.30 µs 提前到 3.53 µs，约加快 8.3 倍。RNIC PFC 从 15 帧减至 9 帧，HP 速率切减仍发生 6 次，尚未达到零 PFC 或 HP 零切减。

只变 EnableDirectCnp。两档均保留 ToR ECN、端口 PFC 和 Loop-1，关闭 Loop-3；100 µs 由两个 LP 源阶跃冲击 DRAM。降速取 UbHostDcqcn 的 CNP_RATE_CUT；时间从首个 LP 任务释放算起。

| 工况 | 模式 | 首次LP切减(µs) | RNIC PFC帧 | XOFF(%) | ToR峰值(KiB) | HP切减次数 | HP直接CNP | HP P99(µs) |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| main | false | 29.2957 | 15 | 51.5799 | 550.525 | 7 | 0 | 2.39924 |
| main | true | 3.52984 | 9 | 30.969 | 534.221 | 6 | 1 | 2.38242 |

[独立数据表](mb05_data.csv) · [400 DPI PNG](mb05_direct_cnp.png) · [矢量 PDF](mb05_direct_cnp.pdf)

## μB6 动态共享缓存

DT 将 8:1 微突发的 CNP 从 8 次降到 0 次，16:1 仍为 16 次。两档突发的 P99 FCT 分别约 80.19 和 164.18 µs，静态与动态一致，四域并发时的队列占用 Jain 指数也相同。

每种突发规模只变 EnableDynamicThreshold。2 MiB 总池，256 KiB 保护空间，4 域，DT α=2。100 µs 启动同目的域突发，每个源释放 72 KiB；250 µs 起每隔 70 µs 加入一个后台目的域。CNP 在后台加入前按目的域累计，队列公平按最后 100 µs 有积压的全域快照求均值。

| 工况 | 模式 | 突发CNP | 突发 P99(µs) | 全域快照峰值(KiB) | 队列占用Jain |
| --- | --- | --- | --- | --- | --- |
| burst-16 | false | 16 | 164.18 | 1023.54 | 0.27982 |
| burst-16 | true | 16 | 164.18 | 1023.54 | 0.27982 |
| burst-8 | false | 8 | 80.1873 | 999.146 | 0.284435 |
| burst-8 | true | 0 | 80.1873 | 999.146 | 0.284435 |

[独立数据表](mb06_data.csv) · [400 DPI PNG](mb06_dynamic_threshold.png) · [矢量 PDF](mb06_dynamic_threshold.pdf)

## μB7 共享跳联动

开启联动后，同跳 LP 首次降速由 8.86 µs 提前到 4.45 µs，独立 GPU goodput 均为 13.35 Gb/s。共享跳峰值队列仍为 24.71 KiB，DRAM HP P99 仍为 9.71 µs，本场景只验证了 LP 的早期响应。

只变 EnableSharedHopLinkage。两个 192 Gb/s DRAM 域共用 126 Gb/s Switch→IIO，GPU 使用独立下行。图表性能窗口保持相同，两档排空上限均为 40 ms 以纳入全部任务完成时间。

| 工况 | 模式 | 同跳LP首次降速(µs) | 同跳LP直接CNP | 同跳LP(Gb/s) | 共享跳峰值(KiB) | DRAM HP P99(µs) | 独立GPU(Gb/s) |
| --- | --- | --- | --- | --- | --- | --- | --- |
| main | false | 8.85724 | 5 | 14.2988 | 24.7051 | 9.70528 | 13.3455 |
| main | true | 4.44688 | 6 | 14.2988 | 24.7051 | 9.70528 | 13.3455 |

[独立数据表](mb07_data.csv) · [400 DPI PNG](mb07_shared_hop.png) · [矢量 PDF](mb07_shared_hop.pdf)

## μB8 全 HP 应急保护

150% 和 200% 过载下，开启 Kcrit 将 PFC 从 17/14 帧降至 13/11 帧，八档用例全部完成，模拟器未报告死锁。对应接收吞吐从 52.94/46.11 Gb/s 降至 41.88/35.03 Gb/s，零 PFC 和满瓶颈吞吐均未复现。

每个负载点只变 EnableHpCritGuard。两路 HP 同时每 16 µs 释放任务，触发 64 Gb/s DRAM 瓶颈；KiB 取整后实际提供约 63.49、79.87、96.26、128.00 Gb/s。无 LP 或本地任务。

| 工况 | 模式 | HP直接CNP | RNIC PFC帧 | XOFF(%) | HP接收(Gb/s) | 末100µs VOQ均值(KiB) | 完成任务数 |
| --- | --- | --- | --- | --- | --- | --- | --- |
| load-100 | false | 0 | 0 | 0 | 61.723 | 142.246 | 70 |
| load-100 | true | 16 | 0 | 0 | 61.723 | 141.888 | 70 |
| load-125 | false | 0 | 24 | 74.4502 | 61.723 | 204.208 | 70 |
| load-125 | true | 16 | 19 | 65.4545 | 58.5654 | 154.585 | 70 |
| load-150 | false | 0 | 17 | 59.7493 | 52.9352 | 25.4619 | 70 |
| load-150 | true | 12 | 13 | 45.744 | 41.8835 | 0 | 70 |
| load-200 | false | 0 | 14 | 49.9321 | 46.1135 | 0 | 70 |
| load-200 | true | 10 | 11 | 39.2034 | 35.032 | 0 | 70 |

[独立数据表](mb08_data.csv) · [400 DPI PNG](mb08_hp_guard.png) · [矢量 PDF](mb08_hp_guard.pdf)

## μB9 Loop-3 因果归因

因果策略在 0% 本地负载下没有降低跳级限速上限，但在 20% 提供负载下出现 13 个低于线速的采样点，本地 goodput 从 Never-Yield 的 19.24 降到 15.28 Gb/s。40% 和 60% 时 HP goodput 分别由 21.69/26.81 提升到 43.37/37.98 Gb/s，80% 无可见变化，触发时的最低跳级上限为 12.8 Gb/s。

每档本地提供份额中，Causal 与 Never-Yield 只差 EnableHostYield，与 Always-Yield 只差 EnableCausalAttribution。提供负载约 96 Gb/s，GPU→DRAM MEM_STORE 与 HP URMA 同抢 64 Gb/s 目标跳。控制器按 50 µs 窗口测量提交量与网络排空量，提供 20% 的算术份额可能在内部被采成更高占比。跳级上限采样是限速代理，无法直接计数 SetRateCap 调用；Never-Yield 不安装 pacer，内部本地份额记为 0。

| 工况 | 模式 | 低于线速样本 | 最低上限(Gb/s) | 本地(Gb/s) | HP(Gb/s) | HP P99(µs) |
| --- | --- | --- | --- | --- | --- | --- |
| local-0 | always-yield | 13 | 12.8 | 0 | 33.6021 | 1325.78 |
| local-0 | causal | 0 | — | 0 | 33.6021 | 1325.78 |
| local-0 | never-yield | 0 | — | 0 | 33.6021 | 1325.78 |
| local-20 | always-yield | 15 | 12.8 | 14.1498 | 31.2785 | 1980.91 |
| local-20 | causal | 13 | 12.8 | 15.2818 | 29.0444 | 2038.04 |
| local-20 | never-yield | 0 | — | 19.2438 | 24.576 | 2109.57 |
| local-40 | always-yield | 18 | 12.8 | 14.5222 | 43.3729 | 514.05 |
| local-40 | causal | 18 | 12.8 | 14.5222 | 43.3729 | 514.05 |
| local-40 | never-yield | 0 | — | 31.2785 | 21.6865 | 3979.45 |
| local-60 | always-yield | 17 | 12.8 | 16.6819 | 37.9811 | 44.6209 |
| local-60 | causal | 18 | 12.8 | 18.3501 | 37.9811 | 48.7441 |
| local-60 | never-yield | 0 | — | 31.6956 | 26.8102 | 990.996 |
| local-80 | always-yield | 0 | — | 37.9811 | 18.7373 | 11.3214 |
| local-80 | causal | 0 | — | 37.9811 | 18.7373 | 11.3214 |
| local-80 | never-yield | 0 | — | 37.9811 | 18.7373 | 11.3214 |

[独立数据表](mb09_data.csv) · [400 DPI PNG](mb09_causal_attribution.png) · [矢量 PDF](mb09_causal_attribution.pdf)

## μB10 自适应切分

高缺口的 16 MiB 用例中，自适应方案累计 108 µs 提交开销，占 4.90%，固定 256 KiB 切分为 378 µs、15.27%。低缺口的所有块大小下，三种策略的额外提交开销均为 0，且自适应没有改善本场景的 HP P99。

每个块大小和 HP 缺口只变 SplitMode。固定模拟提交开销 6 µs，适配预算 5%，短拷贝先预热控制器，350 µs 后发送测试拷贝；开销分母为测试拷贝按 64 Gb/s 的理想传输时间加累计额外提交时间。高缺口 HP 以 81.92 Gb/s 提供负载，受网络排队主导；开销仅为 ns-3 模型结果。

| 工况 | 模式 | 最大可见状态 | 最大HP缺口(Gb/s) | 提交开销(µs) | 提交占比(%) | HP P99(µs) |
| --- | --- | --- | --- | --- | --- | --- |
| 1024KiB-high | ADAPTIVE | 1 | 78.825 | 0 | 0 | 6755.83 |
| 1024KiB-high | FIXED_CHUNK | 2 | 78.825 | 54 | 4.89762 | 6755.83 |
| 1024KiB-high | NO_SPLIT | 1 | 78.825 | 0 | 0 | 6755.83 |
| 1024KiB-low | ADAPTIVE | 0 | 0 | 0 | 0 | 5.90904 |
| 1024KiB-low | FIXED_CHUNK | 0 | 0 | 0 | 0 | 5.90904 |
| 1024KiB-low | NO_SPLIT | 0 | 0 | 0 | 0 | 5.90904 |
| 16384KiB-high | ADAPTIVE | 2 | 78.825 | 108 | 4.89762 | 6755.83 |
| 16384KiB-high | FIXED_CHUNK | 2 | 78.825 | 378 | 15.2718 | 6755.83 |
| 16384KiB-high | NO_SPLIT | 1 | 78.825 | 0 | 0 | 6755.83 |
| 16384KiB-low | ADAPTIVE | 0 | 0 | 0 | 0 | 5.90904 |
| 16384KiB-low | FIXED_CHUNK | 0 | 0 | 0 | 0 | 5.90904 |
| 16384KiB-low | NO_SPLIT | 0 | 0 | 0 | 0 | 5.90904 |
| 256KiB-high | ADAPTIVE | 1 | 78.825 | 0 | 0 | 6755.83 |
| 256KiB-high | FIXED_CHUNK | 1 | 78.825 | 0 | 0 | 6755.83 |
| 256KiB-high | NO_SPLIT | 1 | 78.825 | 0 | 0 | 6755.83 |
| 256KiB-low | ADAPTIVE | 0 | 0 | 0 | 0 | 5.91843 |
| 256KiB-low | FIXED_CHUNK | 0 | 0 | 0 | 0 | 5.91843 |
| 256KiB-low | NO_SPLIT | 0 | 0 | 0 | 0 | 5.91843 |
| 4096KiB-high | ADAPTIVE | 1 | 78.825 | 0 | 0 | 6755.83 |
| 4096KiB-high | FIXED_CHUNK | 2 | 78.825 | 90 | 7.90461 | 6755.83 |
| 4096KiB-high | NO_SPLIT | 1 | 78.825 | 0 | 0 | 6755.83 |
| 4096KiB-low | ADAPTIVE | 0 | 0 | 0 | 0 | 5.90904 |
| 4096KiB-low | FIXED_CHUNK | 0 | 0 | 0 | 0 | 5.90904 |
| 4096KiB-low | NO_SPLIT | 0 | 0 | 0 | 0 | 5.90904 |

[独立数据表](mb10_data.csv) · [400 DPI PNG](mb10_split_mode.png) · [矢量 PDF](mb10_split_mode.pdf)
