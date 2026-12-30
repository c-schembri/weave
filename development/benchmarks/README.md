# Benchmarks

Benchmarks are run by hand on a quiet machine. CI never runs them.

**Results:** [runtime scaling](../../modules/runtime/benchmarks/README.md),
[HTTP](../../modules/http/benchmarks/README.md), [PostgreSQL](../../modules/postgres/benchmarks/README.md) and
[UDP](../../modules/udp/benchmarks/README.md).

## Run The TCP And Task Suite

```sh
cmake --preset windows
cmake --build --preset release --target weave_bench --parallel 4
python development/benchmarks/tools/bench.py
```

To run part of it for longer:

```sh
python development/benchmarks/tools/bench.py --filter "Bulk|ManyConnections" --seconds 1 --repetitions 5
```

The default is five repetitions of at least 0.5 seconds, in random order.

| Workload | What it times |
| --- | --- |
| Serial echo | One connection, one message at a time: 64 B, 1 KiB and 64 KiB |
| Bulk | 1 and 8 MiB echoed in both directions at once |
| Concurrent | One round trip on each of 8 or 32 connections |
| Multicore TCP | 32 connections spread over several workers |
| Many connections | 1,024 connections, 32 round trips of 1 KiB each |
| Balanced and skewed CPU | Scheduling of even and uneven CPU work |
| Task chains | Nested tasks 1, 8 and 64 deep |

Weave is compared with Asio 1.36.0, libuv 1.53.0 and uSockets 7a7c820. These are downloaded only for
benchmarks. On Windows, uSockets runs on libuv.

## Whole-System Check

`run_concurrent_gate.py` looks for regressions in throughput, CPU use and latency under steady traffic.
It stops after five minutes.

```sh
cmake --build --preset release --target weave_concurrent --parallel 4
python development/benchmarks/tools/run_concurrent_gate.py --help
```

To compare one shared IOCP port with one per worker:

```sh
python modules/runtime/benchmarks/tools/bench_iocp.py --isolate-cpus
```

## Reading The Numbers

- Everything runs over loopback, and clients wait for each reply. That says little about internet
  traffic or a server's maximum capacity.
- Bytes per second count both directions.
- For multicore cases use `real_time`. The CPU counters miss some workers.
- Repetition spread is not P99 latency.
- Libraries are used the way their own users would use them, so this compares APIs, not identical work.

## Publishing Results

- Compare Release builds with matching settings.
- Keep every sample, including failures and outliers. Never rerun just the bad ones.
- Call a noisy comparison inconclusive.
- Raw output goes in `benchmarks/results/`, which Git ignores. Attach evidence to a GitHub release.

## Finding Out Why

Build with `WEAVE_PROFILE_RUNTIME=ON` to count frame allocations and socket calls, or
`WEAVE_TRACE_RUNTIME=ON` to [record a trace](../../modules/runtime/benchmarks/README.md#trace-a-stall).
Both slow the program down, so never use them for timing. `WEAVE_RECYCLE_FRAMES=OFF` turns off frame
reuse, for diagnosis only.
