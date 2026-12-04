# Nexus long-window experiment

Use the Wave-2 S3 400 Gb/s configuration, 400 × 160-byte Single-VC0
budget, three single-host senders and RNG run 1 throughout. Keep native pacing,
marking, thresholds, topology and routing fixed within each workload. B1 is
the control, B2 adds HostCC marking, B3 separates RNIC queues while retaining
shared credit, and B4 gives each VL a full pool as a hardware oracle.
B4 changes both separation and the total available credit.

- Step: keep HP task releases periodic for 10 ms. Inject LP and local work
  only in [2, 7) ms. Stop by 12 ms. Phase C ends at 10 ms for goodput.
- Sustained: send the Wave-2 workload periodically for 20 ms, then stop by
  22 ms. Use two 2 ms endpoint windows to distinguish transient behavior
  from the end of the load.
- Cluster: inject for 5 ms and stop by 7 ms. Time a 1 ms probe first. A
  360 s wall-clock limit protects each full cluster run. If the limit is
  exceeded, retain the evidence and run a shorter explicit case.
- Calibration: use W1 B2 and identical compact trace settings at 0.12,
  5, 10 and 20 ms injection durations. Record process wall time, peak RSS,
  tasks and actual on-disk trace bytes. Also retain a full-trace 120 µs
  single-case control for validating the observation path.

Expect B2 to cut HP rate when congestion is local. This prediction is
weakened by no cuts or no rate difference from B1. Expect B3 to retain
credit starvation and B4 to isolate HP. Judge via HP and LP receive
goodput, completion cohort tail and incomplete work, credit time below
one packet, RNIC/Leaf/Spine pause and cross-leaf victim goodput. Keep
negative results and incomplete runs. Treat DCQCN IDLE/reset as a
separate state from timer and byte-counter recovery. Record observed event
cadence rather than assuming a particular RTT.

Gather exact payload receive, sender rate, PFC transmission and credit
state events, plus queue occupancy sampled at 20 µs. Preserve raw traces
on the server. The local deliverable contains phase, time-bin, port,
rate-event and calibration summaries with figures. Limit each batch to
four simulations and each build to 16 jobs.
