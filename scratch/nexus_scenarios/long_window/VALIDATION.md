# 口径与复现

```bash
py=/home/huangr/miniconda3/envs/nexus/bin/python
suite=scratch/nexus_scenarios
runs=$suite/runs/long-window
out=$suite/runs/long-window-final
sim=build/scratch/ns3.44-ub-quick-example
./ns3 configure --enable-modules=unified-bus --disable-examples --disable-tests \
  --disable-mpi --disable-mtp --disable-werror -d release -G 'Unix Makefiles'
./ns3 build -j 16 ub-quick-example
"$py" "$suite/long_window/run.py" --simulator "$sim" --output "$runs" \
  --group short short-full cluster-probe --jobs 3
"$py" "$suite/long_window/run.py" --simulator "$sim" --output "$runs" \
  --group step perf5 perf10 sustained cluster --jobs 4
"$py" "$suite/long_window/analyze.py" "$runs" "$out" --jobs 2
"$py" "$suite/long_window/plot.py" "$out"
"$py" "$suite/long_window/report_tables.py" "$out"
```

- Goodput 按接收时间累计去重后的 TP 有效载荷，100 µs 一桶，每桶除以自己的时长。跨 Leaf 租户与 HP 分开统计。阶段内可能收到上一阶段发出的数据。
- FCT 按任务计划发起时间划入阶段，从源端 WQE 开始到完成计时。P99 仅由 stop 前完成的任务计算，同时报告未完成数。欠载或右删失严重时需结合完成比例阅读 P99。
- Pause 帧使用端口的发送计数器增量。Pause 占比是同一端口至少一个 VL 处于发送端 XOFF 状态的时间比例，阶段表取同一层最忙端口。该值代表模型的 XOFF 状态占空比。次数与速率在同层端口求和。
- Credit 按状态变化精确做时间加权。满包预算取对应端口和 VL 观察到的最大单包扣减。阶段表取 RNIC PCIe 端口中低于预算的最大比例，图按 RNIC 求信用均值。B4 的信用曲线用 HP VL1，LP VL7 在 CSV 中单列。
- 活跃发送端速率用 START 至 IDLE 间的分段常值积分，按所有同类 TP 活跃时间加权。最低速率包括瞬时 CNP 降速。恢复事件包括定时器和字节计数器。完整周期定义为同一活跃段内 CNP 降速、至少一次实际加速、再收到 CNP 降速。
- 队列为模拟器输出端口 VOQ 与 egress 的合计字节，每 20 µs 采样。W1/Cluster 看 MC0→DRAM0，W2 看 PCIe Switch→RC IIO，W3 看 PCIe Switch→GPU0。图以每 100 µs 桶的采样均值显示。长窗口保留了模型原有的部分 VOQ 事件行，汇总仅使用周期样本。
- wall 时间和 RSS 为 GNU time 对仿真进程的实测。trace 体积为 runlog 中所有文件的逻辑字节数。四个并发工位可能共享 I/O，短跑与长跑均包含 trace 开销。
- 健康期 A 只发 HP，B 注入本地流和 LP，C 停止新注入 LP 和本地流。阶段边界前排队的数据仍可继续传输。各阶段的流量强度沿用 Wave-2 单个任务大小和发放间隔。
- 丢包以模拟器结束时的 runtime drop 计数为准。TP 接收端额外统计重复的源 TPN/PSN。启用的重传模式由每次生成的属性快照确认。
