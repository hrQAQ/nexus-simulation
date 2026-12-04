#!/usr/bin/env python3
"""Generate and run the calibrated Nexus long-window matrix."""
import argparse
import hashlib
import json
import re
import os
import signal
import subprocess
import sys
import time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from generate_scenarios import (BASELINES, SCENARIOS, build_scenario, runtime_defaults, write_csv)

PROFILE = "gen5_400g"
NAMES = dict(zip(("w1", "w2", "w3", "cluster"), SCENARIOS))
GROUPS = (
    ("short", ("w1",), ("b2",), 120, 5),
    ("short-full", ("w1",), ("b2",), 120, 5),
    ("step", ("w1", "w2", "w3"), tuple(BASELINES), 10000, 12),
    ("sustained", ("w1", "w3"), tuple(BASELINES), 20000, 22),
    ("cluster-probe", ("cluster",), ("b2",), 1000, 3),
    ("cluster", ("cluster",), tuple(BASELINES), 5000, 7),
    ("cluster-2ms", ("cluster",), tuple(BASELINES), 2000, 4),
    ("perf5", ("w1",), ("b2",), 5000, 7),
    ("perf10", ("w1",), ("b2",), 10000, 12),
)


def matrix():
    for group, workloads, baselines, load, stop in GROUPS:
        for workload in workloads:
            for baseline in baselines:
                yield dict(group=group, workload=workload, baseline=baseline, load_end_us=load,
                           stop_ms=stop, run_id=f"{group}-{workload}-{baseline}")


