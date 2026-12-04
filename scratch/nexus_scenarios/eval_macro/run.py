#!/usr/bin/env python3
"""Generate and execute the preregistered matrix with resumable run records."""
import argparse
import fcntl
import hashlib
import json
import sys
from concurrent.futures import FIRST_COMPLETED, ThreadPoolExecutor, wait
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from generate_scenarios import runtime_defaults
from long_window.run import run
from scenarios import E5_HEADROOM_BYTES, generate, matrix


def export_contract(root):
    cases = list(matrix())
    (root / "matrix.yaml").write_text(json.dumps({"cases": cases}, indent=2) + "\n")
    command = {
        "runner": "python scratch/nexus_scenarios/eval_macro/run.py",
        "case_command": ["{simulator}", "--case-path={case_dir}", "--rng-run={rng_run}",
                         "--stop-ms={stop_ms}"],
        "matrix": "matrix.yaml",
        "cases": [dict(run_id=row["run_id"], case_dir=f"{{output}}/{row['run_id']}",
                       rng_run=row["rng_run"], stop_ms=row["stop_ms"]) for row in cases],
    }
    (root / "command-manifest.yaml").write_text(json.dumps(command, indent=2) + "\n")


def spec_text(row):
    return f"# {row['run_id']}\n\n```json\n{json.dumps(row, indent=2)}\n```\n"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--simulator", type=Path, required=True)
    parser.add_argument("--trace-dir", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--jobs", type=int, choices=range(1, 5), default=4)
    parser.add_argument("--only", nargs="+", choices=[f"e{i}" for i in range(1, 7)])
    parser.add_argument("--contract-only", action="store_true")
    parser.add_argument("--variant-prefix")
    parser.add_argument("--e5-headroom-bytes", type=int, default=E5_HEADROOM_BYTES)
    args = parser.parse_args()
    root = Path(__file__).resolve().parent
    export_contract(root)
    if args.contract_only:
        return 0

    sim = args.simulator.resolve(strict=True)
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=True)
    lock = (out / ".simulator.lock").open("w")
    fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
    digest = hashlib.sha256(sim.read_bytes()).hexdigest()
    hash_file = out / "simulator.sha256"
    if hash_file.is_file() and hash_file.read_text().split()[0] != digest:
        raise ValueError("The existing run directory belongs to a different simulator")
    hash_file.write_text(f"{digest}  {sim}\n")
    catalog = runtime_defaults(sim)
    catalog[1]["UB_NEXUS_COMPACT_TRACE"] = "true"
    cases = [row for row in matrix() if (not args.only or row["experiment"] in args.only)
             and (not args.variant_prefix or row["variant"].startswith(args.variant_prefix))]
    ledger = out / "run-ledger.md"

    def save_ledger():
        records = ["| Case | Status |", "|---|---|"]
        for row in cases:
            case = out / row["run_id"]
            result = case / "run.json"
            status = json.loads(result.read_text())["status"] if result.exists() else "pending"
            records.append(f"| {row['run_id']} | {status} |")
        ledger.write_text("\n".join(records) + "\n")

    save_ledger()
    # Generate cases in one thread to reuse cached trace selections and avoid repeated
    # decoding. Run the longest matrix first so simulations overlap setup and analysis.
    with ThreadPoolExecutor(max_workers=args.jobs) as pool:
        futures = set()
        for row in sorted(cases, key=lambda r: -r["load_end_us"]):
            path = out / row["run_id"]
            if (path / "run.json").is_file():
                continue
            if len(futures) == args.jobs:
                finished, futures = wait(futures, return_when=FIRST_COMPLETED)
                for future in finished:
                    future.result()
                save_ledger()
            if path.exists():
                raise FileExistsError(f"Inspect and archive interrupted case before retry: {path}")
            if row["experiment"] == "e5":
                row = dict(row, e5_headroom_bytes=args.e5_headroom_bytes)
            try:
                metadata = generate(row, path, catalog, args.trace_dir.resolve())
                (path / "experiment-spec.md").write_text(spec_text(row))
            except Exception as exc:
                path.mkdir(exist_ok=True)
                (path / "run.json").write_text(json.dumps(dict(row, status="generation-error",
                                                               error=repr(exc)), indent=2) + "\n")
                print(f"{row['run_id']}: {exc}", flush=True)
                continue
            futures.add(pool.submit(run, sim, path, metadata, 1200))
        for future in futures:
            future.result()
    save_ledger()
    return int(any(json.loads((out / row["run_id"] / "run.json").read_text())["status"] != "exited"
                   for row in cases))


if __name__ == "__main__":
    raise SystemExit(main())
