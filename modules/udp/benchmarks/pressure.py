"""Single-server UDP load diagnostic, one process at a time."""
import argparse
from datetime import datetime, timezone
import json
from pathlib import Path
import platform
import random
import statistics
import subprocess
import sys

from run import REPETITIONS, ROOT, digest


CLIENTS = 32
SIZES = [64, 128, 256, 512, 1024]


def trial(binary, backend, rate, profile, mixed=False):
    try:
        result = subprocess.run(
            [binary, backend, str(rate)] + (["mixed"] if mixed else []), capture_output=True, text=True, timeout=5
        )
    except subprocess.TimeoutExpired:
        return {"failure": "process timeout"}
    if result.returncode:
        return {"failure": result.returncode, "stderr": result.stderr, "stdout": result.stdout}
    try:
        row = json.loads(result.stdout)
        if not (0.4 <= row["seconds"] < 0.5 and 0 < row["received"] <= row["sent"] <= rate * 0.4
                and len(set(row["cpus"])) == 3 and 0 < row["p50_us"] <= row["p99_us"]
                and ("frames" in row) == profile):
            raise ValueError("invalid observation or wrong instrumentation mode")
        if mixed:
            counts = row["per_client"]
            if (row["clients"] != CLIENTS or row["sizes"] != SIZES or "server_replies" not in row
                    or not isinstance(counts, list) or len(counts) != CLIENTS
                    or sum(counts) != row["received"]
                    or any(type(n) is not int or not 0 <= n <= (row["sent"] + CLIENTS - 1 - i) // CLIENTS
                           for i, n in enumerate(counts))):
                raise ValueError("invalid mixed-client observation")
        elif "clients" in row:
            raise ValueError("unexpected mixed-client observation")
        row["offered"] = row["sent"] / row["seconds"]
        row["goodput"] = row["received"] / row["seconds"]
        row["loss_pct"] = 100 * (row["sent"] - row["received"]) / row["sent"]
        if "server_replies" in row:
            replies = row["server_replies"]
            if not isinstance(replies, int) or not row["received"] <= replies <= row["sent"]:
                raise ValueError("inconsistent server reply count")
            # Same denominator so these add up to end-to-end loss.
            row["request_loss_pct"] = 100 * (row["sent"] - replies) / row["sent"]
            row["reply_loss_pct"] = 100 * (replies - row["received"]) / row["sent"]
        row["cycles_per_echo"] = row["cycles"] / row["received"] if row["cycles"] else None
        # Windows thread time is too coarsely quantized in short samples.
        row["ns_per_echo"] = None if sys.platform == "win32" else row["server_ns"] / row["received"]
        return row
    except (TypeError, ValueError, KeyError) as error:
        return {"failure": str(error), "stdout": result.stdout}


def summarize(rows, profile):
    for target, backend in sorted(set((r["target"], r["backend"]) for r in rows)):
        samples = [r for r in rows if r["target"] == target and r["backend"] == backend]
        if any("failure" in row for row in samples):
            print(target, backend, "INCOMPLETE")
            continue
        if profile:
            for row in samples:
                print(backend, target, "sizes", row["frame_bytes"], "heap", row["heap_allocations"],
                      "frames/echo", round(row["frames"] / row["received"], 3),
                      "callbacks/echo", round(row["callbacks"] / row["received"], 3),
                      "loss%", round(row["loss_pct"], 3))
            continue
        fields = []
        for key in ("offered", "goodput", "loss_pct", "request_loss_pct", "reply_loss_pct",
                    "cycles_per_echo", "ns_per_echo", "p99_us"):
            values = [row.get(key) for row in samples]
            if None in values:
                fields.append(f"{key}=N/A")
                continue
            avg = statistics.mean(values)
            cv = statistics.stdev(values) / avg if avg and len(values) > 1 else 0
            fields.append(f"{key}={statistics.median(values):.2f}({cv:.1%})")
        print(target, backend, *fields)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--profile", action="store_true")
    parser.add_argument("--before", type=Path, help="Replay a preserved pre-change pressure executable")
    modes = parser.add_mutually_exclusive_group()
    modes.add_argument("--multishot", action="store_true", help="Compare Linux batch paths only")
    modes.add_argument("--batch-only", action="store_true", help="Compare default batching against Asio")
    modes.add_argument("--mixed", action="store_true", help="32 peers, variable sizes, batch echo vs Asio")
    args = parser.parse_args()
    binary = args.binary.resolve(strict=True)
    profile = args.profile
    if args.before and profile:
        parser.error("profiling cannot be combined with timing comparisons")
    linux = sys.platform.startswith("linux")
    if args.multishot and (not linux or profile):
        parser.error("multishot measurements require a non-profile Linux build")
    if (args.batch_only or args.mixed) and profile:
        parser.error("batch comparisons require a non-profile build")
    rates = (50000, 160000, 400000) if linux else (30000, 90000, 180000)
    backends = ("single", "weave") if profile else ("single", "weave", "asio", "native")
    if args.before:
        backends = ("before_single", "single", "asio_single", "before_weave", "weave", "asio")
    if args.multishot:
        backends = (("before_weave",) if args.before else ()) + ("weave", "multi", "asio")
    if args.batch_only or args.mixed:
        backends = (("before_weave",) if args.before else ()) + ("weave", "asio")
    repetitions = 1 if profile else REPETITIONS
    stamp = datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%S.%fZ")
    directory = ROOT / "benchmarks/results/udp" / stamp
    directory.mkdir(parents=True, exist_ok=False)
    print(directory, flush=True)
    metadata = {
        "utc": stamp, "platform": platform.platform(), "binary": str(binary),
        "head": subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=ROOT, text=True).strip(),
        "sha256": digest(binary), "backends": backends, "profile": profile, "rates": rates, "repetitions": repetitions,
        "native": "multishot" if linux else "rio", "bytes": SIZES if args.mixed else 64, "duration_ms": 400,
        "clients": CLIENTS if args.mixed else 1,
        "sources": {file.name: digest(file) for file in Path(__file__).parent.iterdir()
                    if file.suffix in (".cpp", ".hpp", ".py", ".txt")},
    }
    if args.before:
        metadata.update(before=str(args.before.resolve()), before_sha256=digest(args.before))
    (directory / "environment.json").write_text(json.dumps(metadata, indent=2), encoding="utf-8")
    rows = []
    rng = random.Random(20261230)
    placement = None
    with (directory / "samples.jsonl").open("x", encoding="utf-8") as evidence:
        for block in range(repetitions):
            for target in rng.sample(rates, len(rates)):
                for backend in rng.sample(backends, len(backends)):
                    row = dict(block=block, backend=backend, target=target)
                    selected = args.before.resolve() if backend.startswith("before_") else binary
                    row.update(trial(selected, backend.removeprefix("before_"), target, profile, args.mixed))
                    if "failure" not in row:
                        placement = placement or row["cpus"]
                        if placement != row["cpus"]:
                            row["failure"] = "placement changed"
                    rows.append(row)
                    print(json.dumps(row), file=evidence, flush=True)
                    if "failure" in row:
                        print(row, flush=True)
            print(f"Block {block + 1}/{repetitions} complete", flush=True)
    summarize(rows, profile)
    return int(any("failure" in row for row in rows))


if __name__ == "__main__":
    raise SystemExit(main())