def generate(item, case_dir, catalog):
    group, workload, baseline = (item[k] for k in ("group", "workload", "baseline"))
    scenario = NAMES[workload]
    case = build_scenario(scenario, PROFILE, BASELINES[baseline][0], 3, baseline)
    if not group.startswith("short"):
        groups = {}
        for task, label in zip(case.traffic, case.labels):
            task_id, src, dst, size, _, _, delay, _, _ = task
            _, _, role, victim, work = label
            if role == "LP":
                size -= (256, 640, 1280)[(src + task_id) % 3]
            groups.setdefault((src, dst, role, victim, work, size // 1024), []).append(int(delay[:-2]))
        names = {node_id: name for name, (node_id, _) in case.nodes.items()}
        case.traffic.clear()
        case.labels.clear()
        for (src, dst, role, victim, work, size_kib), releases in groups.items():
            start, end = 0, item["load_end_us"]
            if group == "step" and role in ("local", "LP"):
                start, end = 2000, 7000
            period = releases[1] - releases[0]
            if releases != list(range(releases[0], 120, period)):
                raise ValueError(f"Wave-2 release train is not periodic: {releases}")
            case.train(names[src], names[dst], role, work, range(start + releases[0], end, period),
                       size_kib, victim=bool(victim))

    if group != "short-full":
        defaults, globals_ = (dict(entries) for entries in catalog)
        defaults["ns3::UbPort::FlowControlSampleInterval"] = "+20000ns"
        for key, value in {"UB_NEXUS_COMPACT_TRACE": "true", "UB_QUEUE_TRACE_ENABLE": "true",
                           "UB_QUEUE_SAMPLE_INTERVAL_NS": "20000"}.items():
            if key not in globals_:
                raise ValueError(f"Missing simulator global {key}")
            globals_[key] = value
        catalog = defaults, globals_
    case.write(case_dir, scenario, PROFILE, catalog)
    attribute_file = case_dir / "network_attribute.txt"
    if group != "short-full":
        # The original Wave-2 generator enables the per-packet port log.
        attribute_file.write_text(attribute_file.read_text().replace(
            'global UB_PORT_TRACE_ENABLE "true"', 'global UB_PORT_TRACE_ENABLE "false"'))
    metadata = json.loads((case_dir / "case.json").read_text())
    metadata.update(item, tasks=len(case.traffic), rng_run=1, sample_us=20 if group != "short-full" else 1)
    (case_dir / "case.json").write_text(json.dumps(metadata, indent=2) + "\n")
    spec = (
        f"# {item['run_id']}\n\n{len(case.nodes)} nodes, {len(case.links)} links, "
        f"{len(case.traffic)} tasks. Wave-2 {scenario} topology and {baseline.upper()} preset.\n"
        f"Injection ends at {item['load_end_us']} µs. Simulator stop bound {item['stop_ms']} ms. RNG run 1.\n"
    )
    (case_dir / "experiment-spec.md").write_text(spec)
    return metadata


def run(simulator, path, metadata, timeout):
    cmd = [str(simulator), f"--case-path={path}", f"--rng-run={metadata['rng_run']}",
           f"--stop-ms={metadata['stop_ms']}"]
    log_path = path / "simulator.log"
    started = time.monotonic()
    result = dict(metadata, status="error", returncode=None, command=cmd)
    with log_path.open("w") as log:
        with subprocess.Popen(
            ["/usr/bin/time", "-f", "%e %M", "-o", str(path / "process_time.txt"), *cmd],
            cwd=path, stdout=log, stderr=subprocess.STDOUT, start_new_session=True,
        ) as process:
            try:
                returncode = process.wait(timeout=timeout)
                result.update(returncode=returncode,
                              status="exited" if returncode == 0 else "failed")
            except subprocess.TimeoutExpired:
                os.killpg(process.pid, signal.SIGKILL)
                process.wait()
                result["status"] = "timeout"
    result["elapsed_s"] = round(time.monotonic() - started, 6)
    timing = path / "process_time.txt"
    if timing.exists():
        match = re.search(r"(?m)^([0-9.]+) (\d+)$", timing.read_text())
        if match:
            result.update(wall_s=float(match[1]), rss_kib=int(match[2]))
    log = log_path.read_text(errors="replace")
    drops = re.search(r"Runtime packet drops:\s*(\d+)", log)
    result.update(runtime_drops=int(drops[1]) if drops else None,
                  trace_bytes=sum(p.stat().st_size for p in (path / "runlog").glob("*") if p.is_file()),
                  fc_config_loaded="[setup] Load port_fc.csv" in log)
    if result["status"] == "exited" and (not result["fc_config_loaded"] or drops is None):
        result["status"] = "missing-final-evidence"
    (path / "run.json").write_text(json.dumps(result, indent=2) + "\n")
    print(f"{metadata['run_id']} {result['status']} {result['elapsed_s']:.2f}s "
          f"{result['trace_bytes'] / 2**20:.1f} MiB", flush=True)
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--simulator", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--group", nargs="+", choices=[row[0] for row in GROUPS], required=True)
    parser.add_argument("--jobs", type=int, choices=range(1, 5), default=4)
    args = parser.parse_args()
    simulator = args.simulator.resolve(strict=True)
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    # A single batch holds the lock for the entire worktree output.
    import fcntl
    lock = (output / ".simulator.lock").open("w")
    fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
    catalog = runtime_defaults(simulator)
    rows = [row for row in matrix() if row["group"] in args.group]
    manifest = output / ("manifest-" + "-".join(args.group) + ".csv")
    write_csv(manifest, ",".join(rows[0]), (row.values() for row in rows))
    (output / "simulator.sha256").write_text(
        f"{hashlib.sha256(simulator.read_bytes()).hexdigest()}  {simulator}\n")
    with ThreadPoolExecutor(max_workers=args.jobs) as pool:
        jobs = []
        for item in rows:
            case_dir = output / item["run_id"]
            if (case_dir / "run.json").is_file():
                continue
            if case_dir.exists():
                raise FileExistsError(f"Inspect unfinished case before retrying: {case_dir}")
            metadata = generate(item, case_dir, catalog)
            timeout = 360 if item["group"].startswith("cluster") else 1200
            jobs.append(pool.submit(run, simulator, case_dir, metadata, timeout))
        return int(any([job.result()["status"] != "exited" for job in jobs]))


if __name__ == "__main__":
    raise SystemExit(main())
