# Nexus Wave-2 S3 Baseline 实验

在 `186-tcloud` 的 `feat/nexus-baselines-eval` 上完成 68 组正式运行和
4 组 HP-only 验证。全部运行均加载逐端口流控配置，各任务完成，模拟器
报告零丢包，TP 接收轨迹中没有重复的发送方 PSN。合并提交为
`249526cd7c98c36148ba4cdbc5b65f60be27f30a`，实现提交为
`b1630968205a50592666999eb068b10ad76db026`。

## 场景与信用校准

`port_fc.csv` 的 `param` 使用 160 B 的 credit cell。B1/B2/B3
在每条机内链路的每个发送方向配置一个共享池。以下为实际输入与
RNIC→PCIe 首次信用变动轨迹核对出的初始预算。

| 档位 | Single-VC0 cells | 共享池字节数 | B4 每 VL 字节数 |
| --- | ---: | ---: | ---: |
| u250_gen3 | 50 | 8,000 | 8,000 |
| gen4_200g | 200 | 32,000 | 32,000 |
| gen5_400g | 400 | 64,000 | 64,000 |

U250 使用任务提供的 PEX 8747 参考量级 8,064 B，向下取整到可表示的
50 cells。B4 在每条机内链路使用 16 个独立池，`param` 为每池
cells 的 16 倍。B4 表示同时具备信用隔离和更大总预算的理想硬件上界。

- **W1** 的 LP 是远端 KV 池写入。CPU 和 GPU₁ 的本地写入与它在同一
  MC/DRAM 路径相争。400G 档位 MC 链路为 192 Gb/s，HP 目的地为 GPU₀。
- **W2** 的远端 checkpoint 流与 GPU₀ 的本地 offload 共用 PCIe→IIO，
  400G 档位该段为 126 Gb/s。CPU 流从 IIO 直接进入内存路径，HP
  发往 GPU₀。集群和 W1 维持 504 Gb/s 的 PCIe→IIO。
- **W3** 的 LP 与 CPU 的 H2D 流共用通往 GPU₀ 的 126 Gb/s 窄链路，
  HP 发往 GPU₁。拓扑和工作负载均无 DRAM RDMA。
- **Cluster** 含四个 leaf、两个 spine、四个带细化主机拓扑的接收端、
  十二个通用端点，共 16 台主机。集群 HP 统计只含发往四个接收端
  GPU₀ 的受害流，独立跨 leaf 流在 CSV 中单列。

四个策略共享网络口 PFC_DYNAMIC、ToR/leaf/spine 的普通 ECN 和同一个
DCQCN 发送端。B1 通过严格 FIFO 服务取消目的域旁路，保留 VL 记账以
发送正确的 PFC。B2 在 B1 上增加 RNIC 主机拥塞 ECN，当 PCIe 方向
积压达 16 KiB 或信用剩余至多 10% 时，以概率 1 对所有可标记的入向流
执行同一规则。B3 用一一映射到目的域的 VL 队列轮询，继续使用共享 VC0
的原生逐包准入。B4 保留相同队列调度，并使用多 VL 硬件信用。
场景生成器检查入向目的域与 VL 的一一映射。RNIC 策略、HostCC 标记
和网络侧 ECN 限定默认关闭。

重负载探针的 B1 和 B3 在活跃窗口 HP goodput 都为零，无法分辨额外的
HostCC 副作用。正式矩阵使用带间隔的突发，同一场景各策略的任务、到达
时间和路由一致。HP WQE 为 96 KiB，LP 以 24 µs 间隔释放，
其 96 KiB（集群 128 KiB）块加入 256/640/1,280 B 尾段。机内和网络
共用 8 KiB 的模拟 egress FIFO，PFC 动态阈值的 AlphaShift 为 9，
CBFC 控制帧 return grain 为 1 cell、阈值为 8 cells。这些固定配置
定义本次仿真的压力和回压条件。

## Gen5 400G 定量结果

每行是三个 RNG run 的算术平均。P99 为每次运行先算任务级 P99，
再对三个 run 的 P99 取平均。goodput 统计 0–120 µs 内到达接收端的
唯一 TP payload。FCT 从任务启动到完成，允许测量窗口后排空。
帧计数使用实际送上链路的暂停帧。百分比的分母均为 120 µs。
集群 goodput 和帧数跨四个 RNIC 求和，百分比取每次运行最严重的 RNIC。

