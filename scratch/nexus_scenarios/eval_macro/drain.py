#!/usr/bin/env python3
"""Test whether missed Nexus deadlines persist after extending the drain window."""
import argparse
import hashlib
import json
import shutil
import sys
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from generate_scenarios import HEADERS
from report import write
from measure import payloads
from long_window.run import run
from parse_metrics import PS_PER_MS, collect_tasks

CASES = {
    "e4-sustained-w1-nexus-s1": 32,
    "e4-sustained-w3-nexus-s1": 32,
    "e6-cascade-16-cluster-nexus-s1": 12,
    "e5-hw-u250_gen3-w1-nexus-s1": 10,
    "e5-hw-gen4_200g-w1-nexus-s1": 10,
    "e5-hw-gen5_400g-w1-nexus-s1": 10,
    "e5-rtt-32us-w1-nexus-s1": 10,
    "e5-local-3x-w1-nexus-s1": 10,
}


def verify(path, stop):
    tasks, _ = collect_tasks(path, stop * PS_PER_MS)
    return dict(total=len(tasks), **{f"{role.lower()}_unfinished":
               sum(t[2] == role and t[11] is None for t in tasks)
               for role in ("HP", "LP", "local", "victim", "compute")})


def diagnose(simulator, runs, out, name, stop_ms):
    original = runs / name
    dest = out / name
    metadata = json.loads((original / "case.json").read_text())
    original_stop = metadata["stop_ms"]
    if not dest.exists():
        dest.mkdir()
        for filename in (*HEADERS, "network_attribute.txt"):
            shutil.copy2(original / filename, dest / filename)
        metadata.update(stop_ms=stop_ms)
        (dest / "case.json").write_text(json.dumps(metadata, indent=2) + "\n")
        run(simulator, dest, metadata, 1200)
    result = json.loads((dest / "run.json").read_text())
    inputs_match = all((original / filename).read_bytes() == (dest / filename).read_bytes()
                       for filename in (*HEADERS, "network_attribute.txt"))
    tasks, _ = collect_tasks(dest, stop_ms * PS_PER_MS)
    _, repeats = payloads(dest / "runlog", {task[0]: task for task in tasks},
                          metadata["load_end_us"] * 1_000_000, stop_ms * PS_PER_MS)
    return dict(run_id=name, original_stop_ms=original_stop, extended_stop_ms=stop_ms,
                status=result["status"], runtime_drops=result["runtime_drops"], repeated_tp_receives=repeats,
                unchanged_simulator_inputs=inputs_match,
                **{f"original_{k}": v for k, v in verify(original, original_stop).items()},
                **{f"extended_{k}": v for k, v in verify(dest, stop_ms).items()})


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for key in ("simulator", "runs", "output", "csv"):
        parser.add_argument(f"--{key}", type=Path, required=True)
    args = parser.parse_args()
    runs, out, sim = args.runs.resolve(), args.output.resolve(), args.simulator.resolve(strict=True)
    out.mkdir(parents=True, exist_ok=True)
    expected = (runs / "simulator.sha256").read_text().split()[0]
    if hashlib.sha256(sim.read_bytes()).hexdigest() != expected:
        raise ValueError("Drain comparison requires the same simulator")
    with ThreadPoolExecutor(max_workers=2) as pool:
        jobs = [pool.submit(diagnose, sim, runs, out, name, stop) for name, stop in CASES.items()]
        write(args.csv, [job.result() for job in jobs])


if __name__ == "__main__":
    main()
