# Nexus Wave-1 场景与指标

在 `186-tcloud` 的仿真仓库根目录运行下列命令。生成器直接查询指定
`ub-quick-example` 二进制的 UB 属性和全局参数，写出完整
`network_attribute.txt`。用同一构建生成和运行一组场景。

```bash
PY=/home/huangr/miniconda3/envs/nexus/bin/python
S=scratch/nexus_scenarios
SIM=/storage/huangr/nexus/simulation/wt-infra/build/scratch/ns3.44-ub-quick-example
TRACE=/storage/huangr/nexus/simulation/nexus-simulation/scratch/ns-3-ub-tools/trace_analysis/parse_trace.py

"$PY" "$S/generate_scenarios.py" --simulator "$SIM" --output "$S/cases/wave1" \
  --profile gen4_200g gen5_400g u250_gen3 --vc-mode single_vc0 multi_vc
"$PY" "$S/selftest.py" --simulator "$SIM" --cases "$S/cases/wave1"
"$PY" "$S/run_experiments.py" --simulator "$SIM" --cases "$S/cases/wave1" \
  --profile gen4_200g gen5_400g u250_gen3 --vc-mode single_vc0 multi_vc \
  --seed 1 --jobs 4 --stop-ms 5 --fc-model s1-port-fc --output "$S/runs/wave1"
"$PY" "$S/parse_metrics.py" "$S/runs/wave1" --output "$S/runs/wave1/metrics" \
  --upstream-parser "$TRACE"
"$PY" "$S/plot_figures.py" "$S/runs/wave1/metrics" --output "$S/runs/wave1/figures"
```

`--scenario` 可选择任意场景子集。W1/W2/W3 可用 `--senders 2|3|4`
调整远端发送端数量，默认 3。选择新目录来保留往次输入和运行记录。
`--fc-model stock-uniform` 可用基础版二进制做输入与 trace 冒烟测试，
此时所有端口走 `network_attribute.txt` 的全局 CBFC。批运行脚本根据模拟器日志核对
`port_fc.csv` 是否被加载，同时记录退出码、运行耗时、命令、日志和二进制摘要。
`--stop-ms` 定义模拟观测窗口，`--timeout` 定义每个子进程的实际等待上限。

```text
cases/<scenario>/<profile>/<vc-mode>/
  node.csv                    nodeId、节点类型、端口数和处理时延
  topology.csv                两端端口、链路容量和时延
  routing_table.csv           到所有 DEVICE 的最短跳数路由，含等价下一跳
  traffic.csv                 ns-3-ub 原生 URMA_WRITE / MEM_STORE 任务
  network_attribute.txt       模拟器参数快照
  port_fc.csv                 S1 逐端口流控覆盖
  node_labels.csv             节点 ID 到硬件角色
  flow_labels.csv             任务到端点流、业务、优先级组和受害者标签
  case.json                   场景、链路档位和 VC 模式
runs/<batch>/<scenario>/<profile>/<vc-mode>/seed-<seed>/
  <input files>               每次运行独立输入
  runlog/                     原生 trace
  simulator.log               标准输出和错误
  run.json                    运行记录
```

TP 由模拟器按需建立。每条链路的两个端口都写入
`nodeId,portId,fcType,param`。ToR、Leaf 和 Spine 上的每条网络链路两端
均是 `PFC_DYNAMIC`，包括 RNIC 外口。机内链路两个方向由
`single_vc0` 设为 `CBFC_SINGLE_VC0`，由 `multi_vc` 设为 `CBFC`。
`param` 留空以继承仿真器信用预算，显式设置时由 S1 按 cell 数解释。
PFC buffer 参数以仓库 DCQCN Figure 10 案例为起点。400 Gbps 档位的每端口
headroom 设为 128 KiB，其余为 64 KiB。S1 支持采样时，以 1 µs 间隔记录活跃
端口的流控状态。S1 的每端口流控与
模拟器全局 DCQCN 开关配合，URMA 路径上的交换节点可执行模型的 ECN 标记。

