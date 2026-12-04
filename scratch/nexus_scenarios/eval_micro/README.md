# Wave-4A Nexus microbenchmarks

Each design point uses one fixed graph, traffic schedule and RNG seed with a
single ns-3 attribute changed in each comparison. The analyzer checks the
resolved attributes and independently hashes the input CSV artifacts.

From this worktree on `186-tcloud`:

```sh
PY=/home/huangr/miniconda3/envs/nexus/bin/python
S=scratch/nexus_scenarios/eval_micro
CC=gcc-12 CXX=g++-12 "$PY" ./ns3 configure --enable-modules=unified-bus \
  --disable-examples --disable-tests --disable-mpi --disable-mtp --disable-werror -d release
"$PY" ./ns3 build -j 16 ub-quick-example
"$PY" "$S/run.py" --simulator build/scratch/ns3.44-ub-quick-example \
  --output ../wave4a-reproduction --jobs 6
"$PY" "$S/analyze.py" ../wave4a-reproduction ../wave4a-reproduction-results
"$PY" "$S/plot.py" ../wave4a-reproduction-results
```

Use a fresh output path. The original run used `../wave4a-final` with
`--shared-runs ../wave4a-shared-40ms` in analysis. The runner now applies the
same 40 ms upper bound to both shared-hop cases in one invocation.

- Per-case `run.json` records the command, binary hash, exit, packet drops
  and task-completion status. `micro.json` captures the fixed inputs and
  the changed attribute.
- The report and CSVs use raw `TaskTrace`, `NexusRx`, `PfcTrace`,
  `FlowControlSample`, `QueueTrace`, and Nexus/DCQCN control traces.
- The output's `series/` directory holds the derived traces used to render
  the figures.

[Measured results](results/MICROBENCHMARK_REPORT.md)
