#!/usr/bin/env python3
"""Build and execute paired Nexus ablations with native case inputs."""
import argparse
import hashlib
import json
import os
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import re
import subprocess
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from generate_scenarios import Scenario, network_attributes, runtime_defaults

BLOCKS = {
    1: ("NexusLoop1Controller::TriggerMode", ["RTT_ONLY", "VOQ_ONLY", "GLOBAL_CREDIT_OR", "DUAL_GATE"]),
    2: ("NexusLoop1Controller::EnableRttFloor", ["false", "true"]),
    3: ("NexusLoop1Controller::EnableProbeEpochLock", ["false", "true"]),
    4: ("NexusLoop1Controller::EnableCreditRebound", ["false", "true"]),
    5: ("NexusLoop2DirectCnp::EnableDirectCnp", ["false", "true"]),
    6: ("NexusVoqBank::EnableDynamicThreshold", ["false", "true"]),
    7: ("NexusLoop2DirectCnp::EnableSharedHopLinkage", ["false", "true"]),
    8: ("NexusLoop2DirectCnp::EnableHpCritGuard", ["false", "true"]),
    10: ("NexusLocalPacer::SplitMode", ["NO_SPLIT", "FIXED_CHUNK", "ADAPTIVE"]),
}

COMMON = {
    "Switch::NexusRnicQueuePolicy": "NEXUS_V2",
    "SwitchDcqcn::NetworkOnly": "true",
    "SwitchDcqcn::HostCcProbability": "0",
    "Port::CbfcRetCellGrainControlPacket": "1",
    "Port::CbfcCtrlCrdRtrThldCell": "8",
    "QueueManager::AlphaShift": "0",
    "QueueManager::HeadroomPerPortBytes": "262144",
    "Port::PfcUpThld": "262144",
    "Port::PfcLowThld": "131072",
    "Port::FlowControlSampleInterval": "1000ns",
    "NexusVoqBank::TotalBufferBytes": "262144",
    "NexusVoqBank::GuardBufferBytes": "32768",
    "NexusVoqBank::DtAlpha": "1",
    "NexusLoop2DirectCnp::DirectCnpMinInterval": "50us",
    "NexusLoop2DirectCnp::EnableSharedHopLinkage": "false",
    "NexusLoop1Controller::EnableCreditRebound": "false",
    "NexusHostController::EnableHostYield": "false",
    "NexusHostController::YieldHoldTime": "150us",
    "NexusProbeEngine::MaxTagsPerDomain": "4",
    "NexusProbeEngine::ProbeIntervalBytes": "8192",
    "UB_NEXUS_COMPACT_TRACE": "true",
    "UB_RECORD_PKT_TRACE": "true",
    "TransportChannel::EnableRetrans": "false",
    "UB_QUEUE_TRACE_ENABLE": "true",
    "UB_QUEUE_SAMPLE_INTERVAL_NS": "1000",
    "UB_CONGESTION_CONTROL_TRACE_ENABLE": "true",
    "UB_PORT_TRACE_ENABLE": "false",
}

def matrix(group):
    if group == 9:
        for share in (0, 20, 40, 60, 80):
            for variant in ("never-yield", "always-yield", "causal"):
                yield f"local-{share}", variant, {"share": share}, {
                    "NexusHostController::EnableHostYield": str(variant != "never-yield").lower(),
                    "NexusHostController::EnableCausalAttribution": str(variant != "always-yield").lower(),
                }
        return
    points = {
        1: [(f"healthy-{rate}GBps", {"healthy_gb_s": rate}) for rate in (5, 8)],
        2: [(mode, {"pollution": mode}) for mode in ("PERIODIC_BURST", "CONSTANT", "D2H_LOAD_COUPLED")],
        6: [("burst-8", {"incast": 8}), ("burst-16", {"incast": 16})],
        8: [(f"load-{load}", {"load": load}) for load in (100, 125, 150, 200)],
        10: [(f"{size}KiB-{load}", {"size": size, "load": load})
             for size in (256, 1024, 4096, 16384) for load in ("low", "high")],
    }
    key, modes = BLOCKS[group]
    for point, setup in points.get(group, [("main", {})]):
        for mode in modes:
            yield point, mode, setup, {key: mode}