| 链路模型 | RoCE | PCIe / IIO | W3 GPU 0 窄口 | UPI | MC / DRAM |
| --- | ---: | ---: | ---: | ---: | ---: |
| gen4_200g | 200 | 252 | 63 | 128 | 96 |
| gen5_400g | 400 | 504 | 126 | 192 | 192 |
| u250_gen3 | 100 | 126 | 32 | 96 | 48 |

容量单位为 Gbps。W3 以约四分之一 PCIe 带宽建模 GPU 0 窄口。
容量、时延和任务释放节奏是实验起点，实际 U250/A800 标定留给后续实测。

- W1 用远端 HP 短消息建模 MoE EP / PD KV 突发，LP 任务持续向 DRAM 0 写入。GPU 1 的 D2H 经过 PCIe 交换机和 IIO，CPU 0 的 C2M 在 IIO 汇入。两条本地流与远端 LP 争用 MC 0。
- W2 的 HP 计算流到 GPU 0，异步 Checkpoint/预取用 LP 写流近似。GPU 0 发出优化器卸载写入，CPU 0 每隔 20 µs 释放一批 C2M 任务，首批较 GPU 写流晚 12 µs。
- W3 无 DRAM。HP 使用 GPU 1 独立下行，LP 和 CPU 0 的模型加载争用 GPU 0 下行。HP 和 LP 共享 RNIC 与 PCIe 上行。HP 标记为待观测受害者。
- 集群含两台 Spine、四台 Leaf 和 16 台主机。每个 Leaf 有一台展开的接收机，两台基本主机给其他 Leaf 的展开主机发送 HP/LP，另有一台基本主机发送独立跨 Leaf 受害者探针。路由表保留两条等价 Spine 路由，传输层按流选路。

## 指标口径

- `tasks.csv` 的 FCT 使用任务开始到源端完成 trace，包括 WQE 或本地内存任务。任务 goodput 用该任务的负载字节除以 FCT。
- `flows.csv` 按源、目的、业务流汇总。观测窗口 goodput 使用已完成任务的负载字节除以整个模拟窗口，保留下发、启动和完成计数。FCT Mean/P95/P99 基于已完成任务，P95/P99 使用线性分位数。已启动未完成任务保留在 `tasks.csv`，FCT 留空。
- `pfc.csv` 的 PAUSE 次数来自原生发送端 PFC 状态切换。端口帧数按端口与时间戳合并同一帧中的优先级变化，属于估算。暂停占比为每优先级或端口任意优先级的 PAUSE→RESUME 时间并集除以整个窗口，开放区间截断到窗口终点。Kpps 为估算帧数除以窗口毫秒数。此占比描述发送端请求的暂停状态，和对端实际停发时间可能有传播时延差。
  S1 的 `FlowControlSample` 可提供另两列 `sampled_tx_pause_frames` 和
  `sampled_pause_kpps`，来自窗口内最后可见的发送计数。该计数包括仍携带
  任意暂停位的控制帧，与新 PAUSE 状态切换的估算口径有差别。
- `vc0_credit.csv` 对接 S1 的 `FlowControlSample_node_*_port_*.csv[.gz]`，
  由 `vc0_free_cells` 和参数快照中的 credit cell 大小换算字节。
  也接受原生 `CbfcTrace_node_*_port_*.csv[.gz]` 的 `vl=0` 和 `available_credit_bytes`。同端口若有 `Vc0CreditTrace_node_*_port_*.csv[.gz]`，优先使用该文件。支持 `available_credit_bytes`、`remaining_credit_bytes` 或 `remaining_credit_cells` 加 `credit_cell_bytes`，时间单位为 `time_ps`。
- 指定 `--upstream-parser` 后，原生解析器另在各次运行的 `output/` 生成任务统计和逐端口 wire throughput。Nexus 的 flow goodput 来自应用任务负载。VC0 无样本时，CSV 保留表头，绘图跳过信用曲线。可用 `--credit-port 1:1` 只绘制指定端口。
- 绘图输出 300 DPI PNG 和 PDF。吞吐图汇总每类流的 goodput，FCT 图保留每任务分布，PFC 图显示每组运行最严重端口的暂停占比和估算帧数。多种链路档位分别出图。
