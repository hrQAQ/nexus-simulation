"""Controlled case definitions for the six Wave-4B experiments."""
import json
import re
from dataclasses import replace
from functools import lru_cache

from generate_scenarios import BASELINES, SCENARIOS, build_scenario
from long_window import run as long_run
from workloads import REAL_SCENARIOS
from workloads import trace_loader as traces
from workloads.real_scenarios import build_real_scenario, mooncake

BASELINES["nexus"] = ("single_vc0", "NEXUS_V2", 0.0)
POLICIES = ("b1", "b2", "b3", "nexus", "b4")
GEN5 = "gen5_400g"
E5_HEADROOM_BYTES = 1024 * 1024


def matrix():
    def cases(experiment, variant, workload, *, seeds=(1,), policies=POLICIES, profile=GEN5,
              window=750, stop=5, group="short", **controls):
        if experiment == "e5":
            controls.setdefault("e5_headroom_bytes", E5_HEADROOM_BYTES)
        for seed in seeds:
            for policy in policies:
                yield dict(experiment=experiment, variant=variant, workload=workload,
                           rng_run=seed, baseline=policy, profile=profile, group=group,
                           load_end_us=window, stop_ms=stop,
                           run_id=f"{experiment}-{variant}-{workload}-{policy}-s{seed}", **controls)

    yield from cases("e1", "main", "w1", seeds=(1, 2, 3))
    yield from cases("e1", "hp-only", "w1", seeds=(1, 2, 3), policies=("b4",), hp_only=True)
    for cap in (8, 32, 64):
        yield from cases("e1", f"context-{cap}k", "w1", context_tokens=cap * 1024)
    for percent in (50, 100, 200):
        yield from cases("e1", f"cache-{percent}pct", "w1", cache_percent=percent)
    for cap in (8, 32, 64):
        yield from cases("e1", f"long-context-{cap}k", "w1", context_tokens=cap * 1024,
                         anchor_req="toolagent_trace:10648")
    for percent in (100, 400, 800):
        yield from cases("e1", f"long-cache-{percent}pct", "w1", context_tokens=64 * 1024,
                         cache_percent=percent, anchor_req="toolagent_trace:10648")
    for label, numerator, denominator in (("1p1d", 1, 1), ("1p2d", 2, 1), ("2p1d", 1, 2)):
        yield from cases("e1", label, "w1", pd_ratio=[numerator, denominator])
    for label, algorithm in (("ring", "ring"), ("rhd", "recursive-halving-doubling")):
        for cdf, source in (("ali", traces.STORAGE), ("fb", traces.HDP)):
            yield from cases("e2", f"{label}-{cdf}", "w2", seeds=(1, 2, 3), algorithm=algorithm,
                             storage=source)
    yield from cases("e3", "main", "w3")
    yield from cases("e3", "hp-only", "w3", policies=("b4",), hp_only=True)
    yield from cases("e3", "h2d-only", "w3", policies=("b4",), h2d_only=True)
    for workload in ("w1", "w2", "w3"):
        yield from cases("e4", "step", workload, window=10000, stop=12, group="step")
    for workload in ("w1", "w3"):
        yield from cases("e4", "sustained", workload, window=20000, stop=22, group="sustained")
    for profile in ("u250_gen3", "gen4_200g", GEN5):
        yield from cases("e5", "hw-" + profile, "w1", profile=profile, rtt_us=16, local_scale=2)
        yield from cases("e5", "hp-" + profile, "w1", profile=profile, rtt_us=16, local_scale=0,
                         policies=("b4",), hp_only=True)
    for rtt in (8, 16, 32):
        yield from cases("e5", f"rtt-{rtt}us", "w1", rtt_us=rtt, local_scale=2)
        if rtt != 16:
            yield from cases("e5", f"hp-{rtt}us", "w1", rtt_us=rtt, local_scale=0,
                             policies=("b4",), hp_only=True)
    for intensity in (0, 1, 2, 3):
        yield from cases("e5", f"local-{intensity}x", "w1", rtt_us=16, local_scale=intensity)
    yield from cases("e6", "cascade-16", "cluster", group="cluster", window=5000, stop=7, nodes=16)
    yield from cases("e6", "real-16", "cluster", nodes=16)
    for nodes, leaves, spines in ((16, 4, 2), (32, 8, 4), (64, 8, 4)):
        yield from cases("e6", f"scale-{nodes}", "cluster", nodes=nodes, leaves=leaves, spines=spines)


