#!/usr/bin/env python3
"""Validate emitted case files and exercise native-shaped traces through plotting."""
import argparse
import csv
import gzip
import json
import math
import re
import subprocess
import sys
import tempfile
from collections import Counter
from pathlib import Path

from generate_scenarios import (HEADERS, PROFILES, ROOT, SCENARIOS, VC_MODES,
                                build_scenario, read_csv, runtime_defaults, write_csv)


def require(condition, message):
    if not condition:
        raise ValueError(message)


def unique(rows, fields):
    keys = [tuple(row[field] for field in fields) for row in rows]
    require(len(set(keys)) == len(keys), f"Duplicate {fields}")
    return set(keys)


def inspect_csv(case, filename):
    with (case / filename).open(encoding="utf-8", newline="") as stream:
        reader = csv.DictReader(stream)
        require(reader.fieldnames == HEADERS[filename].split(","), f"Wrong header in {filename}")
        rows = list(reader)
    require(rows and all(None not in row and None not in row.values() for row in rows),
            f"Empty or malformed {filename}")
    return rows


def validate(case, name, profile, mode):
    tables = {filename: inspect_csv(case, filename) for filename in HEADERS}
    nodes = tables["node.csv"]
    ids = [int(row["nodeId"]) for row in nodes]
    require(ids == list(range(len(nodes))), "Node IDs must be contiguous and in order")
    degrees = {int(row["nodeId"]): int(row["portNum"]) for row in nodes}
    devices = {int(row["nodeId"]) for row in nodes if row["nodeType"] == "DEVICE"}
    require(all(row["nodeType"] in ("DEVICE", "SWITCH") and
                re.fullmatch(r"\d+ns", row["allocationDelay"]) and
                re.fullmatch(r"\d+ns", row["forwardDelay"]) for row in nodes), "Bad node kind or delay")
    labels = tables["node_labels.csv"]
    unique(labels, ["nodeId"])
    unique(labels, ["name"])
    names = {int(row["nodeId"]): row["name"] for row in labels}
    require(set(names) == set(ids), "Node labels do not match node IDs")
    require(all(degrees[node] == 1 for node in devices), "End devices should be single port")

    peers = {}
    port_policies = {}
    for row in tables["topology.csv"]:
        a, ap, b, bp = (int(row[key]) for key in ("nodeId1", "portId1", "nodeId2", "portId2"))
        require(a != b and a in degrees and b in degrees, f"Invalid link: {row}")
        require(re.fullmatch(r"[1-9]\d*Gbps", row["bandwidth"]) and
                re.fullmatch(r"[1-9]\d*ns", row["delay"]), f"Invalid rate or delay: {row}")
        fabric = any(names[node].startswith(("ToR", "Leaf_", "Spine_")) for node in (a, b))
        if fabric:
            require(row["bandwidth"] == f"{PROFILES[profile]['network']}Gbps",
                    f"Incorrect fabric link rate: {row}")
        expected_fc = "PFC_DYNAMIC" if fabric else VC_MODES[mode]
        for endpoint, peer in (((a, ap), (b, bp)), ((b, bp), (a, ap))):
            node, port = endpoint
            require(0 <= port < degrees[node] and endpoint not in peers, f"Invalid port {endpoint}")
            peers[endpoint] = peer
            port_policies[endpoint] = expected_fc
    require(len(peers) == sum(degrees.values()), "Some declared ports are unconnected")

    fc = tables["port_fc.csv"]
    unique(fc, ["nodeId", "portId"])
    policies = {(int(row["nodeId"]), int(row["portId"])): row["fcType"] for row in fc}
    require(policies == port_policies, "Incorrect port FC type")
    baseline = json.loads((case / "case.json").read_text()).get("baseline")
    for row in fc:
        cells = PROFILES[profile]["credit_cells"]
        expected = ""
        if row["fcType"] == "CBFC_SINGLE_VC0":
            expected = str(cells)
        elif baseline == "b4" and row["fcType"] == "CBFC":
            expected = str(16 * cells)
        require(row["param"] == expected, f"Incorrect credit budget: {row}")
    routes = tables["routing_table.csv"]
    unique(routes, ["nodeId", "dstNodeId", "dstPortId"])
    route_map = {}
    for row in routes:
        src, dst, dst_port = (int(row[key]) for key in ("nodeId", "dstNodeId", "dstPortId"))
        ports, metrics = ([int(value) for value in row[key].split()] for key in ("outPorts", "metrics"))
        require(dst_port == 0 and ports and len(set(ports)) == len(ports) == len(metrics),
                f"Invalid route token list: {row}")
        require(all((src, port) in peers for port in ports), f"Unconnected route port: {row}")
        require(all(metric > 0 for metric in metrics), f"Invalid route metric: {row}")
        route_map[src, dst] = list(zip(ports, metrics))
    expected_routes = {(src, dst) for dst in devices for src in ids if src != dst}
    require(set(route_map) == expected_routes, "Missing or extra source/destination routes")

    # Induction on strictly decreasing hop count proves every ECMP branch terminates at dst.
    for (src, dst), ports in route_map.items():
        for port, distance in ports:
            next_node = peers[src, port][0]
            next_distances = [0] if next_node == dst else [m for _, m in route_map[next_node, dst]]
            require(all(distance == m + 1 for m in next_distances),
                    f"Loop, invalid metric, or dead end on route {src}:{port}->{dst}")

    tasks = tables["traffic.csv"]
    task_ids = unique(tasks, ["taskId"])
    flow_labels = tables["flow_labels.csv"]
    require(unique(flow_labels, ["taskId"]) == task_ids, "Missing or extra flow labels")
    flow_by_task = {row["taskId"]: row for row in flow_labels}
    for row in tasks:
        src, dst = int(row["sourceNode"]), int(row["destNode"])
        require(src in devices and dst in devices and (src, dst) in route_map and (dst, src) in route_map,
                f"Unreachable traffic endpoints: {row}")
        role = flow_by_task[row["taskId"]]["role"]
        require(role in ("HP", "LP", "victim", "local"), f"Unknown role: {role}")
        expected_op = "MEM_STORE" if role == "local" else "URMA_WRITE"
        require(row["opType"] == expected_op and 0 < int(row["dataSize(Byte)"]) < 2**32 and
                0 < int(row["priority"]) < 16 and re.fullmatch(r"\d+us", row["delay"]) and
                row["phaseId"] == "0" and not row["dependOnPhases"], f"Invalid traffic: {row}")
    if name == SCENARIOS[2]:
        require(all("DRAM" not in label for label in names.values()), "W3 contains a DRAM node")
    if name == SCENARIOS[3]:
        require(sum(label.startswith("Spine_") for label in names.values()) == 2 and
                sum(label.startswith("Leaf_") for label in names.values()) == 4 and
                sum(label.endswith("_RNIC") for label in names.values()) == 4 and
                sum(bool(re.fullmatch(r"Host_\d+", label)) for label in names.values()) == 12,
                "Cluster host or fabric count changed")
    counts = Counter(row["role"] for row in flow_labels)
    roles = "/".join(str(counts[role]) for role in ("HP", "LP", "local", "victim"))
    return (f"{name} | {profile} | {mode} | {len(nodes)} | {len(tables['topology.csv'])} | "
            f"{len(routes)} | {len(set(row['flowId'] for row in flow_labels))} | "
            f"{len(tasks)} | {roles} | {sum(row['fcType'] == 'PFC_DYNAMIC' for row in fc)} | "
            f"{sum(row['fcType'] != 'PFC_DYNAMIC' for row in fc)}")


