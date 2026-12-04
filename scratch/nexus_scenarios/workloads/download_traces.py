#!/usr/bin/env python3
"""Download the public trace inputs and verify cached copies before reuse."""
import argparse
import hashlib
import os
import subprocess
import tempfile
from pathlib import Path

DEFAULT_DIR = Path("/storage/huangr/nexus/simulation/traces")
MOONCAKE = "https://raw.githubusercontent.com/kvcache-ai/Mooncake/main/FAST25-release/traces/"
QWEN = "https://media.githubusercontent.com/media/alibaba-edu/qwen-bailian-usagetraces-anon/main/"
HPCC = "https://raw.githubusercontent.com/alibaba-edu/High-Precision-Congestion-Control/master/traffic_gen/"
SOURCES = {
    "toolagent_trace.jsonl": (MOONCAKE, 1_000_000),
    "conversation_trace.jsonl": (MOONCAKE, 1_000_000),
    "qwen_coder_blksz_16.jsonl": (QWEN, 20_000_001),
    "qwen_traceA_blksz_16.jsonl": (QWEN, 20_000_001),
    "AliStorage2019.txt": (HPCC, 32),
    "FbHdp_distribution.txt": (HPCC, 32),
}


def sha256(path):
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def source_manifest(directory):
    manifest = directory / "SHA256SUMS.txt"
    if not manifest.exists():
        return {}
    return {name: digest for digest, name in
            (line.split(maxsplit=1) for line in manifest.read_text().splitlines() if line.strip())}


def verify(path, expected):
    _, minimum = SOURCES[path.name]
    if not path.is_file() or path.stat().st_size < minimum or not expected:
        return False
    return sha256(path) == expected


def download(directory):
    directory.mkdir(parents=True, exist_ok=True)
    manifest = source_manifest(directory)
    for name, (base, minimum) in SOURCES.items():
        path = directory / name
        if verify(path, manifest.get(name)):
            print(f"Verified {name}", flush=True)
            continue
        with tempfile.NamedTemporaryFile(dir=directory, prefix=f".{name}.") as temporary:
            subprocess.run(["curl", "--fail", "--location", "--retry", "3", "--connect-timeout", "15",
                            "--max-time", "180", "--silent", "--show-error", "-o", temporary.name,
                            base + name], check=True)
            temporary_path = Path(temporary.name)
            with temporary_path.open("rb") as stream:
                start = stream.read(100)
            if temporary_path.stat().st_size < minimum or start.startswith(b"version https://git-lfs"):
                raise ValueError(f"Invalid or truncated trace: {name}")
            manifest[name] = sha256(temporary_path)
            # Keep the temporary file path live until its context manager closes.
            os.link(temporary_path, temporary.name + ".verified")
            os.replace(temporary.name + ".verified", path)
        manifest_path = directory / "SHA256SUMS.txt"
        with tempfile.NamedTemporaryFile(dir=directory, mode="w", delete=False) as stream:
            stream.writelines(f"{digest}  {entry}\n" for entry, digest in sorted(manifest.items()))
        os.replace(stream.name, manifest_path)
        print(f"Downloaded {name} ({path.stat().st_size:,} bytes)", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--directory", type=Path, default=DEFAULT_DIR)
    download(parser.parse_args().directory)


if __name__ == "__main__":
    main()
