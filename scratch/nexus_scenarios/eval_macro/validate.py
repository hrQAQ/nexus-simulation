#!/usr/bin/env python3
"""Audit matched simulation inputs and identify every acceptance failure."""
import argparse
import hashlib
import json
import sys
from collections import Counter, defaultdict
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from scenarios import BASELINES, matrix
from generate_scenarios import read_csv
from report import read, num, write
from validate_real_workloads import validate_runtime_dag


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runs", type=Path, required=True)
    parser.add_argument("--results", type=Path, required=True)
    args = parser.parse_args()
    data = {row["run_id"]: row for row in read(args.results / "macro_summary.csv")}
    expected = {row["run_id"]: row for row in matrix()}
    if set(data) != set(expected):
        raise ValueError("Result and planned run IDs differ")
    matched = defaultdict(set)
    ledger = []
    error_counts = Counter()
    for run_id, item in expected.items():
        case = args.runs / run_id
        settings = case / "network_attribute.txt"
        result = data[run_id]
        record = dict(run_id=run_id, status=result["status"], gate=result["acceptance"])
        if settings.is_file():
            traffic = digest(case / "traffic.csv")
            topology = digest(case / "topology.csv")
            matched[item["experiment"], item["variant"], item["workload"], item["rng_run"]].add(
                (traffic, topology, digest(case / "flow_labels.csv")))
            attributes = settings.read_text()
            policy = BASELINES[item["baseline"]][1]
            policy_valid = f'ns3::UbSwitch::NexusRnicQueuePolicy "{policy}"' in attributes
            mode_valid = 'global UB_NEXUS_COMPACT_TRACE "true"' in attributes
            roles = Counter(row["role"] for row in read_csv(case / "flow_labels.csv"))
            config = json.loads((case / "case.json").read_text())
            no_dram_valid = item["experiment"] != "e3" or "DRAM" not in (case / "node_labels.csv").read_text()
            record.update(traffic_sha256=traffic, topology_sha256=topology,
                          attributes_sha256=digest(settings), compact_trace=mode_valid,
                          profile=config["profile"], load_us=config["load_end_us"],
                          rng_valid=result.get("rng_run") == str(item["rng_run"]),
                          exact_rnic_policy=policy_valid, no_dram_if_e3=no_dram_valid,
                          hp_tasks=roles["HP"], lp_tasks=roles["LP"], local_tasks=roles["local"])
            if not all(record[k] for k in ("rng_valid", "exact_rnic_policy", "compact_trace", "no_dram_if_e3")):
                error_counts["configuration"] += 1
            if config.get("workload_mode") == "real_trace" and result["status"] == "exited":
                audit = json.loads((case / "trace_audit.json").read_text())
                record["trace_audit_sha256"] = digest(case / "trace_audit.json")
                record["dag_schema_valid"] = audit["schema_and_dag_valid"] and audit["domain_lanes_valid"]
                if num(result, "incomplete_tasks") == 0:
                    record["runtime_dag_valid"] = validate_runtime_dag(case)
                    if not record["runtime_dag_valid"]:
                        error_counts["runtime_dag"] += 1
        if result["acceptance"] != "pass":
            error_counts["quality_gate"] += 1
        ledger.append(record)
    mismatched = ["/".join(map(str, match)) for match, inputs in matched.items() if len(inputs) != 1]
    if mismatched:
        error_counts["unmatched_inputs"] = len(mismatched)
    write(args.results / "case_validation.csv", ledger)
    summary = dict(
        planned=len(expected), recorded=len(data), by_experiment=dict(Counter(r["experiment"] for r in data.values())),
        status_counts=dict(Counter(r["status"] for r in data.values())),
        gate_failures=dict(error_counts), unmatched_input_groups=mismatched,
        quality_failed_runs=[r["run_id"] for r in data.values() if r["acceptance"] != "pass"],
        runtime_drop_packets=sum(int(num(r, "runtime_drops") or 0) for r in data.values()),
        repeated_tp_receives=sum(int(num(r, "repeated_tp_receives") or 0) for r in data.values()),
    )
    (args.results / "validation.json").write_text(json.dumps(summary, indent=2) + "\n")
    print(json.dumps(summary, indent=2))
    return int(bool(error_counts))


if __name__ == "__main__":
    raise SystemExit(main())
