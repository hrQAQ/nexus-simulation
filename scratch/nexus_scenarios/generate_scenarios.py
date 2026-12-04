#!/usr/bin/env python3
"""Generate ns-3-ub CSV cases and the Nexus port-level FC policy."""
import argparse
import csv
import json
import re
import subprocess
from collections import deque
from pathlib import Path

ROOT = Path(__file__).resolve().parent
REPO = ROOT.parents[1]
SCENARIOS = (
    "w1_agentic_rl_single_host",
    "w2_offload_storage_single_host",
    "w3_multi_gpu_shared_nic",
    "cluster_16node_leaf_spine",
)
# Modelled payload-link capacities in Gbps, not hardware calibration.
PROFILES = {
    "gen4_200g": dict(network=200, pcie=252, gpu_narrow=63, iio=252, upi=128, mc=96),
    "gen5_400g": dict(network=400, pcie=504, gpu_narrow=126, iio=504, upi=192, mc=192),
    "u250_gen3": dict(network=100, pcie=126, gpu_narrow=32, iio=126, upi=96, mc=48),
}
VC_MODES = {"single_vc0": "CBFC_SINGLE_VC0", "multi_vc": "CBFC"}
HEADERS = {
    "node.csv": "nodeId,nodeType,portNum,allocationDelay,forwardDelay",
    "topology.csv": "nodeId1,portId1,nodeId2,portId2,bandwidth,delay",
    "routing_table.csv": "nodeId,dstNodeId,dstPortId,outPorts,metrics",
    "traffic.csv": "taskId,sourceNode,destNode,dataSize(Byte),opType,priority,delay,phaseId,dependOnPhases",
    "port_fc.csv": "nodeId,portId,fcType,param",
    "node_labels.csv": "nodeId,name",
    "flow_labels.csv": "taskId,flowId,role,victim,workload",
}


def write_csv(path, header, rows):
    with path.open("w", encoding="utf-8", newline="") as stream:
        writer = csv.writer(stream, lineterminator="\n")
        writer.writerow(header.split(","))
        writer.writerows(rows)


def read_csv(path):
    with path.open(encoding="utf-8", newline="") as stream:
        yield from csv.DictReader(stream)


def runtime_defaults(simulator):
    """Resolve the full UB attribute/global snapshot via the runner metadata CLI."""
    def query(flag):
        return subprocess.check_output(
            [str(simulator), flag], cwd=REPO, text=True, timeout=30
        )

    def metadata(output, label):
        pattern = re.compile(
            rf"^{label}: ([^\n]+)\nDescription: [^\n]*\nDataType: [^\n]*\nDefault: ?([^\n]*)",
            re.MULTILINE,
        )
        return dict(pattern.findall(output))

    classes = sorted(set(re.findall(
        r"^\s*(ns3::(?:Ub\w+|TpConnectionManager))\s*$",
        query("--PrintTypeIds"), re.MULTILINE,
    )))
    defaults = {
        f"{type_id}::{name}": value
        for type_id in classes
        for name, value in metadata(query(f"--ClassName={type_id}"), "Attribute").items()
    }
    globals_ = metadata(query("--PrintUbGlobals"), "Global")
    if not defaults or not globals_:
        raise ValueError("Simulator did not return a UB runtime parameter catalog")
    return defaults, globals_


def network_attributes(catalog, network_rate):
    defaults, globals_ = (dict(entries) for entries in catalog)
    overrides = {
        "ns3::UbApp::EnableMultiPath": "false",
        "ns3::UbApp::RoutingType": "PER_FLOW_SHORTEST_PATHS",
        "ns3::UbSwitch::FlowControl": "CBFC",
        "ns3::UbPort::CbfcInitCreditCell": "128",
        "ns3::UbPort::CbfcSharedInitCreditCell": "256",
        "ns3::UbPort::CbfcRetCellGrainControlPacket": "32",
        "ns3::UbPort::CbfcCtrlCrdRtrThldCell": "64",
        "ns3::UbQueueManager::ReservePerQueueBytes": "0",
        "ns3::UbQueueManager::SharedPoolBytes": "12582912",
        "ns3::UbQueueManager::HeadroomPerPortBytes": str(131072 if network_rate == 400 else 65536),
        "ns3::UbQueueManager::AlphaShift": "7",
        "ns3::UbQueueManager::DynamicPfcResumeGapBytes": "8192",
        "ns3::UbHostDcqcn::LineRate": f"{network_rate}Gbps",
        "ns3::UbHostDcqcn::InitialRate": f"{network_rate}Gbps",
        "ns3::UbSwitchDcqcn::KminBytes": "5120",
        "ns3::UbSwitchDcqcn::KmaxBytes": "204800",
        "ns3::UbSwitchDcqcn::Pmax": "0.01",
        "UB_CC_ALGO": "DCQCN",
        "UB_CC_ENABLED": "true",
        "UB_PRIORITY_NUM": "16",
        "UB_VL_NUM": "16",
        "UB_TRACE_ENABLE": "true",
        "UB_TASK_TRACE_ENABLE": "true",
        "UB_PORT_TRACE_ENABLE": "true",
        "UB_FLOW_CONTROL_TRACE_ENABLE": "true",
        "UB_PACKET_TRACE_ENABLE": "false",
        "UB_RECORD_PKT_TRACE": "false",
        "UB_PARSE_TRACE_ENABLE": "false",
    }
    if "ns3::UbPort::FlowControlSampleInterval" in defaults:
        overrides["ns3::UbPort::FlowControlSampleInterval"] = "+1000ns"
    missing = overrides.keys() - (defaults.keys() | globals_.keys())
    if missing:
        raise ValueError("Unsupported runtime parameters: " + ", ".join(sorted(missing)))
    for key, value in overrides.items():
        entries = defaults if key in defaults else globals_
        entries[key] = value
    return "\n".join(
        f'{kind} {key} "{value}"'
        for kind, entries in (("default", defaults), ("global", globals_))
        for key, value in sorted(entries.items())
    ) + "\n"