def scenario(group, setup):
    case = Scenario("gen5_400g", "single_vc0")
    case.rates.update(credit_cells=144, dram=64, slow=64, shared=126, probe_gpu=192)
    cfg = dict(COMMON)
    # Keep packet-level enqueue paths and PFC identical for each pair.
    tor = case.node("ToR")
    nic = case.node("RNIC")
    pcie = case.node("PCIe_Switch")
    case.link(tor, nic, "network", 150)
    case.link(nic, pcie, "pcie", 50)
    if group in (4, 7):
        iio = case.node("RC_IIO")
        case.link(pcie, iio, "shared", 65)
    else:
        iio = pcie

    destinations = {}
    for name, switch, link in (
        ("GPU_0", pcie, "slow" if group in (4, 6) else "probe_gpu" if group == 2 else "pcie"),
        ("GPU_1", pcie, "slow" if group == 6 else "pcie"),
        ("DRAM_0", iio, "dram"),
        ("DRAM_1", iio, "dram"),
    ):
        case.node(name, "DEVICE")
        case.link(switch, name, link, 50)
        destinations[name] = len(case.ports) - 1
    # The topology assigns domain IDs in BFS order and visits ports in insertion order.
    domains = {name: i for i, name in enumerate(destinations)}
    sender_count = setup.get("incast", 4) if group == 6 else 4
    for sender in range(sender_count):
        name = case.node(f"Sender_{sender}", "DEVICE")
        case.link(name, tor, "network", 150)
    case.fc = [(*row[:2], "PFC", "") if row[2] == "PFC_DYNAMIC" else row for row in case.fc]

    def net(src, dst, role, label, start, end, gap, kib, count=1):
        for i in range(count):
            case.train(f"Sender_{src+i}", dst, role, label, range(start, end, gap), kib,
                       victim=label in ("healthy", "hp"))

    def local(start, end, gap, kib, dst="DRAM_0"):
        case.train("GPU_1", dst, "local", "local", range(start, end, gap), kib)

    start, end = 100, 650
    target = "DRAM_0"
    if group == 1:
        cfg.update({"NexusProbeEngine::ReversePollutionMode": "CONSTANT",
                    "NexusLoop1Controller::EnableRttFloor": "false"})
        net(0, "GPU_0", "LP", "healthy", 20, end, 8, 39 if setup["healthy_gb_s"] == 5 else 63)
        net(1, target, "LP", "aggressor", start, end, 8, 128)
    elif group == 2:
        cfg.update({"NexusProbeEngine::ReversePollutionMode": setup["pollution"],
                    "NexusLoop1Controller::TriggerMode": "RTT_ONLY"})
        end = 1400
        target = "GPU_0"
        net(0, target, "HP", "healthy", 20, end, 4, 32)
        net(1, target, "HP", "forward", 1120, 1160, 8, 192, 3)
        if setup["pollution"] == "D2H_LOAD_COUPLED":
            case.train("GPU_0", "DRAM_1", "local", "reverse", range(20, 1000, 8), 64)
        start = 1120
    elif group == 3:
        cfg["NexusLoop2DirectCnp::EnableDirectCnp"] = "false"
        net(0, target, "HP", "hp", 20, end, 8, 32)
        net(1, target, "LP", "aggressor", start, end, 16, 96)
    elif group == 4:
        cfg.update({"NexusLoop1Controller::EnableRttFloor": "false",
                    "NexusLoop1Controller::RttDeltaThreshold": "250ns"})
        net(0, "GPU_0", "HP", "healthy", 20, end, 8, 16)
        net(1, target, "LP", "aggressor", start, 500, 40, 192, 2)
        net(3, "GPU_0", "LP", "co-burst", start, 500, 40, 192)
        # The GPU has the larger sustained service rate despite the synchronous burst.
        for i, link in enumerate(case.links):
            if {link[0], link[2]} == {case.nodes[pcie][0], case.nodes["GPU_0"][0]}:
                case.links[i] = (*link[:4], "126Gbps", link[5])
    elif group == 5:
        net(0, "GPU_0", "HP", "healthy", 20, end, 8, 32)
        net(1, target, "LP", "aggressor", start, end, 10, 128, 2)
    elif group == 6:
        cfg.update({"NexusVoqBank::TotalBufferBytes": "2097152",
                    "NexusVoqBank::GuardBufferBytes": "262144", "NexusVoqBank::DtAlpha": "2",
                    "Port::PfcUpThld": "1048576", "Port::PfcLowThld": "786432"})
        net(0, target, "LP", "incast", start, start+1, 1, 72, setup["incast"])
        net(0, "GPU_0", "HP", "hp", 20, end, 10, 32)
        for i, dst in enumerate(destinations):
            net(i, dst, "LP", f"stage-{dst}", 250+i*70, end, 12, 144)
    elif group == 7:
        # Both DRAM domains must be able to saturate the shared 126 Gb/s link.
        for i, link in enumerate(case.links):
            if link[2] in (destinations["DRAM_0"], destinations["DRAM_1"]):
                case.links[i] = (*link[:4], "192Gbps", link[5])
        net(0, target, "HP", "hp", 20, end, 8, 96)
        net(1, "DRAM_1", "LP", "aggressor", start, end, 8, 96)
        net(2, "GPU_0", "LP", "healthy", 20, end, 8, 32)
    elif group == 8:
        # Two senders share the target load over each 16 us release period.
        net(0, target, "HP", "hp", start, end, 16,
            round(64e9 * 16e-6 / 8 / 1024 / 2 * setup["load"] / 100), 2)
    elif group == 9:
        cfg.update({"NexusLoop2DirectCnp::EnableHpCritGuard": "false",
                    "NexusLocalPacer::SplitMode": "NO_SPLIT"})
        share = setup["share"] / 100
        total = 96
        if share:
            local(start, end, 16, round(total*share*16/8/1.024))
        net(0, target, "HP", "hp", 20, end, 16, round(total*(1-share)*16/8/1.024))
    elif group == 10:
        cfg.update({"NexusHostController::EnableHostYield": "true",
                    "NexusLoop2DirectCnp::EnableHpCritGuard": "false",
                    "NexusLocalPacer::EnableAdaptiveSplit": "true",
                    "NexusLocalPacer::FixedChunkBytes": "262144"})
        end = 1700
        size = setup["size"]
        # Use a small-copy primer to establish a cap before the test copies.
        local(35, 350, 6, 32)
        pulse = max(100, round(size*1024*8 / 48_000))
        local(350, end, pulse, size)
        net(0, target, "HP", "hp", 20, end, 8, 16 if setup["load"] == "low" else 80)
    return case, cfg, dict(start_us=start, end_us=end, domains=domains,
                           target=target, rnic=case.nodes[nic][0],
                           tor=case.nodes[tor][0], tor_port=0,
                           shared_node=case.nodes[pcie][0],
                           shared_port=case.ports[case.nodes[pcie][0]].index(case.nodes[iio][0])
                           if iio != pcie else None)


