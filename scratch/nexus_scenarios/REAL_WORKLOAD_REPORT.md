# Nexus 生产 Trace 重放与集合通信实验

Gen5 400 Gb/s，750 µs 负载窗，5 ms 停止，工作负载和仿真种子均为 1。四个场景各运行 B1 至 B4，并为每组运行 HP-only 对照与独立复跑。本轮一共验收 48 次运行。

## 核心结果

| 场景 | 基线 | 平均 CCT (µs) | Request KV P99 (µs) | HP Goodput (Gb/s) | RNIC TX PFC | VC0 低于包预算 |
|---|---|---:|---:|---:|---:|---:|
| W1 | B1 | 292.24 | 788.16 | 68.56 | 79 | 78.55% |
| W1 | B2 | 851.44 | 1145.34 | 30.60 | 41 | 69.40% |
| W1 | B3 | 363.22 | 728.85 | 65.80 | 233 | 84.90% |
| W1 | B4 | 36.02 | 678.18 | 69.96 | 106 | — |
| W2 | B1 | 23.22 | — | 139.98 | 70 | 19.83% |
| W2 | B2 | 19.65 | — | 147.41 | 49 | 13.68% |
| W2 | B3 | 21.77 | — | 140.33 | 73 | 20.16% |
| W2 | B4 | 12.83 | — | 150.99 | 43 | — |
| W3 | B1 | — | 1153.29 | 58.26 | 524 | 93.13% |
| W3 | B2 | — | 2045.14 | 35.73 | 161 | 63.64% |
| W3 | B3 | — | 1215.33 | 62.02 | 434 | 97.90% |
| W3 | B4 | — | 747.22 | 129.47 | 135 | — |
| Cluster | B1 | 84.80 | 356.97 | 207.69 | 427 | 48.32% |
| Cluster | B2 | 75.03 | 666.54 | 207.69 | 120 | 8.18% |
| Cluster | B3 | 74.44 | 375.66 | 207.69 | 379 | 41.10% |
| Cluster | B4 | 72.93 | 485.12 | 207.69 | 400 | — |

- W1 的 B4 将 MoE 平均 CCT 从 B1 的 292.24 µs 降至 36.02 µs。B2 在 W1 和 W3 的 HP goodput 均低于 B1。
- W2 的 B4 将 Ring 平均 CCT 从 23.22 µs 降至 12.83 µs。W3 的 B4 同时将 HP goodput 提至 129.47 Gb/s，并将 Request KV P99 降至 747.22 µs。
- Cluster 四档 HP goodput 均为 207.69 Gb/s。B4 的合并平均 CCT 最短，但其 Request KV P99 为 485.12 µs，高于 B1 的 356.97 µs，RNIC 也仍发出 400 帧 PFC。

## Trace 与审计