class Scenario:
    def __init__(self, profile, vc_mode):
        self.rates = PROFILES[profile]
        self.vc_mode = vc_mode
        self.nodes = {}
        self.ports = {}
        self.links = []
        self.fc = []
        self.traffic = []
        self.labels = []

    def node(self, name, kind="SWITCH"):
        node_id = len(self.nodes)
        self.nodes[name] = (node_id, kind)
        self.ports[node_id] = []
        return name

    def link(self, left, right, medium, delay_ns):
        endpoints = []
        policy = "PFC_DYNAMIC" if medium == "network" else VC_MODES[self.vc_mode]
        for name, peer in ((left, right), (right, left)):
            node_id = self.nodes[name][0]
            port = len(self.ports[node_id])
            self.ports[node_id].append(self.nodes[peer][0])
            endpoints.extend((node_id, port))
            self.fc.append((node_id, port, policy, ""))
        self.links.append((*endpoints, f"{self.rates[medium]}Gbps", f"{delay_ns}ns"))

    def add_host(self, prefix, fabric, memory=True, narrow_gpu=False):
        def node(name, kind="SWITCH"):
            return self.node(f"{prefix}{name}", kind)

        nic, pcie = node("RNIC"), node("PCIe_Switch")
        gpu0, gpu1, cpu = (node(name, "DEVICE") for name in ("GPU_0", "GPU_1", "CPU_0"))
        self.link(fabric, nic, "network", 150)
        self.link(nic, pcie, "pcie", 50)
        self.link(pcie, gpu0, "gpu_narrow" if narrow_gpu else "pcie", 50)
        self.link(pcie, gpu1, "pcie", 50)
        host = {"gpu0": gpu0, "gpu1": gpu1, "cpu": cpu}
        if memory:
            iio, mc0, mc1 = (node(name) for name in ("RC_IIO", "MC_0", "MC_1"))
            dram0, dram1 = (node(name, "DEVICE") for name in ("DRAM_0", "DRAM_1"))
            self.link(pcie, iio, "iio", 65)
            self.link(cpu, iio, "iio", 35)
            self.link(iio, mc0, "mc", 45)
            self.link(iio, mc1, "upi", 95)
            self.link(mc0, dram0, "mc", 65)
            self.link(mc1, dram1, "mc", 65)
            host["dram0"] = dram0
        else:
            self.link(cpu, pcie, "iio", 65)
        return host

    def train(self, source, dest, role, workload, releases_us, size_kib, *, victim=False):
        source_id = self.nodes[source][0]
        dest_id = self.nodes[dest][0]
        priority = {"HP": 1, "LP": 7, "victim": 1, "local": 2}[role]
        opcode = "MEM_STORE" if role == "local" else "URMA_WRITE"
        flow = f"{source}->{dest}/{workload}"
        for release in releases_us:
            task = len(self.traffic)
            self.traffic.append((task, source_id, dest_id, size_kib * 1024, opcode,
                                 priority, f"{release}us", 0, ""))
            self.labels.append((task, flow, role, int(victim), workload))

    def route_rows(self):
        for dst, kind in self.nodes.values():
            if kind != "DEVICE":
                continue
            hops = {dst: 0}
            pending = deque([dst])
            while pending:
                current = pending.popleft()
                for peer in self.ports[current]:
                    if peer not in hops:
                        hops[peer] = hops[current] + 1
                        pending.append(peer)
            if len(hops) != len(self.nodes):
                raise ValueError(f"Disconnected destination {dst}")
            for node, peers in self.ports.items():
                if node == dst:
                    continue
                ports = [p for p, peer in enumerate(peers) if hops[peer] == hops[node] - 1]
                yield node, dst, 0, " ".join(map(str, ports)), " ".join([str(hops[node])] * len(ports))

    def write(self, case, name, profile, catalog):
        rows = {
            "node.csv": [(i, kind, len(self.ports[i]), "1ns", "0ns")
                         for i, kind in self.nodes.values()],
            "topology.csv": self.links,
            "routing_table.csv": list(self.route_rows()),
            "traffic.csv": self.traffic,
            "port_fc.csv": self.fc,
            "node_labels.csv": [(i, node) for node, (i, _) in self.nodes.items()],
            "flow_labels.csv": self.labels,
        }
        attributes = network_attributes(catalog, self.rates["network"])
        case.mkdir(parents=True, exist_ok=False)
        for filename, records in rows.items():
            write_csv(case / filename, HEADERS[filename], records)
        (case / "network_attribute.txt").write_text(attributes, encoding="utf-8")
        metadata = {"scenario": name, "profile": profile, "vc_mode": self.vc_mode,
                    "stock_fallback_fc": "CBFC", "transport_channel_mode": "on-demand"}
        (case / "case.json").write_text(json.dumps(metadata, indent=2) + "\n", encoding="utf-8")


