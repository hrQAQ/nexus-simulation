#!/usr/bin/env python3
"""Run generated cases concurrently, keeping a ledger and separate runlogs."""
import argparse
import hashlib
import itertools
import math
import json
import shutil
import subprocess
import time
from concurrent.futures import ThreadPoolExecutor, as_completed
from pathlib import Path

from generate_scenarios import BASELINES, HEADERS, PROFILES, ROOT, SCENARIOS, VC_MODES, write_csv
from workloads import REAL_SCENARIOS


def run_case(simulator, source, destination, seed, stop_ms, timeout, fc_model):
    started = time.monotonic()
    destination.mkdir(parents=True, exist_ok=False)
    command = [str(simulator), f"--case-path={destination}", f"--rng-run={seed}",
               f"--stop-ms={stop_ms}"]
    result = dict(json.loads((source / "case.json").read_text(encoding="utf-8")),
                  run_id="/".join(destination.parts[-5:]), rng_run=seed, stop_ms=stop_ms,
                  fc_model=fc_model, case_dir=str(source), run_dir=str(destination),
                  command=command, returncode=None, status="error",
                  fc_config_loaded=False)
    with (destination / "simulator.log").open("w", encoding="utf-8") as log:
        try:
            for filename in (*HEADERS, "case.json", "network_attribute.txt"):
                shutil.copy2(source / filename, destination / filename)
            if result.get("workload_mode") == "real_trace":
                shutil.copy2(source / "trace_audit.json", destination / "trace_audit.json")
                timeout = min(timeout, 240 if result["scenario"] == REAL_SCENARIOS[-1] else 120)
            process = subprocess.run(command, cwd=destination, stdout=log,
                                     stderr=subprocess.STDOUT, timeout=timeout, check=False)
            result.update(returncode=process.returncode,
                          status="exited" if process.returncode == 0 else "failed")
        except subprocess.TimeoutExpired:
            result["status"] = "timeout"
        except OSError as error:
            log.write(f"{error}\n")
    with (destination / "simulator.log").open(encoding="utf-8", errors="replace") as log:
        result["fc_config_loaded"] = any("[setup] Load port_fc.csv" in line for line in log)
    if (result["status"] == "exited" and
            result["fc_config_loaded"] != (fc_model == "s1-port-fc")):
        result["status"] = "fc-mode-mismatch"
    result["wall_seconds"] = round(time.monotonic() - started, 6)
    (destination / "run.json").write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--simulator", required=True, type=Path)
    parser.add_argument("--cases", type=Path, default=ROOT / "cases")
    parser.add_argument("--output", type=Path, required=True, help="New batch directory")
    parser.add_argument("--scenario", nargs="+", choices=SCENARIOS + REAL_SCENARIOS, default=SCENARIOS)
    parser.add_argument("--profile", nargs="+", choices=PROFILES, default=["gen4_200g"])
    parser.add_argument("--vc-mode", nargs="+", choices=VC_MODES, default=["single_vc0"])
    parser.add_argument("--seed", nargs="+", type=int, default=[1])
    parser.add_argument("--jobs", type=int, default=2)
    parser.add_argument("--stop-ms", type=int, default=5)
    parser.add_argument("--timeout", type=float, default=300, help="Wall seconds per case")
    parser.add_argument("--fc-model", required=True, choices=("s1-port-fc", "stock-uniform"),
                        help="FC capability of the supplied simulator build")
    parser.add_argument("--baseline", nargs="+", choices=BASELINES)
    args = parser.parse_args()
    if not math.isfinite(args.timeout) or min(args.jobs, args.stop_ms, min(args.seed), args.timeout) <= 0:
        parser.error("jobs, stop-ms, seeds and timeout must be positive")
    if any(name in REAL_SCENARIOS for name in args.scenario) and args.jobs > 6:
        parser.error("Real workloads allow up to six simultaneous simulations")
    simulator = args.simulator.resolve(strict=True)
    batch = args.output.resolve()
    matrix = dict.fromkeys(itertools.product(args.scenario, args.profile, args.baseline or args.vc_mode, args.seed))
    for scenario, profile, mode, seed in matrix:
        case = args.cases / scenario / profile / mode
        for filename in (*HEADERS, "case.json", "network_attribute.txt"):
            if not (case / filename).is_file():
                parser.error(f"Missing generated input: {case / filename}")
    batch.mkdir(parents=True, exist_ok=False)
    (batch / "simulator.sha256").write_text(
        f"{hashlib.sha256(simulator.read_bytes()).hexdigest()}  {simulator}\n", encoding="utf-8"
    )
    results = []
    with ThreadPoolExecutor(max_workers=args.jobs) as executor:
        jobs = []
        for scenario, profile, mode, seed in matrix:
            path = Path(scenario, profile, mode)
            jobs.append(executor.submit(run_case, simulator, (args.cases / path).resolve(),
                                        batch / path / f"seed-{seed}", seed, args.stop_ms,
                                        args.timeout, args.fc_model))
        for job in as_completed(jobs):
            result = job.result()
            results.append(result)
            print(f"{result['run_id']} {result['status']} {result['wall_seconds']:.3f}s", flush=True)
    fields = "run_id,scenario,profile,vc_mode,baseline,fc_model,rng_run,stop_ms,status,returncode,fc_config_loaded,wall_seconds,run_dir"
    write_csv(batch / "runs.csv", fields,
              ([item.get(key) for key in fields.split(",")] for item in sorted(results, key=lambda r: r["run_id"])))
    return int(any(item["status"] != "exited" for item in results))


if __name__ == "__main__":
    raise SystemExit(main())