def assign_attributes(catalog, cfg):
    defaults, globals_ = (dict(data) for data in catalog)
    for name, value in cfg.items():
        key = name if name.startswith("UB_") else f"ns3::Ub{name}"
        entries = globals_ if key.startswith("UB_") else defaults
        if key not in entries:
            raise ValueError(f"Unsupported runtime key {key}")
        entries[key] = value
    return defaults, globals_


def make_case(path, catalog, group, point, variant, setup, delta):
    case, cfg, info = scenario(group, setup)
    overrides = {**cfg, **delta}
    entries = assign_attributes(catalog, overrides)
    case.write(path, f"mb{group:02}", "gen5_400g", catalog)
    # Base generator supplies a complete catalog and its own overrides.
    # Restore the experiment-specific values after applying those overrides.
    full = network_attributes(catalog, 400)
    resolved = {**entries[0], **entries[1]}
    keys = {key if key.startswith("UB_") else f"ns3::Ub{key}" for key in overrides}
    lines = []
    for line in full.splitlines():
        kind, key, _ = line.split(" ", 2)
        lines.append(f'{kind} {key} "{resolved[key]}"' if key in keys else line)
    (path / "network_attribute.txt").write_text("\n".join(lines) + "\n")
    metadata = dict(group=group, point=point, variant=variant, setup=setup,
                    delta=delta, stop_ms={7: 40, 10: 20}.get(group, 10), **info)
    (path / "micro.json").write_text(json.dumps(metadata, indent=2) + "\n")
    return metadata


def run_case(simulator, digest, path, metadata):
    command = [str(simulator), f"--case-path={path}", f"--stop-ms={metadata['stop_ms']}",
               "--rng-run=17", "--test=true"]
    start = time.monotonic()
    status = None
    with (path / "simulator.log").open("w") as log:
        try:
            status = subprocess.run(command, cwd=path, stdout=log, stderr=subprocess.STDOUT,
                                    timeout=240, env={**os.environ, "PYTHONUNBUFFERED": "1"}).returncode
        except subprocess.TimeoutExpired:
            pass
    log_text = (path / "simulator.log").read_text()
    matches = re.findall(r"Runtime packet drops: (\d+)", log_text)
    record = dict(command=command, binary_sha256=digest, returncode=status,
                  wall_seconds=round(time.monotonic()-start, 3),
                  drops=int(matches[-1]) if matches else None,
                  completed=" : PASSED" in log_text,
                  deadlock_messages=log_text.lower().count("potential deadlock"))
    (path / "run.json").write_text(json.dumps(record, indent=2) + "\n")
    print(path.relative_to(path.parents[2]), record["returncode"], record["drops"], flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--simulator", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--groups", type=int, choices=range(1, 11), nargs="+", default=range(1, 11))
    parser.add_argument("--jobs", type=int, choices=range(1, 7), default=6)
    parser.add_argument("--point", help="Run only this design point for a canary")
    parser.add_argument("--variant", help="Run only this variant for a canary")
    args = parser.parse_args()
    simulator = args.simulator.resolve()
    catalog = runtime_defaults(simulator)
    digest = hashlib.sha256(simulator.read_bytes()).hexdigest()
    paths = []
    for group in args.groups:
        for point, variant, setup, delta in matrix(group):
            if args.point not in (None, point) or args.variant not in (None, variant):
                continue
            path = args.output.resolve() / f"mb{group:02}" / point / variant
            data = make_case(path, catalog, group, point, variant, setup, delta)
            paths.append((path, data))
    with ThreadPoolExecutor(max_workers=args.jobs) as pool:
        list(pool.map(lambda item: run_case(simulator, digest, *item), paths))


if __name__ == "__main__":
    main()
