# Runtime Scaling

How throughput grows with more server cores, for Weave, Asio 1.36.0 and Tokio 1.53.2 on Windows.
**In short:** there is no overall winner. Asio led at two and four cores, Weave at eight.

- [Results](#results)
- [What it measures](#what-it-measures)
- [Run it](#run-it)
- [Compare two builds](#compare-two-builds)
- [Publish results](#publish-results)
- [Trace a stall](#trace-a-stall)

## Results

2026-10-06, Ryzen 9 9900X, Windows, source `dd0d265`, compared with `606a343`. Echoes per second with
1,024 clients sending 1 KiB. Medians of seven two-second runs, with four cores set aside for the clients.

| Server cores | Weave before | Weave after | Change | Asio | Tokio | Weave variation (CV) | Clients at their limit |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: | --- |
| 1 | 50,151 | 49,998 | -0.5% | 49,739 | 47,367 | 1.2% | |
| 2 | 94,858 | 94,554 | -0.4% | 102,202 | 83,494 | 1.1% | |
| 4 | 165,161 | 163,639 | -0.2% | 185,469 | 126,276 | 0.9% | Asio |
| 8 | 209,353 | 210,022 | +0.5% | 174,586 | 142,542 | 0.6% | Weave (both), Asio |

- Changes are medians of paired runs, so they can differ slightly from the columns beside them. These are
  mostly noise.
- Where the clients were at their limit, the server might have gone faster.
- 16 and 32 cores need a bigger machine.

[All results and raw data](https://github.com/c-schembri/weave/releases/tag/benchmarks-20261006-182604)
cover the other workloads too.

### Shared Completion Port

The optional shared port, compared with the old default:

| Server cores | Throughput | Server cycles per echo | P99 | P99.9 |
| ---: | ---: | ---: | ---: | ---: |
| 1 | +0.3% | -0.3% | +0.2% | -0.8% |
| 2 | +5.1% | -2.3% | -4.4% | -6.5% |
| 4 | +12.3% | -4.4% | -8.8% | -8.7% |
| 8 | **-18.2%** | -14.4% | +20.1% | +13.1% |

It helped at four cores and hurt at eight, so it stays off by default. The change also includes other
runtime work between the two builds.

## What It Measures

| Workload | Connections | Message | Extra server work |
| --- | ---: | ---: | --- |
| Small frames | 1,024 | 1 KiB | None |
| Many connections | 4,096 | 1 KiB | None |
| Large frames | 256 | 64 KiB | None |
| Uneven work | 1,024 | 1 KiB | CPU work on every eighth connection |

- One worker per physical core. Clients always get the same four cores.
- Each connection waits for its reply before sending again, and every byte is checked.
- Libraries run one at a time, in random order.

This is loopback traffic between programs on one machine. It doesn't predict internet speed or the latency
of a real service.

**When not to trust a number:** the report flags throughput that varies by more than 10%, P99 by more than
25%, and clients using 90% or more of their cores. Noisy P99 doesn't make steady throughput wrong. Windows
CPU times can read zero, so don't use them to rank.

## Run It

You need Visual Studio 2022, Python 3.11+ and Rust. The full run measures for about 11 minutes, plus setup,
and stops itself after 35 minutes.

```sh
cmake --preset windows-runtime-bench
cmake --build --preset runtime-bench --parallel 4
rustup run 1.94.0 cargo build --release --locked --manifest-path modules/tcp/benchmarks/tokio/Cargo.toml --target-dir build/tokio
python modules/runtime/benchmarks/tools/bench_scaling.py run
```

Close other programs first. Results go to a new folder in `benchmarks/results/`.

To check that it works, without measuring:

```sh
python modules/runtime/benchmarks/tools/bench_scaling.py run --smoke --duration-ms 100 --repetitions 1 --warmup-ms 50 --timeout-seconds 120
```

## Compare Two Builds

Keep the old server program and the `environment.json` from its run. Both builds are then measured
together:

```sh
python modules/runtime/benchmarks/tools/bench_scaling.py run --before-binary build/runtime-before/Release/weave_runtime_server.exe --before-evidence benchmarks/results/scaling-TIMESTAMP/environment.json --shared-candidate --timeout-seconds 2700
```

`--shared-candidate` also measures the shared completion port. This takes about 19 minutes plus setup.

## Publish Results

Commit your changes before measuring, then package the results:

```sh
python modules/runtime/benchmarks/tools/bench_scaling.py package --directory benchmarks/results/scaling-TIMESTAMP --output benchmarks/results/runtime-scaling.zip --evidence-url https://github.com/c-schembri/weave/releases/tag/benchmarks-TIMESTAMP
```

Upload the ZIP to a GitHub prerelease, and link it from the results above.

- Keep every sample. Never rerun or drop single ones.
- A complete run that failed can be packaged with `--diagnostic`, which labels it as failed.

## Trace A Stall

Tracing records what each worker does. It slows things down, so never use it for timing.

1. Build with `WEAVE_TRACE_RUNTIME=ON`.
2. Set `WEAVE_TRACE_DIRECTORY` to an existing folder.
3. Run the program until it exits, then:

```sh
python modules/runtime/benchmarks/tools/trace_runtime.py benchmarks/results/trace-DIRECTORY --output benchmarks/results/trace-DIRECTORY/analysis.json
```

Each thread keeps only its last 262,144 events. A worker waiting for I/O isn't necessarily stalled.

One old run had an unexplained 5.8-second stall. It hasn't happened again, but its cause was never found.
The [data is available](https://github.com/c-schembri/weave/releases/tag/benchmarks-20261006-172307).
