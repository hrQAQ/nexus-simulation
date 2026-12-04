#!/usr/bin/env python3
"""Summarize task goodput, FCT, PFC and optional VC0 trace samples."""
import argparse
import csv
import gzip
import json
import math
import re
import subprocess
import sys
from collections import defaultdict
from contextlib import ExitStack
from pathlib import Path
from statistics import mean

from generate_scenarios import read_csv

PS_PER_US = 1_000_000
PS_PER_MS = 1_000_000_000
RUN_FIELDS = "run_id,scenario,profile,vc_mode,fc_model,rng_run,status,observation_ms"
TASK_FIELDS = RUN_FIELDS + ",task_id,flow_id,role,victim,workload,src_node,dst_node,priority,payload_bytes,start_us,finish_us,fct_us,task_goodput_gbps"
FLOW_FIELDS = RUN_FIELDS + ",flow_id,role,victim,workload,src_node,dst_node,priority,offered_tasks,started_tasks,completed_tasks,completed_payload_bytes,window_goodput_gbps,fct_mean_us,fct_p95_us,fct_p99_us"
PFC_FIELDS = RUN_FIELDS + ",node_id,port_id,priority,configured_fc_type,tx_pause_events,estimated_tx_pause_frames,paused_us,pause_fraction,estimated_pause_kpps,sampled_tx_pause_frames,sampled_pause_kpps"
CREDIT_FIELDS = RUN_FIELDS + ",node_id,port_id,time_us,available_credit_bytes,source"
TRACE_SUFFIX = re.compile(r"\.csv(?:\.gz)?$")


def trace_paths(runlog, prefix):
    candidates = {}
    for path in sorted(runlog.glob(f"{prefix}_node_*.csv*")):
        if TRACE_SUFFIX.search(path.name):
            candidates.setdefault(TRACE_SUFFIX.sub("", path.name), path)
    return candidates


def trace_rows(path):
    open_trace = gzip.open if path.suffix == ".gz" else open
    with open_trace(path, "rt", encoding="utf-8", newline="") as stream:
        yield from csv.DictReader(stream)


def port_from_name(stem):
    match = re.search(r"_node_(\d+)_port_(\d+)$", stem)
    if match is None:
        raise ValueError(f"Unexpected port trace name: {stem}")
    return tuple(map(int, match.groups()))


def percentile(values, pct):
    if not values:
        return None
    values = sorted(values)
    index = (len(values) - 1) * pct / 100
    lower = math.floor(index)
    upper = math.ceil(index)
    return values[lower] + (index - lower) * (values[upper] - values[lower])


def collect_tasks(case, window):
    events = defaultdict(dict)
    recognized = {
        "WQE Starts": "start", "WQE Completes": "finish",
        "MEM Task Starts": "start", "MEM Task Completes": "finish",
        "COMPUTE Task Starts": "start", "COMPUTE Task Completes": "finish",
    }
    for stem, path in trace_paths(case / "runlog", "TaskTrace").items():
        node = int(stem.rsplit("_", 1)[1])
        for row in trace_rows(path):
            event = recognized.get(row["event"])
            if event and int(row["time_ps"]) <= window:
                # Use the first start and last finish if a trace repeats an event.
                key = (node, int(row["task_id"]))
                stamp = int(row["time_ps"])
                reducer = min if event == "start" else max
                events[key][event] = reducer(stamp, events[key].get(event, stamp))

    labels = {int(row["taskId"]): row for row in read_csv(case / "flow_labels.csv")}
    flows = defaultdict(list)
    tasks = []
    for row in read_csv(case / "traffic.csv"):
        task_id, src, dst = (int(row[key]) for key in ("taskId", "sourceNode", "destNode"))
        payload = int(row["dataSize(Byte)"])
        label = labels[task_id]
        event = events.get((src, task_id), {})
        start, finish = event.get("start"), event.get("finish")
        duration = finish - start if start is not None and finish is not None else None
        if duration is not None and duration < 0:
            raise ValueError(f"Task {task_id} has a completion before its start")
        flow = (label["flowId"], label["role"], int(label["victim"]), label["workload"],
                src, dst, int(row["priority"]))
        if row["opType"] != "COMPUTE":
            flows[flow].append((start, duration, payload))
        tasks.append((task_id, *flow, payload, start / PS_PER_US if start is not None else None,
                      finish / PS_PER_US if finish is not None else None,
                      duration / PS_PER_US if duration is not None else None,
                      8000 * payload / duration if duration and row["opType"] != "COMPUTE" else None))

    summaries = []
    for flow, items in sorted(flows.items()):
        durations = [duration / PS_PER_US for _, duration, _ in items if duration is not None]
        completed_bytes = sum(payload for _, duration, payload in items if duration is not None)
        summaries.append((*flow, len(items), sum(start is not None for start, _, _ in items),
                          len(durations), completed_bytes, 8000 * completed_bytes / window,
                          mean(durations) if durations else None,
                          percentile(durations, 95), percentile(durations, 99)))
    return tasks, summaries


