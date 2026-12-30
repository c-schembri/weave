# UDP Benchmarks

Weave against Asio 1.36.0 on loopback, on one machine. **In short:** batching helps, most of all when
sending equal packets to one peer on Linux. At the highest rates, both libraries lose packets.

## Results

2026-12-30, Ryzen 9 9900X, WSL2 (kernel 6.18.58.1, GCC 15.2, liburing 2.14), Release. Medians of five
400 ms runs with one server core and two client cores. The builds were local snapshots based on
`0c0f6a1`.

Weave / Asio in every paired column.

### Linux Mixed Clients

32 clients sending 64 to 1,024 bytes. This is the more realistic test.

| Target/s | Actually sent/s | Echoed/s | Loss % | P99 us |
| ---: | ---: | ---: | ---: | ---: |
| 50k | 49,863 / 49,787 | 49,863 / 49,787 | 0 / 0 | 135 / 204 |
| 160k | 156,040 / 155,447 | 155,865 / 154,847 | 0 / 0 | 318 / 538 |
| 400k | 374,802 / 378,572 | 292,375 / 266,187 | 20.47 / 29.25 | 912 / 1,053 |

At 400k, Weave echoed more in all five runs (5% to 15%), but neither kept up. P99 varied too much to call.

### Linux Segmented Sends

One client, 64-byte packets, 16 at a time. Weave can hand equal packets to the kernel in one call here.

| Target/s | Echoed/s | Loss % | P99 us |
| ---: | ---: | ---: | ---: |
| 50k | 49,720 / 49,740 | 0 / 0 | 99 / 438 |
| 160k | 142,577 / 130,270 | 0 / 7.60 | 95 / 1,640 |
| 400k | 269,262 / 132,275 | 1.01 / 52.18 | 894 / 1,829 |

The sender only reached about 272,000/s at the 400k target. Don't expect this gain with mixed peers or
packet sizes.

### Other Findings

- **Windows, 90k target:** 69,625 echoes/s for Weave and 68,538 for Asio, with about 20% loss each.
- **io_uring multishot:** no consistent gain, so it stays optional.
- **Kernel receive merging (GRO):** cut 1,024 reads to 132 for segmented sends, but saved nothing for
  ordinary traffic. Weave doesn't use it.

Older results and the change from each optimization are in
[Git history](https://github.com/c-schembri/weave/blob/c361e4b/modules/udp/benchmarks/README.md).

## Pressure Test

Sends at a fixed rate, whether or not the server keeps up. Use a quiet machine.

Linux:

```sh
cmake --preset linux-release -B build/udp-bench -DWEAVE_MODULES=udp -DWEAVE_BUILD_TESTS=OFF -DWEAVE_BUILD_EXAMPLES=OFF -DWEAVE_BUILD_BENCHMARKS=ON -DWEAVE_BENCHMARK_SUITE=udp
cmake --build build/udp-bench --config Release --target weave_udp_pressure --parallel 1
python3 -B modules/udp/benchmarks/pressure.py build/udp-bench/Release/weave_udp_pressure
```

Windows:

```sh
cmake --preset windows -B build/udp-bench -DWEAVE_MODULES=udp -DWEAVE_BUILD_TESTS=OFF -DWEAVE_BUILD_EXAMPLES=OFF -DWEAVE_BENCHMARK_SUITE=udp
cmake --build build/udp-bench --config Release --target weave_udp_pressure --parallel 1
python -B modules/udp/benchmarks/pressure.py build/udp-bench/Release/weave_udp_pressure.exe
```

| Option | Effect |
| --- | --- |
| `--mixed` | 32 clients with mixed packet sizes |
| `--batch-only` | Only the batched servers |
| `--before old-binary` | Also run an older build with the same workload |
| `--multishot` | Compare multishot receives; Linux only |
| `--profile` | Count allocations, using a `WEAVE_PROFILE_RUNTIME=ON` build. Not for timing |

- `native` rows are bare-bones servers for reference. They don't support Weave's cancellation or
  scheduling.
- Compare the rate actually sent, the echoes and the loss together.
- P99 covers only packets that came back.

`weave_udp_pressure gro-probe` runs the receive-merging check on Linux.

## Echo Test

Waits for replies before sending more. Windows only:

```sh
cmake --build build/udp-bench --config Release --target weave_udp_compare --parallel 1
python modules/udp/benchmarks/run.py build/udp-bench/Release/weave_udp_compare.exe
```

It runs one packet at a time, bursts of 16, and bursts of 16 with batching. `--before old-binary` also
works here.

Raw output goes to `benchmarks/results/udp/`. Keep failed samples, and never rerun single ones.