| 公开文件 | 字节数 | 用途 |
|---|---:|---|
| [toolagent_trace.jsonl](https://raw.githubusercontent.com/kvcache-ai/Mooncake/main/FAST25-release/traces/toolagent_trace.jsonl) | 4,415,857 | W1 的 PD KV、池写与本地驱逐 |
| [conversation_trace.jsonl](https://raw.githubusercontent.com/kvcache-ai/Mooncake/main/FAST25-release/traces/conversation_trace.jsonl) | 3,029,533 | Cluster 的跨 Leaf 池写 |
| [qwen_traceA_blksz_16.jsonl](https://media.githubusercontent.com/media/alibaba-edu/qwen-bailian-usagetraces-anon/main/qwen_traceA_blksz_16.jsonl) | 56,354,493 | W3 的 HP Chat |
| [qwen_coder_blksz_16.jsonl](https://media.githubusercontent.com/media/alibaba-edu/qwen-bailian-usagetraces-anon/main/qwen_coder_blksz_16.jsonl) | 132,054,902 | W3 的 LP Coder 与本地 H2D |
| [AliStorage2019.txt](https://raw.githubusercontent.com/alibaba-edu/High-Precision-Congestion-Control/master/traffic_gen/AliStorage2019.txt) | 100 | W2 的 checkpoint 大小分布 |
| [FbHdp_distribution.txt](https://raw.githubusercontent.com/alibaba-edu/High-Precision-Congestion-Control/master/traffic_gen/FbHdp_distribution.txt) | 165 | 通过校验并保留，当前矩阵未采样 |

两个 Qwen 文件均通过大于 20 MB 的 Git LFS 介质校验。W3 使用 Qwen 组合，Azure 未参与。`trace_audit.json` 保留了六份文件的完整 SHA-256、已选时间戳、分层命中率、字节量、各 RNIC 窗口内的输入需求占线速比，以及实测接收 goodput。

| 场景与 trace | 预热请求 | 回放请求 | 预热后 HBM / DRAM / 池命中 | RNIC 输入需求 / 窗口线速 |
|---|---:|---:|---:|---:|
| W1 toolagent_trace.jsonl | 5,902 | 1 | 28.45% / 6.10% / 1.37% | 28.94% |
| W2 AliStorage2019 | — | 50 个写入 | — | 17.14% |
| W3 qwen_traceA_blksz_16.jsonl | 10,764 | 1 | 14.11% / 1.19% / 2.82% | 47.96% |
| W3 qwen_coder_blksz_16.jsonl | 10,752 | 2 | 6.43% / 15.19% / 13.68% | 47.96% |
| Cluster conversation_trace.jsonl | 3,007 | 3 | 4.16% / 0.26% / 0.12% | 25.87–27.85% |

## 验收

| 项目 | 结果 |
|---|---|
| Schema 与 DAG | 16/16。原生任务起止符合 phase 依赖和 COMPUTE 时长 |
| 目的域与 lane | 16/16。每个 RNIC 的入站目的域与 lane 一一映射 |
| Trace SHA-256 与审计 | 16/16。按原始文档核对输入格式与字节量，所有文件通过 SHA-256 |
| HP-only | 16/16。运行全窗内全网 TX PFC 和 RNIC CBFC BLOCK 均为 0 |
| 零丢包、全部完成 | 16/16。15,732 个任务全部完成，模拟器丢包和重复 TP 接收均为 0 |
| 确定性 | 16/16。独立生成的输入、原生任务日志与 CBFC 日志逐文件 SHA-256 一致，指标完全一致 |

混合负载的最慢单机场景耗时 7.40 s，最慢 Cluster 耗时 6.29 s。Release 使用 `-j 16` 编译。`ub-quick-example` smoke run 零丢包，`ub-nexus-baseline-test` 与 `ub-nexus-infra-test` 均通过。60 组原有合成场景自测通过，16 组 400 Gb/s 合成基线输入与基线分支逐文件一致。

仿真器 SHA-256 为 `2795e87f3b2bb60cb91191ef72e24e0e9c235708549cf7f2f77918219dfdd357`。混合、对照和复跑的原生日志位于 worktree 的 `scratch/nexus_scenarios/runs/real-qualified-{main,hp,repeat}`。汇总 CSV、逐端口 CSV、验收 JSON、PNG 和 PDF 位于 `runs/real-qualified-artifacts`，并已随本报告回传。

## 方法与口径

- B1 是 DCQCN + PFC + FIFO。B2 增加 HostCC 风格的 RNIC 统一标记。B3 用按目的域轮询发包，仍共享 VC0。B4 为每个 VL 提供独立满额信用池，同时获得隔离和额外信用容量，视为硬件上界。
- KV 模型采用四层各 64 B/token，层间隔 4 µs，消息切片上限 128 KiB。HBM、本机 DRAM 和跨机池构成逐级驱逐的 LRU，容量为 32,768 / 65,536 / 262,144 token。前 25% 请求用于预热。实际哈希决定命中与分片，KV 字节和层间计算节奏使用模型参数。
- Mooncake 使用 512-token 块。预热结束后按 3 秒分桶，在请求数位于 P95 至 P99 的桶内用种子 1 的 Gamma 间隔生成桶内位置，目标 CV 为 1.61。W1 最大字节窗的预跑中，B2 有 288 个任务在 5 ms 时未完成。最终四档共用 PD 与池写合计不超过 10 MiB 的最高字节窗，保留选中请求的全部字节。Cluster 选择池写字节量最高的窗口，并将逐级驱逐的块按哈希分配到四个跨 Leaf 池分片。
- Qwen 使用 16-token 块和原始相对时间。Chat 和 Coder 独立选择峰值子窗，各自只平移零点后叠加。公开记录的毫秒精度限制了 750 µs 窗内可区分的到达时间。Chat 发送至空闲 GPU_1，Coder 发送至 126 Gb/s 的 GPU_0，缓存读回建模为本地 H2D。W3 没有 DRAM RDMA。
- W2 每轮 GPU `COMPUTE` 完成后，Ring 与本地 ZeRO-Offload 写可同时开始。Checkpoint 大小按 AliStorage2019 累积分布独立采样，15 µs 的下发节奏是模型参数。
- W1 的 4-rank Top-2 MoE 在 135 µs 启动首轮，周期 90 µs。Cluster 的 4-rank Top-2 MoE 比同轮 16-rank Ring 早 35 µs。Cluster Ring 首轮在 44 µs，周期 160 µs。四条跨 Leaf 受害流在 24 µs 周期内按源错开 2 µs。最终两个场景各用 64 tokens/rank，每个远程 expert activation 为 256 B。先用 HP-only 预跑校准纯 fabric PFC，最终参数在所有四档、混合负载与对照中共用。
- W2 的 4-rank Ring 每 rank 192 KiB，共 6 个网络 phase。Cluster 的 16-rank Ring 每 rank 128 KiB，共 30 个网络 phase。Ring 按上游 schedule 的 ReduceScatter 和 AllGather 顺序发包。生成器也支持 registry 的 recursive-halving-doubling。MoE 最多 3 个 Dispatch phase、1 个原生 GPU `COMPUTE` phase（15–30 µs）和 3 个反向 Combine phase。根任务 delay 相对仿真零点，后继使用相对 delay。HP 和 LP 分别用 lane 1 和 lane 7，本地 `MEM_STORE` 用 lane 2。
- CCT 从本轮首次发射到最后一条任务完成。MoE 包含中间计算。Cluster 表中 CCT 合并两类迭代取均值，CSV 同时提供按算法的结果。Request KV 从请求释放到其全部建模切片完成，单请求的 P99 等于该请求耗时。
- HP 和 LP goodput 汇总 0–750 µs 的对应任务终点接收字节。Cluster 跨 Leaf 受害流单列。TX PFC 统计同窗 RNIC 实际发出的 PAUSE 帧。VC0 取各 RNIC 中信用低于自身最大观测包预算的最高时间占比。B4 使用独立 VL，因此 VC0 留空。任务和请求完成的观测持续至 5 ms。

## 复现

在 worktree 根目录运行。DAG 生成使用 Python 3.10+，指标和图使用 Nexus 环境。

```bash
suite=scratch/nexus_scenarios
py=/home/huangr/miniconda3/envs/nexus/bin/python
traces=/storage/huangr/nexus/simulation/traces
sim=build/scratch/ns3.44-ub-quick-example

git submodule update --init --recursive
"$py" ./ns3 configure --enable-modules=unified-bus --enable-tests --disable-examples \
  --disable-mpi --disable-mtp --disable-werror --build-profile=release -G "Unix Makefiles"
"$py" ./ns3 build -j 16 ub-quick-example test-runner
python3 "$suite/workloads/download_traces.py" --directory "$traces"
for kind in main hp repeat; do
  flags=()
  if [[ "$kind" == hp ]]; then flags=(--hp-only); fi
  python3 "$suite/generate_scenarios.py" --simulator "$sim" --output "$suite/cases/repro-$kind" \
    --workload-mode real_trace --trace-directory "$traces" --profile gen5_400g \
    --baseline b1 b2 b3 b4 "${flags[@]}"
  python3 "$suite/run_experiments.py" --simulator "$sim" --cases "$suite/cases/repro-$kind" \
    --output "$suite/runs/repro-$kind" --profile gen5_400g --baseline b1 b2 b3 b4 \
    --scenario w1_agentic_rl_real w2_training_offload_real w3_multi_gpu_real cluster_16node_real \
    --seed 1 --stop-ms 5 --jobs 4 --fc-model s1-port-fc
done
diff -qr "$suite/cases/repro-main" "$suite/cases/repro-repeat"
"$py" "$suite/baseline_metrics.py" "$suite/runs/repro-main" --output "$suite/runs/repro-artifacts"
"$py" "$suite/validate_real_workloads.py" --runs "$suite/runs/repro-main" \
  --controls "$suite/runs/repro-hp" --repeat "$suite/runs/repro-repeat" \
  --trace-directory "$traces" --output "$suite/runs/repro-artifacts/validation.json"
```