def collect_s1_samples(case, window):
    return {
        port_from_name(stem): (path.name, [row for row in trace_rows(path)
                                          if 0 <= int(row["time_ps"]) <= window])
        for stem, path in trace_paths(case / "runlog", "FlowControlSample").items()
    }


def collect_pfc(case, window, status, s1_samples):
    events = defaultdict(list)
    for stem, path in trace_paths(case / "runlog", "PfcTrace").items():
        for row in trace_rows(path):
            if row["event"] == "PFC" and row["action"] in ("PAUSE", "RESUME"):
                stamp = int(row["time_ps"])
                if 0 <= stamp < window:
                    events[port_from_name(stem)].append((stamp, int(row["priority"]), row["action"]))

    trace_enabled = 'global UB_FLOW_CONTROL_TRACE_ENABLE "true"' in (
        case / "network_attribute.txt"
    ).read_text(encoding="utf-8")
    for policy in read_csv(case / "port_fc.csv"):
        port = int(policy["nodeId"]), int(policy["portId"])
        fc_type = policy["fcType"]
        if not trace_enabled or status not in ("exited", "manual"):
            yield (*port, "all", fc_type, None, None, None, None, None, None, None)
            continue
        paused = {}
        overlap_start = 0
        any_duration = 0
        priority_duration = defaultdict(int)
        pause_events = defaultdict(int)
        pause_times = set()
        for stamp, priority, action in sorted(events.get(port, []), key=lambda row: row[0]):
            if action == "PAUSE":
                pause_events[priority] += 1
                pause_times.add(stamp)
                if not paused:
                    overlap_start = stamp
                paused.setdefault(priority, stamp)
            elif priority in paused:
                priority_duration[priority] += stamp - paused.pop(priority)
                if not paused:
                    any_duration += stamp - overlap_start
        if paused:
            any_duration += window - overlap_start
            for priority, stamp in paused.items():
                priority_duration[priority] += window - stamp

        sampled = max((int(row["tx_pfc_pause_frames"])
                       for row in s1_samples.get(port, ("", []))[1]), default=None)
        yield (*port, "all", fc_type, sum(pause_events.values()), len(pause_times),
               any_duration / PS_PER_US, any_duration / window, len(pause_times) * PS_PER_MS / window,
               sampled, sampled * PS_PER_MS / window if sampled is not None else None)
        for priority, count in sorted(pause_events.items()):
            duration = priority_duration[priority]
            yield (*port, priority, fc_type, count, count,
                   duration / PS_PER_US, duration / window, count * PS_PER_MS / window, None, None)


def collect_credit(case, window, s1_samples):
    # Prefer a dedicated S1 export over generic CBFC traces for the same port.
    ports = {}
    for prefix in ("Vc0CreditTrace", "CbfcTrace"):
        for stem, path in trace_paths(case / "runlog", prefix).items():
            ports.setdefault(port_from_name(stem), path)
    config = (case / "network_attribute.txt").read_text(encoding="utf-8")
    cell_config = dict(re.findall(r'^default ns3::UbPort::(CbfcFlitLenByte|CbfcFlitsPerCell) "(\d+)"$',
                                  config, re.MULTILINE))
    for port, (source, rows) in sorted(s1_samples.items()):
        if port in ports and ports[port].name.startswith("Vc0CreditTrace"):
            continue
        credit_rows = [row for row in rows if int(row["vc0_init_cells"]) > 0]
        if credit_rows:
            cell_bytes = int(cell_config["CbfcFlitLenByte"]) * int(cell_config["CbfcFlitsPerCell"])
            for row in credit_rows:
                yield (*port, int(row["time_ps"]) / PS_PER_US,
                       int(row["vc0_free_cells"]) * cell_bytes, source)
            ports.pop(port, None)
    for port, path in sorted(ports.items()):
        for row in trace_rows(path):
            if row.get("vl", "0") != "0":
                continue
            value = row.get("available_credit_bytes") or row.get("remaining_credit_bytes")
            if not value and row.get("remaining_credit_cells") and row.get("credit_cell_bytes"):
                value = int(row["remaining_credit_cells"]) * int(row["credit_cell_bytes"])
            if value is not None and value != "":
                stamp = int(row["time_ps"])
                if 0 <= stamp <= window:
                    yield (*port, stamp / PS_PER_US, int(value), path.name)