| 场景 | Baseline | HP Gb/s | HP P99 µs | RNIC TX PFC 帧 | VC0 最低 % | VC0 归零 % | VC0 低于满包 % |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| W1 | B1 | 89.84 | 62.51 | 71.0 | 1.75 | 0.00 | 79.12 |
| W1 | B2 | 90.11 | 62.63 | 71.0 | 1.75 | 0.00 | 78.83 |
| W1 | B3 | 145.00 | 18.78 | 29.0 | 2.25 | 0.00 | 65.26 |
| W1 | B4 | 145.00 | 4.00 | 14.0 | — | — | — |
| W2 | B1 | 74.82 | 82.20 | 99.7 | 1.00 | 0.00 | 89.57 |
| W2 | B2 | 74.27 | 99.50 | 98.0 | 1.00 | 0.00 | 89.61 |
| W2 | B3 | 71.45 | 85.18 | 97.7 | 1.58 | 0.00 | 97.78 |
| W2 | B4 | 145.00 | 3.51 | 21.0 | — | — | — |
| W3 | B1 | 78.37 | 78.42 | 102.3 | 1.00 | 0.00 | 88.51 |
| W3 | B2 | 78.37 | 89.35 | 101.0 | 1.00 | 0.00 | 88.72 |
| W3 | B3 | 73.73 | 83.80 | 104.7 | 1.25 | 0.00 | 97.73 |
| W3 | B4 | 145.00 | 3.44 | 21.0 | — | — | — |
| Cluster | B1 | 354.17 | 41.58 | 219.7 | 1.17 | 0.00 | 79.28 |
| Cluster | B2 | 352.71 | 43.28 | 207.3 | 1.00 | 0.00 | 80.12 |
| Cluster | B3 | 367.00 | 29.50 | 106.3 | 1.00 | 0.00 | 78.66 |
| Cluster | B4 | 367.00 | 8.02 | 78.0 | — | — | — |

| 场景 | Baseline | HP Mean µs | LP Gb/s | LP Mean µs | LP P99 µs | RNIC Pause 占比 % | TX Pause Kpps |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| W1 | B1 | 38.70 | 70.34 | 54.24 | 65.42 | 89.67 | 591.67 |
| W1 | B2 | 38.33 | 70.34 | 54.24 | 65.42 | 89.54 | 591.67 |
| W1 | B3 | 10.34 | 60.05 | 59.95 | 72.01 | 58.69 | 241.67 |
| W1 | B4 | 3.17 | 77.44 | 50.49 | 61.02 | 63.25 | 116.67 |
| W2 | B1 | 58.50 | 71.16 | 51.71 | 63.56 | 97.91 | 830.56 |
| W2 | B2 | 67.00 | 71.16 | 51.72 | 63.57 | 97.80 | 816.67 |
| W2 | B3 | 60.53 | 71.16 | 51.72 | 63.42 | 97.08 | 813.89 |
| W2 | B4 | 3.18 | 74.71 | 46.45 | 52.82 | 62.19 | 175.00 |
| W3 | B1 | 52.87 | 73.89 | 47.35 | 57.42 | 97.24 | 852.78 |
| W3 | B2 | 59.24 | 73.89 | 47.35 | 57.42 | 97.34 | 841.67 |
| W3 | B3 | 57.44 | 73.89 | 47.34 | 57.42 | 97.64 | 872.22 |
| W3 | B4 | 3.15 | 76.07 | 45.10 | 51.54 | 60.65 | 175.00 |
| Cluster | B1 | 19.74 | 279.70 | 47.11 | 67.54 | 84.38 | 1830.56 |
| Cluster | B2 | 19.88 | 278.45 | 47.34 | 66.55 | 89.29 | 1727.78 |
| Cluster | B3 | 15.76 | 279.16 | 48.39 | 91.82 | 67.69 | 886.11 |
| Cluster | B4 | 6.83 | 312.30 | 39.25 | 57.08 | 68.83 | 650.00 |

## 对照结论

