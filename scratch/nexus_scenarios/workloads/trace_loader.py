"""Convert anonymized request arrivals to KV-volume estimates and select bounded windows."""
import bisect
import json
import math
import random
from collections import Counter, OrderedDict, defaultdict
from dataclasses import dataclass, replace

from .download_traces import SOURCES, source_manifest, verify

TOOL = "toolagent_trace.jsonl"
CONVERSATION = "conversation_trace.jsonl"
CHAT = "qwen_traceA_blksz_16.jsonl"
CODER = "qwen_coder_blksz_16.jsonl"
STORAGE = "AliStorage2019.txt"
HDP = "FbHdp_distribution.txt"
BUCKET_NS = 3_000_000_000
GAMMA_CV = 1.61

# One modeled KV shard: four layers, each with 64 KV bytes per token.
LAYER_BYTES_PER_TOKEN = 64
LAYERS = 4
LAYER_GAP_NS = 4_000
KV_BYTES_PER_TOKEN = LAYERS * LAYER_BYTES_PER_TOKEN
CACHE_TOKENS = (32_768, 65_536, 262_144)


@dataclass
class Request:
    req_id: str
    source_ns: int
    release_ns: int
    pd_bytes: int
    pool_write_bytes: int
    d2h_bytes: int
    h2d_bytes: int
    pool_by_shard: tuple
    hits: tuple


