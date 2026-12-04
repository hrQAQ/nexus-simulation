# Wave-1 S2 验证报告

验证环境为 `186-tcloud` 的 `wt-scenarios` worktree。
基线提交为 `691c07a9`，Python 为 Nexus 环境的 3.8.20。
通过 `scratch/ub-quick-example.cc` 追到原生 case runner，核对了
DCQCN Fig.10 和小信用 CBFC 的配置、`net_sim_builder.py` 输出表头、
原生 trace 写入代码及 `parse_trace.py` 调用方式。分析工具使用已初始化、
且与 worktree gitlink 一致的子模块 `0fec3aed`。

## 默认拓扑

默认档位为 `gen4_200g / single_vc0`，W1–W3 各 3 个远端发送端。
两个端口均纳入链路统计，表中的端口数按流控类型分列。
任务计数的顺序为 HP / LP / 本地 / 独立受害者。部分 HP 流也带受害者观测标签。

| 场景 | 仿真节点 | 链路 | 路由表行 | 端点业务流 | 任务数及分类 | PFC / CBFC 端口 |
| --- | ---: | ---: | ---: | ---: | --- | --- |
| `w1_agentic_rl_single_host` | 14 | 13 | 104 | 8 | 69（21 / 36 / 12 / 0） | 8 / 18 |
| `w2_offload_storage_single_host` | 14 | 13 | 104 | 8 | 69（21 / 36 / 12 / 0） | 8 / 18 |
| `w3_multi_gpu_shared_nic` | 9 | 8 | 48 | 7 | 63（21 / 36 / 6 / 0） | 8 / 8 |
| `cluster_16node_leaf_spine` | 58 | 60 | 1,824 | 28 | 228（56 / 96 / 48 / 28） | 48 / 72 |

## 检查结果

- 60 组生成组合通过自检，覆盖全部链路档位、VC 模式和适用的发送端数量。
  另外复查了最终落盘的 24 组。所有端口均连接，所有业务流双向可达，
  到每个目的设备的每条等价分支都沿严格递减跳数到达目的端。
- `port_fc.csv` 与 S1 的读取表头和枚举一致，`param` 留空继承默认预算。
  运行日志逐次核对了 S1 实际加载该文件。
- Mock 验证覆盖 gzip 任务 trace、未完成任务、同一帧的多个优先级、
  重叠与未恢复暂停、S1 累积发送计数、VC0 cell 到字节换算及可选的信用格式。
  吞吐、FCT、PFC 和 VC0 各生成一对 PNG/PDF。

## 真实运行

最终 24 组输入位于 `cases/final/<scenario>/<profile>/<vc-mode>/`。
原始运行记录、指标与图片位于 `runs/final/`。命令见 README，每组 seed 1、
观察窗口 5 ms，并发度 4。记录保留在远端，Git 提交包含脚本和此报告。

400G 集群 Single-VC0 预跑在 64 KiB headroom 下记录了 9 个入口缓冲丢包。
该速度档位调整到 128 KiB 后复跑，其他速率维持 64 KiB。
这是对此次仿真输入的缓冲设定，后续可用真实设备标定。

| 验证项 | 结果 |
| --- | --- |
| S1 混合流控矩阵 | 24 / 24 退出码 0，24 / 24 加载 `port_fc.csv` |
| 应用任务 | 下发、启动、完成均为 2,574，分别为 W1 414、W2 414、W3 378、集群 1,368 |
| 模拟器丢包统计 | 24 组均为 0 |
| 原生 PFC trace | 24 组均有 PAUSE 事件，222 个运行内端口观测到 S1 非零发送计数 |
| S1 VC0 采样 | 12 组 Single-VC0 共 187,868 条剩余信用样本 |
| 上游 `parse_trace.py` | 24 组任务统计与 24 组端口吞吐 CSV |
| 论文图 | 每档位各输出吞吐、FCT 与 PFC，另输出代表端口 VC0，共 10 对 PNG/PDF，见 `runs/final/figures-paper/` |

最终运行所用 S1 `ub-quick-example` 的 SHA-256 为
`b2dae77fd257b1fd09bf5aa4dad7b9ed553c2a09799266d233dd68c23dbba78a`。
验证涵盖输入、运行和指标链路。跨 GPU HoL 与全网 PFC 扩散的因果判定还需
对照实验，当前轨迹可用来挑选后续测量的端口和时间窗。
