"""Serial, native Windows HTTP client and sharded server comparison."""
import argparse
from contextlib import ExitStack
from hashlib import file_digest
import json
import math
import os
from pathlib import Path
import random
import subprocess
import sys
import time

from affinity import launch

HERE = Path(__file__).resolve().parent
COUNTS = (1, 2, 4, 8, 16, 32)
CLIENT_CORES = 4
LANES = 16
SEED = 712
# Response bytes, TLS, warmup and timed requests per persistent connection.
TRANSFERS = {
    "tcp32": (32, False, 128, 1024),
    "tls32": (32, True, 128, 1024),
    "tcp64k": (65536, False, 128, 1024),
    "tls64k": (65536, True, 128, 1024),
    "tcp1m": (1048576, False, 16, 128),
    "tls1m": (1048576, True, 16, 128),
    "tcp4m": (4194304, False, 16, 128),
    "tls4m": (4194304, True, 16, 128),
    "stream-tcp1m": (1048576, False, 16, 128),
    "stream-tls1m": (1048576, True, 16, 128),
    "stream-tcp4m": (4194304, False, 16, 128),
    "stream-tls4m": (4194304, True, 16, 128),
}


def topology(binary):
    masks = {}
    unavailable = []
    clients = None
    for n in COUNTS:
        raw = subprocess.check_output([binary, "masks", str(n), str(CLIENT_CORES)], text=True)
        server, client = map(int, raw.split())
        if not server and not client:
            unavailable.append(n)
            continue
        if (server.bit_count() != n or client.bit_count() != CLIENT_CORES or
                server & client or clients not in (None, client)):
            raise ValueError("inconsistent topology")
        clients = client
        masks[n] = [1 << i for i in range(server.bit_length()) if server & (1 << i)]
    if 1 not in masks:
        raise ValueError("not enough cores")
    return masks, clients, unavailable


def schedule(counts, repetitions, batch=False, variant=None):
    rng = random.Random(SEED)
    for rep in range(1, repetitions + 1):
        if batch:
            peers = ["before", "current", "curl", "go", "dotnet"]
            rng.shuffle(peers)
            for peer in peers:
                yield rep, 2, 0, peer
            continue
        sizes = counts if variant == "wide" else (0,) if variant else (0, *counts)
        groups = [(v, n) for v in (1, 2) for n in sizes]
        rng.shuffle(groups)
        for version, servers in groups:
            if servers:
                peers = ["before", "current", "go"]
            else:
                peers = ["before", "current", "curl", "go", "dotnet"]
                if variant in TRANSFERS:
                    peers.append("before_pair")
                    if variant.startswith("stream-"):
                        peers.append("current_on_before")
                if version == 1 and not variant:
                    peers.append("python")
            rng.shuffle(peers)
            for peer in peers:
                yield rep, version, servers, peer


