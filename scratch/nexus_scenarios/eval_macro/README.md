# Wave-4B reproducibility

Simulator changes are absent from this experiment package. Build the simulator from the experiment branch with GCC 12 and Release. The source revision used for the measurements was 7fa0cc1f. The four reused generator modules add experiment controls and pass the planned seed to the simulator.

```sh
git submodule update --init --recursive
CC=gcc-12 CXX=g++-12 ./ns3 configure --build-profile=release
./ns3 build -j 16 ub-quick-example
suite=scratch/nexus_scenarios
macro="$suite/eval_macro"
sim=build/scratch/ns3.44-ub-quick-example
results="$suite/runs/wave4-repro-results"
runs="$suite/runs/wave4-repro"
py=/home/huangr/miniconda3/envs/nexus/bin/python
python3 "$macro/run.py" --simulator "$sim" --trace-dir ../traces --output "$runs" --jobs 4
"$py" "$macro/measure.py" --runs "$runs" --output "$results"
"$py" "$macro/plots.py" "$results"
"$py" "$macro/report.py" "$results"
python3 "$macro/validate.py" --runs "$runs" --results "$results"
```

The finalized matrix contains 265 runs. The default E5 headroom is the common 1 MiB value used in the report. Reproduce the archived initial E5 batch in a separate output directory with `--only e5 --e5-headroom-bytes 0`. The initial return code is nonzero because the simulator aborts on a packet drop. Run `drain.py` with the primary runs, a fresh output directory, and the destination CSV to repeat the deadline diagnostic. It changes only the simulator stop time.

The six trace files must match the checksums verified by `workloads/trace_loader.py`. The original run directories on 186-tcloud are `wave4-macro`, `wave4-e1-long`, `wave4-e5-headroom`, and `wave4-drain`, relative to `scratch/nexus_scenarios/runs`. `wave4-final` points to the cases used in the finalized matrix. The full simulator logs and per-case data remain there. The optional deadline checks describe progress after the original deadlines and do not replace the original gate results.

`validate.py` exits nonzero whenever a requested quality gate is missed. It writes matched input hashes, checks the RNIC policy and the real-trace DAGs, and lists the exact runs that failed. The 350 dpi PNGs have equivalent vector PDFs. CSVs preserve individual runtime records, application latency samples, PFC port counters, and E4 phase, 100 µs series, and DCQCN sender events.
