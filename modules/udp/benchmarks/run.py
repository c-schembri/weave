"""Run paired loopback trials sequentially and preserve every observation."""
import argparse
import hashlib
import json
import os
import platform
import random
import statistics
import subprocess
from datetime import datetime, timezone
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
CASES = [(size, mode) for size in (64, 1024) for mode in ("serial", "burst", "batch")]
REPETITIONS = 5


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def trial(binary, library, size, mode):
    try:
        result = subprocess.run(
            [binary, library, str(size), mode], capture_output=True, text=True, timeout=4
        )
    except subprocess.TimeoutExpired:
        return {"failure": "process timeout"}
    if result.returncode:
        return {"failure": result.returncode, "stderr": result.stderr, "stdout": result.stdout}
    try:
        sample = json.loads(result.stdout)
        if not (0.4 <= sample["seconds"] < 0.5 and sample["echoes"] > 0
                and 0 < sample["p50_us"] <= sample["p99_us"] < 500000
                and sample["server_mask"] and sample["client_mask"]
                and not sample["server_mask"] & sample["client_mask"]):
            raise ValueError("invalid timing, progress, latency or placement")
        sample["rate"] = sample["echoes"] / sample["seconds"]
        return sample
    except (ValueError, TypeError, KeyError) as error:
        return {"failure": str(error), "stdout": result.stdout}


def summarize(rows, libraries):
    for size, mode in CASES:
        group = [row for row in rows if (row["size"], row["mode"]) == (size, mode)]
        if any("failure" in row for row in group):
            print(size, mode, "INCOMPLETE")
            continue
        for library in libraries:
            samples = [row for row in group if row["library"] == library]
            values = []
            for field in ("rate", "p50_us", "p99_us"):
                metric = [row[field] for row in samples]
                cv = statistics.stdev(metric) / statistics.mean(metric)
                values.append(f"{field}={statistics.median(metric):.2f} CV={cv:.1%}")
            print(size, mode, library, *values)
        rates = {(row["library"], row["repetition"]): row["rate"] for row in group}
        for baseline in libraries:
            if baseline != "weave":
                changes = [rates["weave", i] / rates[baseline, i] - 1 for i in range(REPETITIONS)]
                print(f"  paired vs {baseline}: {statistics.median(changes):+.2%} "
                      f"[{min(changes):+.2%}, {max(changes):+.2%}]")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--before", type=Path, help="Previous Release executable with the same workload")
    args = parser.parse_args()
    binary = args.binary.resolve(strict=True)
    binaries = {"weave": binary, "asio": binary}
    if args.before:
        binaries["before"] = args.before.resolve(strict=True)
    stamp = datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%S.%fZ")
    directory = ROOT / "benchmarks/results/udp" / stamp
    directory.mkdir(parents=True, exist_ok=False)
    print(directory, flush=True)
    sources = {}
    for module in ("core", "io", "udp"):
        for path in (ROOT / "modules" / module).rglob("*"):
            if path.suffix in (".cpp", ".hpp", ".py", ".txt") and "tests" not in path.parts:
                sources[str(path.relative_to(ROOT))] = digest(path)
    metadata = {
        "utc": stamp, "platform": platform.platform(), "cpu": platform.processor(),
        "logical_cpus": os.cpu_count(), "binary": str(binary), "sha256": digest(binary),
        "head": subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=ROOT, text=True).strip(),
        "sources": sources, "repetitions": REPETITIONS, "warmup_ms": 100, "duration_ms": 400,
    }
    if args.before:
        metadata.update(before=str(binaries["before"]), before_sha256=digest(binaries["before"]))
    (directory / "environment.json").write_text(json.dumps(metadata, indent=2), encoding="utf-8")
    rows = []
    rng = random.Random(20261230)
    placement = None
    with (directory / "samples.jsonl").open("x", encoding="utf-8") as evidence:
        for repetition in range(REPETITIONS):
            for size, mode in rng.sample(CASES, len(CASES)):
                for library in rng.sample(list(binaries), len(binaries)):
                    row = dict(repetition=repetition, library=library, size=size, mode=mode)
                    backend = "weave" if library == "before" else library
                    row.update(trial(binaries[library], backend, size, mode))
                    if "failure" not in row:
                        current = row["server_mask"], row["client_mask"]
                        if placement is None:
                            placement = current
                        if current != placement:
                            row["failure"] = "placement changed"
                    rows.append(row)
                    print(json.dumps(row), file=evidence, flush=True)
                    if "failure" in row:
                        print(row, flush=True)
            print(f"Block {repetition + 1}/{REPETITIONS} complete", flush=True)
    summarize(rows, binaries)
    return int(any("failure" in row for row in rows))


if __name__ == "__main__":
    raise SystemExit(main())