@lru_cache(maxsize=None)
def w1_replay(trace_dir, seed, cap, cache_percent, ratio, anchor_req=None):
    requests, base_audit = mooncake(trace_dir, traces.TOOL, 750_000, seed, 1, False)
    cache = tuple(tokens * cache_percent // 100 for tokens in traces.CACHE_TOKENS)
    if cap is not None or cache_percent != 100 or anchor_req:
        modeled, _ = traces.load_requests(trace_dir / traces.TOOL, 512, 1_000_000, 1,
                                          context_tokens=cap, cache_tokens=cache)
        by_id = {req.req_id: req for req in modeled}
        if anchor_req:
            selected = by_id[anchor_req]
            requests = [replace(selected, release_ns=0)]
            base_audit = {"window_origin_ns": selected.source_ns,
                          "replay": "one post-warmup source request at t=0 for paired long-context sweeps"}
        else:
            requests = [replace(by_id[req.req_id], release_ns=req.release_ns) for req in requests]
    num, den = ratio
    requests = [replace(req, pd_bytes=req.pd_bytes * num // den) for req in requests]
    audit = dict(base_audit, **traces.window_audit(requests, base_audit["window_origin_ns"], 750_000))
    audit.update(context_token_cap=cap, cache_tokens=cache, pd_byte_multiplier=num / den,
                 selected_req_ids=[req.req_id for req in requests],
                 selected_input_tokens=[sum(req.hits) for req in requests])
    return requests, audit


def train_variant(item):
    policy = item["baseline"]
    profile = item["profile"]
    mode = BASELINES[policy][0]
    if item["experiment"] == "e5":
        case = build_scenario(SCENARIOS[0], profile, mode, 3, policy)
        # Every configured network edge contributes RTT/4 in the two-link fabric path.
        for i, (a, pa, b, pb, rate, delay) in enumerate(case.links):
            if delay == "150ns":
                case.links[i] = (a, pa, b, pb, rate, f"{item['rtt_us'] * 250}ns")
    else:
        case = build_scenario(SCENARIOS[3], profile, mode, 3, policy,
                              leaves_count=item["leaves"], spines_count=item["spines"],
                              groups_per_leaf=item["nodes"] // (4 * item["leaves"]))

    groups = {}
    for task, label in zip(case.traffic, case.labels):
        task_id, src, dst, size, _, _, delay, _, _ = task
        _, _, role, victim, work = label
        if role == "LP":
            size -= (256, 640, 1280)[(src + task_id) % 3]
        groups.setdefault((src, dst, size, role, victim, work), []).append(int(delay[:-2]))
    names = {i: name for name, (i, _) in case.nodes.items()}
    case.traffic.clear()
    case.labels.clear()
    for (src, dst, size, role, victim, work), releases in groups.items():
        if item.get("hp_only") and role != "HP":
            continue
        if role == "local":
            size *= item.get("local_scale", 1)
        if size:
            period = releases[1] - releases[0]
            case.train(names[src], names[dst], role, work,
                       range(releases[0], item["load_end_us"], period), size // 1024,
                       victim=bool(victim))
    return case


def generate(item, path, catalog, trace_dir):
    if item["group"] != "short":
        metadata = long_run.generate(item, path, catalog)
    else:
        profile, policy = item["profile"], item["baseline"]
        index = ("w1", "w2", "w3", "cluster").index(item["workload"])
        if item["experiment"] == "e5" or item["variant"].startswith("scale-"):
            name = SCENARIOS[index]
            case = train_variant(item)
        else:
            name = REAL_SCENARIOS[index]
            seed = item["rng_run"]
            w1_input = None
            if any(key in item for key in ("context_tokens", "cache_percent", "pd_ratio")):
                w1_input = w1_replay(trace_dir, seed, item.get("context_tokens"),
                                     item.get("cache_percent", 100), tuple(item.get("pd_ratio", (1, 1))), item.get("anchor_req"))
            case = build_real_scenario(name, profile, BASELINES[policy][0], 3, policy, trace_dir,
                                       seed, item["load_end_us"], 128, item.get("hp_only", False),
                                       w1_input=w1_input, storage=item.get("storage", traces.STORAGE),
                                       algorithm=item.get("algorithm", "ring"))
            if item.get("h2d_only"):
                traffic, labels = zip(*((task, label) for task, label in zip(case.traffic, case.labels)
                                        if label[4] == "qwen_h2d"))
                case.traffic = [(i, *task[1:]) for i, task in enumerate(traffic)]
                case.labels = [(i, *label[1:]) for i, label in enumerate(labels)]
        case.write(path, name, profile, catalog)
        if index == 2 and any("DRAM" in label for label in case.nodes):
            raise ValueError("E3 must have no DRAM endpoint")
        attrs = path / "network_attribute.txt"
        settings = attrs.read_text().replace('global UB_PORT_TRACE_ENABLE "true"',
                                             'global UB_PORT_TRACE_ENABLE "false"')
        if item.get("e5_headroom_bytes"):
            settings, count = re.subn(r'(ns3::UbQueueManager::HeadroomPerPortBytes )"\d+"',
                                      lambda m: f'{m[1]}"{item["e5_headroom_bytes"]}"', settings)
            if count != 1:
                raise ValueError("Missing unique runtime headroom attribute")
        attrs.write_text(settings)
        metadata = json.loads((path / "case.json").read_text())
        metadata.update(tasks=len(case.traffic))
    metadata.update(item)
    (path / "case.json").write_text(json.dumps(metadata, indent=2) + "\n")
    return metadata