- **共享信用耦合**。B3 在四个场景均出现 HP 信用阻塞和 RNIC TX PFC
  暂停。与 B4 相比，B3 在 W2/W3 的 HP goodput 约减半，在 W1/Cluster
  仍能接近 offered goodput，但 HP P99 分别约高 4.7 倍和 3.7 倍。
  B3 的排队隔离在 W1 和 Cluster 有效，需用尾延迟和信用阻塞判断
  剩余的跨域影响。
- **信用不足与字面归零**。Gen5 的满尺寸 TP 报文扣 27 cells（4,320 B）。
  B1–B3 持续跌到该预算以下，但剩余的碎片信用没有恰好归零。原生
  CREDIT_LEVEL 事件与按 VL 的 BLOCK 事件共同量化这一现象。B4 的
  HP VL 最低仍有约 73% 信用，HP 信用阻塞事件为零。
- **HostCC 误伤**。W2 的 B2 相比 B1 将 HP P99 从 82.20 提高到
  99.50 µs（+21%），W3 从 78.42 提高到 89.34 µs（+14%）。
  两个场景中，HP 在减速事件中的最低发送速率由 200 降到 50 Gb/s。
  W1 的最低速率由 200 降到 100 Gb/s，但 P99 基本持平。
  Cluster 的 HP sender rate-cut 次数由每次运行平均 7.0 增至 20.7，
  P99 由 41.58 增至 43.28 µs。B2 对 HP goodput 的额外影响较小。
- **集群回压**。Leaf 朝 spine 的 TX PFC 暂停帧在 B1/B2/B3/B4
  分别平均为 183.3/178.3/144.0/109.3。Leaf 全部端口分别发送
  449.7/436.3/393.3/333.0 帧。HP-only 仍有 42 个 leaf 上联暂停帧，
  说明 fabric 内源竞争也会产生暂停。B4 的全部 RNIC 暂停触发均落在
  LP VL7，说明隔离后拥塞仍可在肇事等级内回压。
- **HP-only 控制**。从相同 B3 的工作负载中移除 LP 和本地流，集群也
  移除独立跨 leaf 流。同一 400-cell 共享池下四组 HP 信用阻塞和 RNIC
  TX PFC 都为零。生成输入保存在 `cases/hp-only`，重跑方式与
  正式矩阵一致，取 B3 / gen5_400g / RNG run 1。

| 场景 | B3 HP-only Gb/s | B3 HP-only P99 µs | VC0 最低 % |
| --- | ---: | ---: | ---: |
| W1 | 145.27 | 3.05 | 79.50 |
| W2 | 145.27 | 3.05 | 79.50 |
| W3 | 145.27 | 3.05 | 79.50 |
| Cluster | 367.00 | 6.43 | 79.75 |

## 复现与产物

- [实验定义及命令](BASELINE_EXPERIMENT.md)
- [正式汇总 CSV](runs/baselines/baseline_summary.csv) 和
  [逐端口 CSV](runs/baselines/baseline_ports.csv)
- [Gen5 论文图 PNG](runs/baselines/figures/baseline_comparison_gen5_400g.png) /
  [PDF](runs/baselines/figures/baseline_comparison_gen5_400g.pdf)
- [Gen4 论文图 PNG](runs/baselines/figures/baseline_comparison_gen4_200g.png) /
  [PDF](runs/baselines/figures/baseline_comparison_gen4_200g.pdf)
- 批次账本、真实模拟日志和原始轨迹见 `runs/baselines/{gen5,gen4,u250}`。
  [HP-only CSV](runs/baselines/hp-only/metrics/baseline_summary.csv)。
- 可执行文件 SHA-256
  `61a21e880955ac99802c5b26f48aa3503dfa58114ea9a9cc3af54113f7c409d4`。
  UnifiedBus 动态库 SHA-256
  `ec04c6709e85ea33fcb3a5107ed9124a97df183e77389af45a0a9ff83141f333`。

## 回归

- `ub-quick-example` 与 `test-runner` 编译成功。
- `test-runner --fullness=EXTENSIVE` 通过全部 49 个 `unified-bus*`
  套件，以及 `ub-nexus-infra-test` 和 `ub-nexus-baseline-test`。
  主 `unified-bus` 套件自身报告 290 个子用例通过，Nexus 两套分别
  报告 3 个和 4 个子用例通过。[回归账本](runs/baselines/regression/status.txt)。
- Python 自检通过 60 组兼容性生成用例、36 组正式配置及 trace/绘图夹具。
