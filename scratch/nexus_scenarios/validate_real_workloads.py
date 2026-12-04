#!/usr/bin/env python3
"""Gate the trace matrix, HP-only controls and an independent deterministic rerun."""
import argparse
import json
import re
from collections import defaultdict
from pathlib import Path

from baseline_metrics import actual_pause_frames, summarize
from generate_scenarios import BASELINES, HEADERS, read_csv
from parse_metrics import PS_PER_MS, collect_pfc, collect_s1_samples, collect_tasks, trace_rows
from workloads import REAL_SCENARIOS
from workloads.download_traces import SOURCES, sha256
from workloads.trace_loader import verified_sources


def same_files(left, right, paths):
    return all((right / path).is_file() and sha256(left / path) == sha256(right / path)
               for path in paths)


def validate_runtime_dag(run):
    config = json.loads((run / "run.json").read_text())
    tasks, _ = collect_tasks(run, config["stop_ms"] * PS_PER_MS)
    by_id = {task[0]: task for task in tasks}
    by_phase = defaultdict(list)
    offered = list(read_csv(run / "traffic.csv"))
    if len(by_id) != len(offered) or any(task[11] is None for task in tasks):
        return False
    for row in offered:
        by_phase[row["phaseId"]].append(by_id[int(row["taskId"])][10])
    for row in offered:
        task = by_id[int(row["taskId"])]
        delay = int(row["delay"][:-2]) / 1000
        ready = max((max(by_phase[phase]) for phase in row["dependOnPhases"].split()), default=0)
        if task[9] + 1e-8 < ready + delay:
            return False
        if row["opType"] == "COMPUTE" and abs(task[11] - int(row["dataSize(Byte)"]) / 1000) > 1e-8:
            return False
    return True


def validate_hp_only(run, result):
    config = json.loads((run / "run.json").read_text())
    stop = config["stop_ms"] * PS_PER_MS
    pfc = sum(actual_pause_frames(row) for row in
              collect_pfc(run, stop, "exited", collect_s1_samples(run, stop))
              if row[2] == "all" and row[3] == "PFC_DYNAMIC")
    credit_blocks = 0
    names = {int(row["nodeId"]): row["name"] for row in read_csv(run / "node_labels.csv")}
    for path in (run / "runlog").glob("CbfcTrace_node_*_port_*.csv"):
        node = int(re.search(r"node_(\d+)", path.name)[1])
        if names[node].endswith("RNIC"):
            credit_blocks += sum(row["action"] == "BLOCK" for row in trace_rows(path))
    roles = {row["role"] for row in read_csv(run / "flow_labels.csv")}
    return {"pfc_frames_all_ports": pfc, "rnic_cbfc_blocks": credit_blocks,
            "pass": (config.get("workload_mode") == "real_trace" and pfc == credit_blocks == 0
                     and roles.isdisjoint({"LP", "local"}) and result["hp_tasks"] > 0
                     and result["incomplete_tasks"] == result["runtime_drops"]
                     == result["repeated_tp_receives"] == 0)}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("runs", "controls", "repeat", "trace-directory", "output"):
        parser.add_argument("--" + name, required=True, type=Path)
    args = parser.parse_args()
    sources = verified_sources(args.trace_directory.resolve(), SOURCES)
    inputs = (*HEADERS, "case.json", "network_attribute.txt", "trace_audit.json")
    report = {}
    for scenario in REAL_SCENARIOS:
        for baseline in BASELINES:
            path = Path(scenario, "gen5_400g", baseline, "seed-1")
            run = args.runs / path
            result, _ = summarize(run)
            audit = json.loads((run / "trace_audit.json").read_text())
            repeat = args.repeat / path
            traces = {file.relative_to(run) for pattern in ("TaskTrace*", "CbfcTrace*")
                      for file in (run / "runlog").glob(pattern)}
            repeated_traces = {file.relative_to(repeat) for pattern in ("TaskTrace*", "CbfcTrace*")
                               for file in (repeat / "runlog").glob(pattern)}
            report[str(path)] = {
                "schema_dag": audit["schema_and_dag_valid"] and validate_runtime_dag(run),
                "domain_lanes": audit["domain_lanes_valid"],
                "trace_audit": (set(audit["source_files"]) == set(SOURCES)
                                and audit["source_files"] == sources and bool(audit["used_traces"])),
                "hp_only": validate_hp_only(args.controls / path, summarize(args.controls / path)[0]),
                "zero_drops_and_complete": result["runtime_drops"] == result["incomplete_tasks"]
                == result["repeated_tp_receives"] == 0,
                "deterministic": (bool(traces) and traces == repeated_traces
                                  and same_files(run, repeat, (*inputs, *sorted(traces)))
                                  and result == summarize(repeat)[0]),
            }
    args.output.write_text(json.dumps(report, indent=2) + "\n")
    return int(any(not all(value["pass"] if field == "hp_only" else value
                           for field, value in gates.items()) for gates in report.values()))


if __name__ == "__main__":
    raise SystemExit(main())
