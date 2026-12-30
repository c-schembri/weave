"""Summarize complete matrix evidence without dropping failures or outliers."""
import argparse
from collections import defaultdict
import json
import math
from pathlib import Path
from statistics import median

from matrix import TRANSFERS


def read_report(lines):
    rows = map(json.loads, lines)
    meta = next(rows)
    if meta["smoke"] or meta["repetitions"] != 5:
        raise ValueError("not a five-repetition measurement")
    workers = set(map(int, meta["server_masks"]))
    if (1 not in workers or workers & set(meta["unavailable"]) or
            workers | set(meta["unavailable"]) != {1, 2, 4, 8, 16, 32}):
        raise ValueError("missing core plan")
    clients = meta["client_mask"]
    if clients.bit_count() != 4:
        raise ValueError("wrong client budget")
    for cores, placement in meta["server_masks"].items():
        if (len(set(placement)) != int(cores) or len(placement) != int(cores)
                or any(mask <= 0 or mask.bit_count() != 1 or mask & clients for mask in placement)):
            raise ValueError("invalid server placement")
    expected = set()
    for version in (1, 2):
        for client in ("before", "current", "curl", "go", "dotnet", "python"):
            if version == 1 or client != "python":
                expected.add(("client", version, 1, client))
        for count in workers:
            for server in ("before", "current", "go"):
                expected.add(("server", version, count, server))
    batch = meta.get("batch", False)
    variant = meta.get("variant")
    transfer = TRANSFERS.get(variant)
    paired = meta.get("before_pair", False)
    crossed = meta.get("crossed", False)
    # Only the original transfer cases predate the two-endpoint baseline.
    legacy = variant in ("tls32", "tcp64k", "tls64k")
    if ((variant not in (None, "wide") and not transfer) or (batch and variant)
            or (transfer and not legacy and not paired) or (paired and not transfer)):
        raise ValueError("invalid workload selection")
    if (not isinstance(crossed, bool) or (crossed and not (variant or "").startswith("stream-"))
            or (variant in ("stream-tcp4m", "stream-tls4m") and not crossed)):
        raise ValueError("invalid streaming endpoint comparison")
    if batch:
        expected = {("batch", 2, 1, name) for name in ("before", "current", "curl", "go", "dotnet")}
    elif variant == "wide":
        expected = {("wide", v, n, name) for role, v, n, name in expected if role == "server"}
    elif variant:
        expected = {(variant, v, n, name) for role, v, n, name in expected
                    if role == "client" and name != "python"}
        if paired:
            expected.update((variant, v, 1, "before_pair") for v in (1, 2))
        if crossed:
            expected.update((variant, v, 1, "current_on_before") for v in (1, 2))
    groups = defaultdict(dict)
    for row in rows:
        key = row["role"], row["http"], row["server_cores"], row["peer"]
        rep = row["repetition"]
        if "error" in row:
            raise ValueError(f"failed sample {key} #{rep}: {row['error']}")
        if key not in expected or rep in groups[key] or rep not in range(1, 6):
            raise ValueError(f"unexpected or duplicate sample {key} #{rep}")
        workload = (512, 4096, 1) if key[0] == "client" else (128, 1024, 16)
        size, secure = 32, False
        if batch:
            workload = (32, 512, 1)
        elif transfer:
            size, secure, warmup, iterations = transfer
            workload = (warmup, iterations, 1)
        elif variant == "wide":
            workload = (32, 256, 64)
        if row.get("streaming", False) != key[0].startswith("stream-"):
            raise ValueError("wrong body delivery mode")
        if row.get("tls", False) != secure or row.get("size", 32) != size:
            raise ValueError("wrong transport or response size")
        if row.get("width", 1) != (16 if batch else 1):
            raise ValueError("unexpected wave width")
        if (row["warmup"], row["iterations"], row["lanes"]) != workload:
            raise ValueError("mixed workloads")
        if not all(math.isfinite(row[k]) and row[k] > 0 for k in ("req_s", "p50_us", "p99_us")):
            raise ValueError("invalid measurement")
        if row["p50_us"] > row["p99_us"]:
            raise ValueError("invalid quantiles")
        groups[key][rep] = row
    if set(groups) != expected or any(len(group) != 5 for group in groups.values()):
        raise ValueError("incomplete measurement")
    return groups


def compare(current, baseline):
    changes = [100 * (current[i]["req_s"] / baseline[i]["req_s"] - 1) for i in baseline]
    rate = median(v["req_s"] for v in current.values())
    previous = median(v["req_s"] for v in baseline.values())
    return round(100 * (rate / previous - 1), 2), [round(f(changes), 2) for f in (min, max)]


def summarize(groups):
    for key in sorted(groups):
        role, http, cores, peer = key
        ref = groups[role, http, cores, "current"]
        samples = groups[key]
        row = dict(role=role, http=http, cores=cores, peer=peer)
        for metric in ("req_s", "p50_us", "p99_us"):
            values = [sample[metric] for sample in samples.values()]
            row[metric] = [round(f(values), 2) for f in (median, min, max)]
        if role in TRANSFERS:
            factor = TRANSFERS[role][0] / (1024 * 1024)
            row["mib_s"] = [round(rate * factor, 2) for rate in row["req_s"]]
        row["current_vs_peer_pct"], row["paired_range_pct"] = compare(ref, samples)
        # Mixed pairs change just one endpoint relative to the old pair.
        if peer in ("before", "current_on_before") and (role, http, cores, "current_on_before") in groups:
            baseline = groups[role, http, cores, "before_pair"]
            row["vs_before_pair_pct"], row["vs_before_pair_range_pct"] = compare(samples, baseline)
        yield row


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("evidence", type=Path)
    with parser.parse_args().evidence.open(encoding="utf-8") as stream:
        for item in summarize(read_report(stream)):
            print(json.dumps(item))
