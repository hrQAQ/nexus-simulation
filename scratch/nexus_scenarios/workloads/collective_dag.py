"""Lower OpenUSim's collective schedules into the native task phase DAG."""
import random
import sys
from pathlib import Path

TOOLS = Path(__file__).resolve().parents[2] / "ns-3-ub-tools"
sys.path.insert(0, str(TOOLS))
from traffic_maker.algorithms.registry import get_algorithm
from traffic_maker.algorithms.semantic_validator import validate_semantic_schedule


def emit_schedule(case, schedule, ranks, iteration, release, label, dependency=None):
    validate_semantic_schedule(schedule)
    for phase in schedule.phases:
        if not phase.transfers:
            continue
        current = case.new_phase()
        for transfer in phase.transfers:
            case.add_task(ranks[transfer.sender], ranks[transfer.receiver], transfer.byte_length,
                          "HP", f"{label}/{phase.label}", release if dependency is None else 0,
                          phase=current, dependency=dependency, collective_iter=iteration)
        dependency = current
    return dependency


def compute(case, ranks, durations, release, dependency=None, iteration=""):
    phase = case.new_phase()
    for rank, duration in zip(ranks, durations):
        case.add_task(rank, rank, duration, "compute", "gpu_compute", release if dependency is None else 0,
                      phase=phase, dependency=dependency, collective_iter=iteration)
    return phase


def allreduce(case, ranks, bytes_per_rank, iteration, release, dependency=None, algorithm="ring"):
    schedule = get_algorithm("allreduce", algorithm).build(len(ranks), bytes_per_rank)
    return emit_schedule(case, schedule, ranks, iteration, release, f"allreduce_{algorithm}", dependency)


def moe(case, ranks, iteration, release, rng, *, tokens_per_rank=128, top_k=2):
    # One expert per rank. The Zipf-like weighting creates skew while sampling
    # distinct experts for every token. Local experts need no network task.
    count = len(ranks)
    if not 1 <= top_k <= count:
        raise ValueError("MoE top-k must fit the rank count")
    activation_bytes = 256
    weights = [1 / (1 + rank) ** 1.25 for rank in range(count)]
    matrix = [[0] * count for _ in ranks]
    for source in range(count):
        for _ in range(tokens_per_rank):
            experts = list(range(count))
            for _ in range(top_k):
                peer = rng.choices(experts, weights=[weights[expert] for expert in experts])[0]
                experts.remove(peer)
                if source != peer:
                    matrix[source][peer] += activation_bytes
    algorithm = get_algorithm("alltoallv", "pairwise")
    dispatch = emit_schedule(case, algorithm.build_matrix(matrix), ranks, iteration, release, "moe_dispatch")
    processing = compute(case, ranks, [rng.randrange(15_000, 30_001) for _ in ranks],
                         0, dispatch, iteration)
    combine = [list(row) for row in zip(*matrix)]
    emit_schedule(case, algorithm.build_matrix(combine), ranks, iteration, 0, "moe_combine", processing)
    case.audit["moe"].append({"iteration": iteration, "top_k": top_k, "tokens_per_rank": tokens_per_rank,
                              "activation_bytes": activation_bytes, "dispatch_byte_matrix": matrix})
