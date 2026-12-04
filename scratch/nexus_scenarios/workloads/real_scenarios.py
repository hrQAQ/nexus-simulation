"""Trace-driven Nexus scenarios with native collective and compute phases."""
import json
import random
from collections import Counter
from functools import lru_cache

from generate_scenarios import Scenario
from . import REAL_SCENARIOS
from . import collective_dag as dag
from . import trace_loader as traces

ROLE = {"HP": ("URMA_WRITE", 1), "LP": ("URMA_WRITE", 7), "victim": ("URMA_WRITE", 1),
        "local": ("MEM_STORE", 2), "compute": ("COMPUTE", 1)}
ALL_SOURCES = (traces.TOOL, traces.CONVERSATION, traces.CHAT, traces.CODER, traces.STORAGE, traces.HDP)


@lru_cache(maxsize=None)
def load_sources(trace_dir):
    return traces.verified_sources(trace_dir, ALL_SOURCES)


@lru_cache(maxsize=None)
def mooncake(trace_dir, filename, window_ns, seed, shards, pool_only):
    # W1 has one DRAM controller and stages each spill twice. The maximum-byte
    # outlier failed to drain under B2. Select an admissible window for all policies.
    max_bytes = None if pool_only else 10 * 1024 * 1024
    return traces.load_mooncake(trace_dir / filename, window_ns, seed, shards, pool_only=pool_only,
                                max_bytes=max_bytes)


@lru_cache(maxsize=None)
def qwen(trace_dir, filename, window_ns):
    return traces.load_qwen_bailian(trace_dir / filename, window_ns, include_h2d=filename == traces.CODER)


