# Wave-2 S3 experiment

The main matrix uses W1, W2, W3 and the 16-host leaf–spine scenario. Each
gen5_400g case runs B1 through B4 with RNG runs 1, 2 and 3. The same matrix
runs on gen4_200g with RNG run 1. The u250_gen3 W1 case checks the 50-cell
setting with RNG run 1. A job may run for up to 300 wall-clock seconds and
the simulator may run for up to 5 ms to drain traffic.

| Comparison | Main change | Prediction | Evidence that would weaken the prediction |
|---|---|---|---|
| B2 vs B1 | Host-wide ECN at the RNIC | Inbound HP sees additional rate cuts. Its FCT or goodput can worsen even though it targets a different device. | Stable HP sender-rate traces and no HP tail penalty. |
| B3 vs B1 | Per-domain round-robin service | Queue separation may improve HP service, while shared credit can still block HP and cause TX PFC. | Adequate shared credit throughout or no HP credit blocks and no RNIC TX PFC. |
| B4 vs B3 | Independent full-sized hardware credit pools | HP credit blocks and FCT fall, with less PFC propagated toward the fabric. | Similar HP credit blocks, FCT and PFC despite independent pools. |

Topology, link rate, workload, routing, native DCQCN sender, ECN thresholds
in fabric switches, observation window and tracing are held fixed within
each workload and link profile. B4 uses the full calibrated Single-VC0
budget in each VL, an idealized hardware upper bound. The comparison
therefore changes both isolation and available credit capacity. The unit
test exercises resource isolation directly with a one-cell LP pool.
Credit exhaustion is evaluated against the largest observed packet debit.
Literal zero is also reported and can differ because credits are indivisible.

The observation window is 0–120 µs for receive goodput, transmitted pause
frames, pause occupancy and credit time fractions. Task FCT includes
post-window completions through the simulation stop. Record offered and
completed tasks, runtime drops, repeated TP receives and simulator exit
status. Preserve raw traces, inputs, output CSVs, figures and run ledgers.

The Wave-1 case and full-load nominal probes are retained under
`runs/probe-stock` and `runs/probe-nominal`. Both saturated Single-VC0 so
long that HP goodput reached zero. The reduced-load probe used bursts with
service gaps. A final probe increased HP chunks and varied LP packet tails
to resolve the application-level FCT and sender-rate effects.

## Commands

From the worktree root:

```bash
py=/home/huangr/miniconda3/envs/nexus/bin/python
sim=build/scratch/ns3.44-ub-quick-example
suite=scratch/nexus_scenarios
cases=$suite/cases/baselines
runs=$suite/runs/baselines
"$py" "$suite/generate_scenarios.py" --simulator "$sim" --output "$cases" \
  --profile gen5_400g gen4_200g --baseline b1 b2 b3 b4
"$py" "$suite/generate_scenarios.py" --simulator "$sim" --output "$cases" \
  --scenario w1_agentic_rl_single_host --profile u250_gen3 --baseline b1 b2 b3 b4
"$py" "$suite/run_experiments.py" --simulator "$sim" --cases "$cases" --output "$runs/gen5" \
  --profile gen5_400g --baseline b1 b2 b3 b4 --seed 1 2 3 --fc-model s1-port-fc --jobs 12
"$py" "$suite/run_experiments.py" --simulator "$sim" --cases "$cases" --output "$runs/gen4" \
  --profile gen4_200g --baseline b1 b2 b3 b4 --seed 1 --fc-model s1-port-fc --jobs 12
"$py" "$suite/run_experiments.py" --simulator "$sim" --cases "$cases" --output "$runs/u250" \
  --scenario w1_agentic_rl_single_host --profile u250_gen3 --baseline b1 b2 b3 b4 \
  --seed 1 --fc-model s1-port-fc --jobs 4
"$py" "$suite/baseline_metrics.py" "$runs/gen5" "$runs/gen4" "$runs/u250" --output "$runs" \
  --figure-profile gen5_400g gen4_200g
```