def sample(exes, masks, clients, version, servers, peer, smoke, batch, variant=None):
    single = not servers
    lanes = 1 if single else 64 if variant == "wide" else LANES
    workers = servers or 1
    if lanes % workers:
        raise ValueError("load cannot be distributed evenly")
    transfer = variant in TRANSFERS
    streaming = transfer and variant.startswith("stream-")
    size, secure = 32, False
    if transfer:
        size, secure, warm, count = TRANSFERS[variant]
    elif variant == "wide":
        warm, count = 32, 256
    elif batch:
        warm, count = 32, 512
    else:
        warm, count = (512, 4096) if single else (128, 1024)
    if smoke:
        warm, count = 8, 100
    width = 16 if batch else 1
    timing = [str(warm), str(count)]
    server = "current" if single else peer
    client = peer if single else "go"
    if peer == "before_pair":
        client = server = "before"
    elif peer == "current_on_before":
        client, server = "current", "before"
    server_env = dict(os.environ, GOMAXPROCS="1")
    client_mask = clients & -clients if single else clients
    client_env = dict(os.environ, GOMAXPROCS=str(client_mask.bit_count()),
                      DOTNET_PROCESSOR_COUNT=str(client_mask.bit_count()), DOTNET_TieredCompilation="0")
    with ExitStack() as stack:
        ports, processes = [], []
        ca = "-"
        for mask in masks[workers]:
            command = [exes[server], "server", str(version), str(lanes // workers),
                       str(warm * width), str(count * width)]
            if transfer:
                command += [str(size), "tls" if secure else "-"]
                if streaming:
                    command.append("stream")
            proc = stack.enter_context(launch(command, server_env, mask))
            port = proc.stdout.readline().strip()
            if not port.isdecimal() or not 0 < int(port) <= 65535:
                raise RuntimeError("listener did not announce its port")
            if secure:
                ca = proc.stdout.readline().strip()
                if not ca or not Path(ca).is_file():
                    raise RuntimeError("server did not provide its fixture CA")
            ports.append(port)
            processes.append(proc)

        targets = ",".join(ports * (lanes // workers))
        if client == "dotnet":
            command = [exes[client], str(version), targets, *timing]
            if batch or transfer:
                command.append(str(width))
        elif client == "python":
            command = [sys.executable, exes[client], targets, *timing]
        else:
            role = "curl" if client == "curl" else "client"
            if batch:
                role = "multi" if client == "curl" else "batch"
            command = [exes[client], role, str(version), targets, *timing]
        if transfer:
            command += [str(size), ca]
            if streaming:
                command.append("stream")
        with launch(command, client_env, client_mask) as load:
            data, _ = load.communicate(timeout=25)
            if load.returncode:
                raise RuntimeError(f"client exited {load.returncode}")
        for proc in processes:
            if server == "go":
                proc.stdin.write("done\n")
                proc.stdin.flush()
            if proc.wait(timeout=5):
                raise RuntimeError(f"server exited {proc.returncode}")
        rate, median, tail = map(float, data.split())
        if not all(math.isfinite(v) and v > 0 for v in (rate, median, tail)) or median > tail:
            raise ValueError(f"bad measurement: {data!r}")
        return dict(req_s=rate, p50_us=median, p99_us=tail, warmup=warm, iterations=count,
                    lanes=lanes, width=width, size=size, tls=secure, streaming=streaming)


def digest(path):
    with path.open("rb") as stream:
        return file_digest(stream, "sha256").hexdigest()


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("build", type=Path)
    parser.add_argument("out", type=Path)
    parser.add_argument("--smoke", action="store_true")
    modes = parser.add_mutually_exclusive_group()
    modes.add_argument("--variant", choices=(*TRANSFERS, "wide"))
    modes.add_argument("--batch", action="store_true", help="HTTP/2 waves of 16 on a single connection")
    args = parser.parse_args()
    root = args.build.resolve()
    exes = {name: root / name / "Release/http_compare.exe" for name in ("before", "current")}
    exes.update(curl=exes["current"], go=root / "nethttp.exe", dotnet=root / "client/Client.exe",
                python=HERE / "peers/stdlib.py")
    masks, clients, unavailable = topology(exes["current"])
    hashes = {name: digest(path) for name, path in exes.items()}
    hashes["libcurl"] = digest(exes["current"].with_name("libcurl-x64.dll"))
    hashes["dotnet_impl"] = digest(exes["dotnet"].with_suffix(".dll"))
    for name in ("before", "current"):
        hashes[name + "_archive"] = digest(root / (name + "-install/lib/weave_http.lib"))
        hashes[name + "_tls_archive"] = digest(root / (name + "-install/lib/weave_tls.lib"))
        hashes[name + "_tls_stream"] = digest(root / (name + "-install/include/weave/tls/stream.hpp"))
    repetitions = 1 if args.smoke else 5
    args.out.parent.mkdir(parents=True, exist_ok=True)
    failures = 0
    with args.out.open("x", encoding="utf-8") as out:
        print(json.dumps(dict(server_masks=masks, client_mask=clients, unavailable=unavailable, seed=SEED,
                              hashes=hashes, smoke=args.smoke, batch=args.batch, variant=args.variant,
                              before_pair=args.variant in TRANSFERS, repetitions=repetitions,
                              crossed=(args.variant or "").startswith("stream-"))), file=out, flush=True)
        for rep, version, servers, peer in schedule(masks, repetitions, args.batch, args.variant):
            row = dict(repetition=rep, http=version, server_cores=servers or 1,
                       role=args.variant or ("batch" if args.batch else "server" if servers else "client"), peer=peer)
            try:
                row.update(sample(exes, masks, clients, version, servers, peer, args.smoke, args.batch, args.variant))
            except (OSError, RuntimeError, ValueError, subprocess.SubprocessError) as error:
                row["error"] = str(error)
                failures += 1
                print(row, file=sys.stderr, flush=True)
            print(json.dumps(row), file=out, flush=True)
            time.sleep(0.05)
    return int(failures != 0)


if __name__ == "__main__":
    raise SystemExit(main())