def upstream_analysis(parser, case):
    status = subprocess.run([sys.executable, str(parser), str(case)], cwd=case, check=False)
    expected = case / "output" / "task_statistics.csv"
    if status.returncode or not expected.is_file():
        raise RuntimeError(f"Upstream parser failed for {case}; missing or invalid {expected}")
    if trace_paths(case / "runlog", "PortTrace") and not (case / "output" / "throughput.csv").is_file():
        raise RuntimeError(f"Upstream parser produced no port throughput for {case}")


def case_dirs(paths):
    found = set()
    for path in paths:
        if (path / "run.json").is_file() or (path / "case.json").is_file():
            found.add(path.resolve())
        else:
            found.update(meta.parent.resolve() for meta in path.rglob("run.json"))
    return sorted(found)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("runs", type=Path, nargs="+", help="Run directories or batch roots")
    parser.add_argument("--output", type=Path, required=True, help="New metrics directory")
    parser.add_argument("--stop-ms", type=float, help="Observation window for manual runs without run.json")
    parser.add_argument("--upstream-parser", type=Path,
                        help="Also run ns-3-ub-tools/trace_analysis/parse_trace.py for native reports")
    args = parser.parse_args()
    cases = case_dirs(args.runs)
    if not cases:
        parser.error("No runs found")
    prepared = []
    seen = set()
    for case in cases:
        meta_file = case / "run.json"
        meta = json.loads((meta_file if meta_file.exists() else case / "case.json")
                          .read_text(encoding="utf-8"))
        run_id = meta.get("run_id", str(case))
        window = meta.get("stop_ms", args.stop_ms)
        if window is None or not math.isfinite(window) or window <= 0:
            parser.error(f"Positive observation window required for {case}")
        if run_id in seen:
            parser.error(f"Duplicate run ID: {run_id}")
        seen.add(run_id)
        descriptor = (run_id, meta["scenario"], meta["profile"], meta["vc_mode"],
                      meta.get("fc_model", "unknown"), meta.get("rng_run"),
                      meta.get("status", "manual"), window)
        prepared.append((case, descriptor, round(window * PS_PER_MS)))

    args.output.mkdir(parents=True, exist_ok=False)
    output_tables = (
        ("runs.csv", RUN_FIELDS), ("tasks.csv", TASK_FIELDS), ("flows.csv", FLOW_FIELDS),
        ("pfc.csv", PFC_FIELDS), ("vc0_credit.csv", CREDIT_FIELDS),
    )
    with ExitStack() as stack:
        writers = []
        for filename, fields in output_tables:
            stream = stack.enter_context((args.output / filename).open("w", encoding="utf-8", newline=""))
            writer = csv.writer(stream, lineterminator="\n")
            writer.writerow(fields.split(","))
            writers.append(writer)
        for case, descriptor, window in prepared:
            tasks, flows = collect_tasks(case, window)
            s1_samples = collect_s1_samples(case, window)
            pfc = collect_pfc(case, window, descriptor[-2], s1_samples)
            credit = collect_credit(case, window, s1_samples)
            for writer, rows in zip(writers, ([()], tasks, flows, pfc, credit)):
                writer.writerows((*descriptor, *row) for row in rows)
            if args.upstream_parser and (case / "runlog").is_dir():
                upstream_analysis(args.upstream_parser.resolve(strict=True), case)


if __name__ == "__main__":
    main()