class Cache:
    """Exclusive write-back LRU. Access promotes blocks and evictions cascade."""
    def __init__(self, block_tokens, shard_count, cache_tokens=CACHE_TOKENS):
        self.tiers = [OrderedDict() for _ in cache_tokens]
        self.capacity = [tokens // block_tokens for tokens in cache_tokens]
        self.block_tokens = block_tokens
        self.shard_count = shard_count

    def access(self, req_id, timestamp, input_tokens, hashes):
        counts = [0, 0, 0, 0]
        d2h_tokens = 0
        spill = Counter()
        blocks = (input_tokens + self.block_tokens - 1) // self.block_tokens
        for index in range(blocks):
            # Missing fingerprints cannot hit another request.
            key = hashes[index] if index < len(hashes) else (req_id, index)
            tokens = min(self.block_tokens, input_tokens - index * self.block_tokens)
            for level, tier in enumerate(self.tiers):
                if key in tier:
                    tier.pop(key)
                    break
            else:
                level = len(self.tiers)
            counts[level] += tokens
            item = (key, tokens)
            for depth, tier in enumerate(self.tiers):
                tier[item[0]] = item[1]
                if len(tier) <= self.capacity[depth]:
                    break
                item = tier.popitem(last=False)
                if depth == 0:
                    d2h_tokens += item[1]
                elif depth == 1:
                    block = item[0] if isinstance(item[0], int) else item[0][1]
                    # Mix consecutive remapped IDs before selecting a pool shard.
                    shard = ((block * 2654435761) & 0xffffffff) * self.shard_count >> 32
                    spill[shard] += item[1] * KV_BYTES_PER_TOKEN
        # Decoder materializes remote prefill misses and pool reads over the fabric.
        return Request(req_id, timestamp, timestamp, (counts[2] + counts[3]) * KV_BYTES_PER_TOKEN,
                       sum(spill.values()), d2h_tokens * KV_BYTES_PER_TOKEN,
                       (counts[1] + counts[2]) * KV_BYTES_PER_TOKEN,
                       tuple(sorted(spill.items())), tuple(counts))


def load_requests(path, block_tokens, timestamp_unit_ns, shards, *, context_tokens=None,
                  cache_tokens=CACHE_TOKENS):
    cache = Cache(block_tokens, shards, cache_tokens)
    requests = []
    with path.open() as stream:
        for index, line in enumerate(stream):
            row = json.loads(line)
            timestamp = round(row["timestamp"] * timestamp_unit_ns)
            length = row["input_length"]
            if context_tokens is not None:
                length = min(length, context_tokens)
            requests.append(cache.access(f"{path.stem}:{index}", timestamp, length, row["hash_ids"]))
    if any(a.source_ns > b.source_ns for a, b in zip(requests, requests[1:])):
        raise ValueError(f"Out-of-order trace: {path}")
    warm = len(requests) // 4
    return requests[warm:], {
        "requests_in_file": len(requests),
        "warmup_requests": warm,
        "block_tokens": block_tokens,
        "warmup_hits": hit_rates(requests[:warm]),
        "post_warmup_hits": hit_rates(requests[warm:]),
    }


def hit_rates(requests):
    tokens = [sum(row.hits[i] for row in requests) for i in range(4)]
    return {tier: value / sum(tokens) if sum(tokens) else None
            for tier, value in zip(("hbm", "dram", "pool", "miss"), tokens)}


def peak_window(requests, window_ns, weight, max_bytes=None):
    """Choose the highest modeled byte demand at native time scale."""
    best = (0, 0, 0)
    right = total = 0
    weights = [weight(request) for request in requests]
    for left, request in enumerate(requests):
        while right < len(requests) and requests[right].release_ns < request.release_ns + window_ns:
            total += weights[right]
            right += 1
        if total > best[0] and (max_bytes is None or total <= max_bytes):
            best = (total, left, right)
        total -= weights[left]
    demand, start, end = best
    if demand <= 0:
        raise ValueError("No positive KV demand after warmup")
    origin = requests[start].release_ns
    return [replace(req, release_ns=req.release_ns - origin) for req in requests[start:end]], origin


def window_audit(requests, origin, window_ns):
    return {
        "window_origin_ns": origin,
        "window_ns": window_ns,
        "time_scale": 1,
        "selected_requests": len(requests),
        "selected_original_arrival_ns": [req.source_ns for req in requests],
        "selected_replay_arrival_ns": [req.release_ns for req in requests],
        "selected_hits": hit_rates(requests),
        **{field: sum(getattr(req, field) for req in requests) for field in
           ("pd_bytes", "pool_write_bytes", "d2h_bytes", "h2d_bytes")},
    }


def load_mooncake(path, window_ns, seed, shards=1, *, pool_only=False, max_bytes=None):
    requests, audit = load_requests(path, 512, 1_000_000, shards)
    buckets = defaultdict(list)
    for request in requests:
        # Source buckets include jitter of up to a few milliseconds at grid edges.
        bucket = (request.source_ns + BUCKET_NS // 2) // BUCKET_NS
        buckets[bucket].append(request)
    by_count = sorted(len(bucket) for bucket in buckets.values())
    low = by_count[math.ceil(0.95 * len(by_count)) - 1]
    high = by_count[math.ceil(0.99 * len(by_count)) - 1]
    rng = random.Random(seed)
    candidates = []
    for bucket_id, group in sorted(buckets.items()):
        if not low <= len(group) <= high:
            continue
        gaps = [rng.gammavariate(1 / GAMMA_CV ** 2, 1) for _ in range(len(group) + 1)]
        total = sum(gaps)
        elapsed = 0.0
        for request, gap in zip(group, gaps):
            elapsed += gap
            arrival = bucket_id * BUCKET_NS + int(BUCKET_NS * elapsed / total)
            candidates.append(replace(request, release_ns=arrival))
    def weight(req):
        return req.pool_write_bytes if pool_only else req.pd_bytes + req.pool_write_bytes

    selected, origin = peak_window(candidates, window_ns, weight, max_bytes)
    audit.update(window_audit(selected, origin, window_ns), timestamp_unit="ms",
                 bucket_ns=BUCKET_NS, bucket_requests_p95=low, bucket_requests_p99=high,
                 gamma_interarrival_cv=GAMMA_CV, gamma_seed=seed)
    if max_bytes is not None:
        audit["window_selection_max_bytes"] = max_bytes
    audit["selected_bucket_request_counts"] = sorted({
        len(buckets[(req.release_ns + origin) // BUCKET_NS]) for req in selected
    })
    return selected, audit


def load_qwen_bailian(path, window_ns, *, include_h2d=False):
    requests, audit = load_requests(path, 16, 1_000_000_000, 1)

    def weight(req):
        return req.pd_bytes + (req.h2d_bytes if include_h2d else 0)

    selected, origin = peak_window(requests, window_ns, weight)
    audit.update(window_audit(selected, origin, window_ns), timestamp_unit="s",
                 timestamp_source="original relative arrivals")
    if any(req.source_ns - origin != req.release_ns for req in selected):
        raise ValueError("Qwen time intervals changed during replay")
    return selected, audit


def sample_cdf(path, rng, count):
    """Sample the published cumulative percentages as a discrete inverse CDF."""
    points = [tuple(map(float, line.split())) for line in path.read_text().splitlines() if line.strip()]
    sizes, probabilities = zip(*points)
    if (list(sizes) != sorted(sizes) or list(probabilities) != sorted(probabilities)
            or probabilities[0] != 0 or probabilities[-1] != 100):
        raise ValueError(f"Invalid CDF: {path}")
    return [int(sizes[bisect.bisect_right(probabilities, rng.random() * 100)]) for _ in range(count)]


def verified_sources(directory, names):
    manifest = source_manifest(directory)
    result = {}
    for name in names:
        path = directory / name
        if not verify(path, manifest.get(name)):
            raise ValueError(f"Trace checksum/size check failed: {path}")
        result[name] = dict(url=SOURCES[name][0] + name, sha256=manifest[name],
                            size_bytes=path.stat().st_size)
    return result