def build_scenario(name, profile, vc_mode, senders):
    case = Scenario(profile, vc_mode)
    if name == SCENARIOS[3]:
        spines = [case.node(f"Spine_{i}") for i in range(2)]
        leaves = [case.node(f"Leaf_{i}") for i in range(4)]
        for leaf in leaves:
            for spine in spines:
                case.link(leaf, spine, "network", 300)
        hosts = []
        for i, leaf in enumerate(leaves):
            hosts.append(case.add_host(f"Host_{4 * i}_", leaf))
            for j in range(1, 4):
                src = case.node(f"Host_{4 * i + j}", "DEVICE")
                case.link(src, leaf, "network", 150)
        for i, host in enumerate(hosts):
            # Source at the previous leaf, including wraparound.
            remote = 4 * ((i - 1) % 4)
            for j in (1, 2):
                src = f"Host_{remote + j}"
                case.train(src, host["gpu0"], "HP", "compute", range(8, 120, 16), 32, victim=True)
                case.train(src, host["dram0"], "LP", "remote_memory", range(0, 120, 10), 128)
            case.train(host["cpu"], host["dram0"], "local", "c2m", range(0, 120, 20), 512)
            case.train(host["gpu1"], host["dram0"], "local", "d2h", range(0, 120, 20), 512)
            case.train(f"Host_{remote + 3}", f"Host_{4 * i + 3}", "victim",
                       "cross_leaf_compute", range(8, 120, 16), 32, victim=True)
        return case

    tor = case.node("ToR")
    w3 = name == SCENARIOS[2]
    host = case.add_host("", tor, memory=not w3, narrow_gpu=w3)
    for i in range(senders):
        src = case.node(f"Sender_{i}", "DEVICE")
        case.link(src, tor, "network", 150)
        burst = "moe_pd_kv_burst" if name == SCENARIOS[0] else "compute_burst"
        low = ("kv_pool_write", "checkpoint_prefetch", "gpu0_transfer")[SCENARIOS.index(name)]
        case.train(src, host["gpu1"] if w3 else host["gpu0"], "HP", burst,
                   range(8, 120, 16), 32, victim=True)
        case.train(src, host["gpu0"] if w3 else host["dram0"], "LP", low,
                   range(0, 120, 10), 128)
    if w3:
        case.train(host["cpu"], host["gpu0"], "local", "model_h2d", range(0, 120, 20), 512)
    else:
        stagger = range(12, 120, 20) if name == SCENARIOS[1] else range(0, 120, 20)
        case.train(host["cpu"], host["dram0"], "local", "c2m", stagger, 512)
        gpu = "gpu1" if name == SCENARIOS[0] else "gpu0"
        case.train(host[gpu], host["dram0"], "local", "d2h", range(0, 120, 20), 512)
    return case


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--simulator", type=Path, required=True, help="Built ub-quick-example")
    parser.add_argument("--output", type=Path, default=ROOT / "cases")
    parser.add_argument("--scenario", nargs="+", choices=SCENARIOS, default=SCENARIOS)
    parser.add_argument("--profile", nargs="+", choices=PROFILES, default=["gen4_200g"])
    parser.add_argument("--vc-mode", nargs="+", choices=VC_MODES, default=["single_vc0"])
    parser.add_argument("--senders", type=int, choices=range(2, 5), default=3)
    args = parser.parse_args()
    catalog = runtime_defaults(args.simulator.resolve(strict=True))
    for name in dict.fromkeys(args.scenario):
        for profile in dict.fromkeys(args.profile):
            for vc_mode in dict.fromkeys(args.vc_mode):
                path = args.output / name / profile / vc_mode
                build_scenario(name, profile, vc_mode, args.senders).write(
                    path, name, profile, catalog
                )
                print(path)


if __name__ == "__main__":
    main()