def analyze_fixture(root, catalog):
    name, profile, mode = SCENARIOS[2], "gen4_200g", "single_vc0"
    case = root / "fixture"
    scenario = build_scenario(name, profile, mode, 2)
    scenario.write(case, name, profile, catalog)
    meta = json.loads((case / "case.json").read_text(encoding="utf-8"))
    meta.update(run_id="mock-w3", stop_ms=1, rng_run=1, status="exited", fc_model="s1-port-fc")
    (case / "run.json").write_text(json.dumps(meta), encoding="utf-8")
    runlog = case / "runlog"
    runlog.mkdir()
    node = scenario.traffic[0][1]
    with gzip.open(runlog / f"TaskTrace_node_{node}.csv.gz", "wt", newline="") as stream:
        writer = csv.writer(stream)
        writer.writerow(("time_ps", "event", "task_id", "jetty_num", "ta_ssn"))
        writer.writerows([(8_000_000, "WQE Starts", 0, 0, ""),
                          (12_000_000, "WQE Completes", 0, 0, ""),
                          (24_000_000, "WQE Starts", 1, 0, "")])
    write_csv(runlog / "PfcTrace_node_0_port_0.csv", "time_ps,event,action,priority,ingress_bytes",
              [(100_000_000, "PFC", "PAUSE", 1, 100),
               (100_000_000, "PFC", "PAUSE", 7, 100),
               (250_000_000, "PFC", "RESUME", 1, 0),
               (400_000_000, "PFC", "RESUME", 7, 0),
               (900_000_000, "PFC", "PAUSE", 7, 100)])
    write_csv(runlog / "Vc0CreditTrace_node_1_port_1.csv", "time_ps,remaining_credit_bytes",
              [(2_000_000, 640), (7_000_000, 0), (10_000_000, 640)])
    write_csv(runlog / "CbfcTrace_node_2_port_1.csv", "time_ps,vl,available_credit_bytes",
              [(500_000, 1, 320), (1_000_000, 0, 160)])
    sample_header = "time_ps,vc0_free_cells,vc0_init_cells,tx_pfc_pause_frames"
    write_csv(runlog / "FlowControlSample_node_0_port_0.csv", sample_header,
              [(110_000_000, 0, 0, 1), (990_000_000, 0, 0, 3)])
    write_csv(runlog / "FlowControlSample_node_3_port_0.csv", sample_header,
              [(1_000_000, 10, 128, 0), (2_000_000, 6, 128, 0)])
    metrics = root / "metrics"
    subprocess.run([sys.executable, str(ROOT / "parse_metrics.py"), str(case),
                    "--output", str(metrics)], check=True)
    flows = list(read_csv(metrics / "flows.csv"))
    active = next(row for row in flows if row["started_tasks"] == "2")
    require(active["completed_tasks"] == "1" and active["fct_mean_us"] == "4.0" and
            active["fct_p95_us"] == "4.0" and active["fct_p99_us"] == "4.0" and
            math.isclose(float(active["window_goodput_gbps"]), 0.262144), "Wrong goodput/FCT")
    pause = next(row for row in read_csv(metrics / "pfc.csv") if
                 (row["node_id"], row["port_id"], row["priority"]) == ("0", "0", "all"))
    require(pause["tx_pause_events"] == "3" and pause["estimated_tx_pause_frames"] == "2" and
            pause["paused_us"] == "400.0" and pause["pause_fraction"] == "0.4" and
            pause["estimated_pause_kpps"] == "2.0" and pause["sampled_tx_pause_frames"] == "3"
            and pause["sampled_pause_kpps"] == "3.0", "Wrong pause accounting")
    credits = list(read_csv(metrics / "vc0_credit.csv"))
    require([int(row["available_credit_bytes"]) for row in credits] == [1600, 960, 640, 0, 640, 160],
            "Wrong VC0 credit parsing")
    figures = root / "figures"
    subprocess.run([sys.executable, str(ROOT / "plot_figures.py"), str(metrics),
                    "--output", str(figures)], check=True)
    for name in ("throughput", "fct_cdf", "pfc_pause", "vc0_credit"):
        for suffix, signature in (("png", b"\x89PNG"), ("pdf", b"%PDF")):
            require((figures / f"{name}.{suffix}").read_bytes().startswith(signature),
                    f"Missing or invalid figure: {name}.{suffix}")
    print("Mock native-shaped trace metrics and 4 PNG/PDF plot pairs: PASS")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--simulator", type=Path, required=True)
    parser.add_argument("--cases", type=Path, help="Also check previously generated case files")
    args = parser.parse_args()
    catalog = runtime_defaults(args.simulator.resolve(strict=True))
    total = 0
    with tempfile.TemporaryDirectory(prefix="selftest-", dir=ROOT) as temporary:
        root = Path(temporary)
        for name in SCENARIOS:
            for profile in PROFILES:
                for mode in VC_MODES:
                    for senders in ((2, 3, 4) if name != SCENARIOS[3] else (3,)):
                        case = root / name / profile / mode / str(senders)
                        build_scenario(name, profile, mode, senders).write(case, name, profile, catalog)
                        line = validate(case, name, profile, mode)
                        if senders == 3 and profile == "gen4_200g" and mode == "single_vc0":
                            print(line)
                        total += 1
        print(f"Generated CSV and all route branches: PASS ({total} cases)")
        if args.cases:
            generated = sorted(args.cases.rglob("case.json"))
            require(generated, f"No generated cases at {args.cases}")
            for meta in generated:
                descriptor = json.loads(meta.read_text(encoding="utf-8"))
                validate(meta.parent, descriptor["scenario"], descriptor["profile"],
                         descriptor["vc_mode"])
            print(f"Existing generated cases: PASS ({len(generated)} cases)")
        analyze_fixture(root, catalog)


if __name__ == "__main__":
    main()