class RealScenario(Scenario):
    def __init__(self, profile, mode, baseline, trace_dir, seed, window_us, chunk_kib, hp_only):
        super().__init__(profile, mode, baseline)
        self.phase = 0
        self.window_ns = window_us * 1000
        self.chunk_bytes = chunk_kib * 1024
        self.hp_only = hp_only
        self.audit = {"source_files": load_sources(trace_dir), "used_traces": {}, "catalog_seed": seed,
                      "load_window_us": window_us, "chunk_max_bytes": self.chunk_bytes,
                      "kv_layers": traces.LAYERS, "kv_bytes_per_token_per_layer": traces.LAYER_BYTES_PER_TOKEN,
                      "layer_gap_ns": traces.LAYER_GAP_NS, "lru_capacity_tokens": traces.CACHE_TOKENS,
                      "moe": [], "allreduce": [], "hp_only": hp_only}

    def new_phase(self):
        self.phase += 1
        return self.phase

    def add_task(self, source, dest, size, role, workload, delay, *, phase=0, dependency=None,
                 collective_iter="", req_id=""):
        if self.hp_only and role in ("LP", "local"):
            return
        opcode, priority = ROLE[role]
        task = len(self.traffic)
        self.traffic.append((task, self.nodes[source][0], self.nodes[dest][0], size, opcode,
                             priority, f"{delay}ns", phase, "" if dependency is None else str(dependency)))
        self.labels.append((task, f"{source}->{dest}/{workload}", role, int(role == "victim"),
                            workload, collective_iter, req_id))

    def chunks(self, src, dst, size, role, workload, delay, *, layers=1, **metadata):
        if size % layers:
            raise ValueError("Message size must divide evenly over KV layers")
        per_layer = size // layers
        for layer in range(layers):
            start = delay + layer * traces.LAYER_GAP_NS
            for sent in range(0, per_layer, self.chunk_bytes):
                self.add_task(src, dst, min(self.chunk_bytes, per_layer - sent), role, workload,
                              start, **metadata)

    def kv(self, src, dst, size, role, workload, req):
        self.chunks(src, dst, size, role, workload, req.release_ns,
                    layers=traces.LAYERS, req_id=req.req_id)

    def verify_schema(self):
        devices = {node for node, kind in self.nodes.values() if kind == "DEVICE"}
        phases = {}
        if not self.traffic or len(self.labels) != len(self.traffic):
            raise ValueError("Traffic tasks and labels must be nonempty and aligned")
        for idx, (task_id, src, dst, size, op, prio, delay, phase, dep) in enumerate(self.traffic):
            role = self.labels[idx][2]
            if not (task_id == self.labels[idx][0] == idx and src in devices and dst in devices
                    and size > 0 and (op, prio) == ROLE[role]
                    and delay.endswith("ns") and 0 <= int(delay[:-2])):
                raise ValueError(f"Invalid traffic row: {self.traffic[idx]}")
            if (op == "COMPUTE") != (src == dst):
                raise ValueError(f"Invalid endpoints for {op}, task {idx}")
            if phase in phases and dep != phases[phase]:
                raise ValueError(f"Inconsistent prerequisites within phase {phase}")
            phases[phase] = dep
        for phase, dep in phases.items():
            if dep and (int(dep) not in phases or int(dep) >= phase):
                raise ValueError(f"Phase {phase} has unknown or cyclic dependency {dep}")
        self.verify_domain_lanes()

    def write(self, case, name, profile, catalog):
        from generate_scenarios import HEADERS, write_csv

        self.verify_schema()
        super().write(case, name, profile, catalog)
        write_csv(case / "flow_labels.csv", HEADERS["flow_labels.csv"] + ",collective_iter,req_id", self.labels)
        props = case / "case.json"
        metadata = json.loads(props.read_text())
        metadata.update(workload_mode="real_trace", load_end_us=self.window_ns // 1000)
        props.write_text(json.dumps(metadata, indent=2) + "\n")
        by_role = Counter()
        for row, label in zip(self.traffic, self.labels):
            if row[4] != "COMPUTE":
                by_role[label[2]] += row[3]
        rx = {}
        net_rate = self.rates["network"]
        for nic, destinations in self.rnic_destinations.items():
            by_class = Counter()
            for row, label in zip(self.traffic, self.labels):
                if row[4] == "URMA_WRITE" and row[2] in destinations and row[1] not in destinations:
                    by_class[label[2]] += row[3]
            rx[nic] = {"bytes_by_role": dict(by_class),
                       "aggregate_offered_fraction_of_line_rate":
                           8 * sum(by_class.values()) / (net_rate * self.window_ns)}
        self.audit.update(offered_bytes_by_role=dict(by_role), offered_ingress_by_rnic=rx,
                          task_count=len(self.traffic), phase_count=len({r[7] for r in self.traffic}),
                          schema_and_dag_valid=True, domain_lanes_valid=True)
        (case / "trace_audit.json").write_text(json.dumps(self.audit, indent=2) + "\n")


def add_peers(case, switch, senders):
    peers = [case.node(f"Sender_{i}", "DEVICE") for i in range(senders)]
    for peer in peers:
        case.link(peer, switch, "network", 150)
    return peers


def build_real_scenario(name, profile, mode, senders, baseline, trace_dir, seed, window_us, chunk_kib,
                        hp_only=False, *, w1_input=None, storage=traces.STORAGE, algorithm="ring"):
    case = RealScenario(profile, mode, baseline, trace_dir, seed, window_us, chunk_kib, hp_only)
    rng = random.Random(seed)
    if name == REAL_SCENARIOS[3]:
        build_cluster(case, trace_dir, seed, rng)
        return case

    w1, w2, w3 = (name == scenario for scenario in REAL_SCENARIOS[:3])
    tor = case.node("ToR")
    host = case.add_host("", tor, memory=not w3, narrow_gpu=w3, shared_uplink=w2)
    peers = add_peers(case, tor, senders)
    ranks = [host["gpu0"], *peers]
    if w1:
        requests, audit = (w1_input if w1_input is not None else
                           mooncake(trace_dir, traces.TOOL, case.window_ns, seed, 1, False))
        case.audit["used_traces"][traces.TOOL] = audit
        for i, req in enumerate(requests):
            source = peers[i % len(peers)]
            case.kv(source, host["gpu0"], req.pd_bytes, "HP", "pd_kv", req)
            case.kv(source, host["dram0"], req.pool_write_bytes, "LP", "pool_write", req)
            case.kv(host["gpu1"], host["dram0"], req.d2h_bytes, "local", "kv_d2h", req)
            case.kv(host["cpu"], host["dram0"], req.pool_write_bytes, "local", "kv_c2m", req)
        case.audit["c2m_policy"] = "CPU stages evictions for remote pool writes"
        for iteration, release in enumerate(range(135_000, case.window_ns, 90_000)):
            dag.moe(case, ranks, f"moe:{iteration}", release, rng, tokens_per_rank=64)
    if w2:
        for iteration, release in enumerate(range(0, case.window_ns, 65_000)):
            ready = dag.compute(case, ranks, [18_000] * len(ranks), release)
            case.chunks(host["gpu0"], host["dram0"], 192 * 1024, "local", "zero_d2h", 0,
                        phase=case.new_phase(), dependency=ready)
            case.chunks(host["cpu"], host["dram0"], 128 * 1024, "local", "zero_c2m", 0,
                        phase=case.new_phase(), dependency=ready)
            allreduce(case, ranks, 192 * 1024, iteration, 0, ready, algorithm=algorithm)
        releases = range(0, case.window_ns, 15_000)
        sizes = traces.sample_cdf(trace_dir / storage, rng, len(releases))
        case.audit["used_traces"][storage] = {"checkpoint_bytes": sizes,
                                                   "interarrival_ns": releases.step}
        for i, (release, size) in enumerate(zip(releases, sizes)):
            case.chunks(peers[i % len(peers)], host["dram0"], size, "LP", "checkpoint", release)
    if w3:
        for filename, role, gpu in ((traces.CHAT, "HP", "gpu1"), (traces.CODER, "LP", "gpu0")):
            requests, audit = qwen(trace_dir, filename, case.window_ns)
            case.audit["used_traces"][filename] = audit
            for i, req in enumerate(requests):
                case.kv(peers[(i + int(role == "LP")) % len(peers)], host[gpu], req.pd_bytes,
                        role, "qwen_kv", req)
                if role == "LP":
                    case.kv(host["cpu"], host[gpu], req.h2d_bytes, "local", "qwen_h2d", req)
    return case


def allreduce(case, ranks, size, iteration, release, dependency=None, *, algorithm="ring"):
    identifier = f"{algorithm}:{iteration}"
    initial_phase = case.phase
    dag.allreduce(case, ranks, size, identifier, release, dependency, algorithm)
    case.audit["allreduce"].append({"iteration": identifier, "ranks": len(ranks),
                                     "bytes_per_rank": size, "network_phases": case.phase - initial_phase})


def build_cluster(case, trace_dir, seed, rng):
    spines = [case.node(f"Spine_{i}") for i in range(2)]
    leaves = [case.node(f"Leaf_{i}") for i in range(4)]
    for leaf in leaves:
        for spine in spines:
            case.link(leaf, spine, "network", 300)
    hosts, leaves_ranks = [], []
    for i, leaf in enumerate(leaves):
        host = case.add_host(f"Host_{4 * i}_", leaf)
        hosts.append(host)
        leaves_ranks.append([host["gpu0"]])
        for j in range(1, 4):
            rank = case.node(f"Host_{4 * i + j}", "DEVICE")
            case.link(rank, leaf, "network", 150)
            leaves_ranks[-1].append(rank)
    ranks = [rank for group in zip(*leaves_ranks) for rank in group]
    for iteration, release in enumerate(range(44_000, case.window_ns, 160_000)):
        allreduce(case, ranks, 128 * 1024, iteration, release)
        dag.moe(case, [host["gpu0"] for host in hosts], f"moe:{iteration}",
                release - 35_000, rng, tokens_per_rank=64)
    requests, audit = mooncake(trace_dir, traces.CONVERSATION, case.window_ns, seed, len(hosts), True)
    case.audit["used_traces"][traces.CONVERSATION] = audit
    for req in requests:
        for shard, size in req.pool_by_shard:
            case.kv(leaves_ranks[(shard - 1) % len(hosts)][1], hosts[shard]["dram0"], size,
                    "LP", "hashed_pool_write", req)
    for release in range(0, case.window_ns, 24_000):
        for i, ranks_on_leaf in enumerate(leaves_ranks):
            case.add_task(ranks_on_leaf[2], leaves_ranks[(i + 2) % len(leaves)][2], 64 * 1024,
                          "victim", "cross_leaf_victim", release + 2_000 * i)
