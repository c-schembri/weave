# UDP Loopback Comparison

Local Windows opt-in. Run from the repository root on an idle machine with at
least two available physical cores. Only the UDP target and pinned Asio are needed.

```sh
cmake --preset windows -B build/udp-bench -DWEAVE_MODULES=udp -DWEAVE_BUILD_TESTS=OFF -DWEAVE_BUILD_EXAMPLES=OFF -DWEAVE_BENCHMARK_SUITE=udp
cmake --build build/udp-bench --config Release --target weave_udp_compare --parallel 1
python modules/udp/benchmarks/run.py build/udp-bench/Release/weave_udp_compare.exe
```

One coroutine echo server and a common blocking Winsock client use separate fixed
physical cores. Each sample uses a fresh process and persistent IPv4 loopback
sockets, with a 100 ms warmup followed by 400 ms of measurement. Each of five
blocks shuffles the workloads and pairs Weave with Asio in randomized order.
Pass `--before path/to/previous.exe` to replay a preserved Release binary with
the same workload inside every block. The runner records both executable hashes
and reports median within-block throughput changes, with the full change range.

- Serial: send one datagram and wait for its echo.
- Burst: send 16 datagrams, validate all 16 replies, then repeat. The server
  issues one asynchronous receive and one asynchronous send per packet.
- Batch: same 16-packet client. Both servers await the first receive, drain up
  to 15 more immediately available datagrams, then send the replies using an
  asynchronous first send and nonblocking follow-ups. Asio implements the same
  policy explicitly. A batch need not contain all 16 packets.

The client checks every byte, rejects duplicate or missing sequence numbers
and accepts reordering inside each burst. Rate is validated echoes per second,
not combined packets in both directions. RTT starts before each individual send
and ends at its client receive. Burst RTT includes client-side queueing while
sending the remaining datagrams. Report medians of per-run rates and percentiles,
with sample CV by metric. Do not infer server capacity or network latency from
this short, closed-loop comparison.

Raw samples and failures are retained under `benchmarks/results/udp/` in a new
directory per run. A failed sample marks its workload incomplete; never retry
individual samples to improve the results.

## Open-loop pressure

The separate `weave_udp_pressure` target is available on Windows and Linux.
Use the same Windows configure command above, or use this Linux configuration
with a modern liburing supporting buffer rings (tested with 2.14):

```sh
cmake --preset linux-release -B build/udp-bench -DWEAVE_MODULES=udp -DWEAVE_BUILD_TESTS=OFF -DWEAVE_BUILD_EXAMPLES=OFF -DWEAVE_BUILD_BENCHMARKS=ON -DWEAVE_BENCHMARK_SUITE=udp
cmake --build build/udp-bench --config Release --target weave_udp_pressure --parallel 1
python3 -B modules/udp/benchmarks/pressure.py build/udp-bench/Release/weave_udp_pressure
```

On Windows use `python` and append `.exe`. Run locally on a quiet machine.
The runner uses one server core and separate fixed sender and receiver cores
as exposed by the OS. A VM cannot guarantee host placement. Five shuffled
blocks run sequentially. By default each process sends sequenced 64-byte IPv4 loopback
datagrams for 400 ms, skipping missed pacing slots. It drains for 40 ms before
the stop packet. Target rates are 30/90/180k on Windows, 50/160/400k on Linux.
Always compare **actual** offered rates, validated echoes/s and loss together.
Loss is end-to-end. Weave and Asio also count completed server replies.
`request_loss_pct` counts sends without a server reply and `reply_loss_pct`
counts server replies missing at the client, both divided by client sends.
Neither identifies a particular kernel drop point. The split is unavailable
for the standalone native controls and older binaries. RTT percentiles cover
survivors only. These short windows are diagnostics, not capacity certification.

- `single` and `weave` are public single-packet and batched operations.
  `asio` uses the same batch policy; Linux Asio uses io_uring.
- `native` is an experimental standalone echo server, not a Weave backend.
  Windows preposts 64 registered receives and drains RIO completions with
  IOCP notification. Linux uses io_uring multishot recvmsg and 64 provided
  buffers. Neither implements the full Task, cancellation or migration contract.
- Pass `--before old-pressure-binary` for a matched change comparison instead:
  prior and current Weave plus pinned Asio for each mode, in every block.
  Only use a binary with the same workload and wire format.
- Add `--batch-only` to measure default Weave and Asio batching without
  single-packet or prototype runs. With `--before`, this adds prior Weave
  batching to each block. Linux Asio drains one packet per nonblocking call;
  Weave can drain up to eight per call. Both use the same 16-slot workload.
- Use `--mixed` instead for 32 connected clients sharing the same two client
  cores. One sender alternates source ports round robin, cycling sizes
  64/128/256/512/1024 bytes independently so every client sees every size.
  The rate is aggregate, not per client. One receiver polls the 32 sockets,
  validating sequence, destination client, length and payload. The evidence
  includes per-client delivery counts. This is a deterministic multi-peer
  echo workload, not an independent simulation or a tick-based game server.
  A `--before` binary must also support the mixed workload.
- On Linux, add `--multishot --before old-pressure-binary` to compare only
  batches: prior Weave, current default, opt-in `multi` and pinned Asio.
  Unlike the standalone `native` control, `multi` uses public `receive_batch`
  with 16 slots and checks that the kernel path was available.
- Thread counters include server startup/drain and are divided by delivered
  echoes (one request and one response). Under loss this includes wasted work.
  Windows reports cycles, not coarse thread-time ticks. Linux reports CPU ns
  and hardware cycles only when available. Neither measures whole-machine cost.
- For allocation diagnostics configure a separate directory with
  `-DWEAVE_PROFILE_RUNTIME=ON`, build the same target and use `--profile`.
  A single instrumentation pass records requested frame sizes in receive,
  send, receive-batch and send-batch order, cache hits and heap allocations.
  Callback counts are inferred from actual native submissions in this
  isolated, uncancelled workload, excluding synthetic fairness posts. They
  measure registration frequency, not time spent inside cancellation callbacks.
  Never use profile runs for throughput comparisons.

### Linux GRO Probe

```sh
build/udp-bench/Release/weave_udp_pressure gro-probe
```

This separate, untimed diagnostic uses a native receiver with `UDP_GRO`
off and on. Each case queues 32 bursts of 32 datagrams, draining after
each burst. It checks the source port and every sequence, length and byte
after splitting according to the GRO control message. Missing packets,
duplicates and truncated data or metadata fail the probe. The regular Weave
socket does not enable GRO.

## Local results

2026-12-30, Ryzen 9 9900X, Windows 11 build 22631 (MSVC 19.44) and WSL2
6.18.58.1 (GCC 15.2, liburing 2.14). Release builds from the uncommitted UDP
work on `0c0f6a1`, pinned Asio 1.36.0. Each timing row uses five 400 ms blocks,
one server core and two fixed client cores, 64-byte payloads unless noted. The figures are
medians of validated echoes/s. Changes are medians of within-block ratios;
the CV columns report the largest sample CV across the compared implementations.

### Linux Mixed Clients

`--mixed`, Release SHA-256 prefix `7e7e25920ad2`, all 30 observations.
There is no earlier mixed-workload binary. Change is paired vs Asio,
not vs single-client results. Paired columns show Weave / Asio.

| Target/s | Offered/s | Weave /s | Asio /s | vs Asio | Max rate CV | Loss % | P99 us |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 50k | 49,863 / 49,787 | 49,863 | 49,787 | +0.04% | 2.7% | 0 / 0 | 135 / 204 |
| 160k | 156,040 / 155,447 | 155,865 | 154,847 | +0.38% | 2.6% | 0 / 0 | 318 / 538 |
| 400k | 374,802 / 378,572 | 292,375 | 266,187 | +7.15% | 2.9% | 20.47 / 29.25 | 912 / 1,053 |

The lower targets were sender limited. At 400k, Weave delivered more in
all five blocks (+5.49% to +14.92%) but neither server kept up. All completed
replies arrived. P99 was noisy (up to 66.8% CV across rows); at 400k Weave
had one paired P99 regression of 77%. Do not infer a consistent latency win.

GRO probe on the same WSL2 loopback build: each case took 1,024 reads
without GRO. With GRO, ordinary mixed traffic and ordinary single-peer
64-byte sends still took 1,024 reads each. Weave sending eight equal
64-byte slots per batch took 132 reads, including 128 aggregates of up
to eight packets. These are receive call counts, not a speedup measurement.
Physical NICs and remote senders may aggregate differently.

### Linux Segmented Sends

Use `--batch-only --before old-pressure-binary` with the same reply counters
in both binaries. Release SHA-256 prefixes: `b868e6ced2ca` (vector sends)
and `14a22bbe7451` (segmentation when eligible). Five shuffled blocks, all
45 observations retained. Same 16-slot servers and socket buffers. The
single-peer, uniform 64-byte workload favors segmentation; mixed peers or
sizes do not get this fast path.

| Target/s | Before /s | After /s | Change | Asio /s | Max rate CV | Loss % before / after / Asio | P99 us before / after / Asio |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 50k | 49,558 | 49,720 | -0.4% | 49,740 | 1.1% | 0 / 0 / 0 | 245 / 99 / 438 |
| 160k | 140,902 | 142,577 | +1.9% | 130,270 | 2.2% | 0.72 / 0 / 7.60 | 1,605 / 95 / 1,640 |
| 400k | 157,672 | 269,262 | +71.6% | 132,275 | 2.9% | 43.83 / 1.01 / 52.18 | 1,523 / 894 / 1,829 |

At 400k, actual median offers/s were 280,688 / 271,627 / 272,119 respectively.
Paired throughput improvements vs prior Weave ranged from 61.5% to 76.9%.
After segmentation, loss ranged from 0% to 2.24% and P99 from 287 to 919 us
(35.2% CV). All completed server replies reached the client across the
sweep. P99 fell in every paired comparison but remained noisy, especially
at 160k (45.8% CV). Neither the sender-limited 50k row nor the missed
400k target establishes lossless capacity.

### Linux Ready Batches

`--batch-only --before old-pressure-binary`, prior vector-tail build
`9b76fccfbb9b` vs ready-first build `3b608b17c5bb` (before a final fairness
assertion and interrupted-call cancellation normalization). All 45 samples
included. RTT P99 is in microseconds for replies received, not lost packets.

| Target/s | Before /s | After /s | Change | Asio /s | Max rate CV | P99 before / after / Asio | P99 change | Max P99 CV |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 50k | 49,682 | 49,625 | +0.03% | 49,686 | 0.9% | 315 / 366 / 392 | +24.5% | 130.9% |
| 160k | 141,855 | 142,622 | +0.5% | 133,765 | 1.9% | 1,443 / 430 / 2,099 | -68.1% | 62.2% |
| 400k | 155,497 | 154,915 | +0.7% | 135,150 | 6.1% | 1,654 / 1,549 / 2,083 | -6.6% | 26.6% |

At 50k, server CPU per echo fell 8.5% but P99 worsened in four blocks.
At 160k all five P99 comparisons improved vs prior Weave, with reductions
ranging from 23% to 75%. P99 is too variable to predict the size of a gain.
Actual median sends/s were 49,625 / 142,622 / 280,625; median loss was
0% / 0% / 45.4%. At 400k the paired throughput range was -12% to +9.7%
vs prior Weave. This is not a reliable capacity increase.

In a separate instrumented run (`weave_udp_pressure weave 160000` with
`WEAVE_PROFILE_RUNTIME=ON`), requested receive/send batch frame sizes fell
from 1,296/1,184 to 920/856 bytes. Both now fit the 1 KiB cache bucket
instead of 2 KiB on this build. The frame count per Task did not change.

### Linux Single-Packet Path

Linux nonblocking first attempt versus the prior io_uring-only batch head and
single transfers (executable SHA-256 prefixes `da6856831b15` vs `81bf75f5ad4d`):

| Target/s | Mode | Before | After | Change | Asio | After sent/s | After loss | Max CV |
| ---: | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 50k | Single | 49,500 | 49,665 | +0.4% | 49,627 | 49,665 | 0% | 2.9% |
| 50k | Batch | 49,682 | 49,525 | -0.5% | 49,700 | 49,525 | 0% | 0.8% |
| 160k | Single | 86,250 | 139,020 | +50.7% | 82,700 | 143,397 | 2.0% | 7.2% |
| 160k | Batch | 136,820 | 138,922 | +2.8% | 135,730 | 141,024 | 0.9% | 6.4% |
| 400k | Single | 83,100 | 139,029 | +63.7% | 83,010 | 289,972 | 53.4% | 7.7% |
| 400k | Batch | 141,452 | 153,792 | +9.1% | 143,512 | 291,585 | 48.2% | 4.9% |

At 160k the median server CPU time per delivered single echo fell from 11.64
to 7.05 microseconds; the VM did not expose hardware cycles. The sender missed
targets, particularly at 400k, and the actual load varied between implementations.
At 160k single-mode loss ranged from 0.3% to 13.7% after the change. The 50k
rows are sender limited. Do not interpret these rates as lossless capacity or
the noisy P99s as a latency win.

Separate native controls, with the original Linux binary and Windows
`af91bd52deb4`, not paired with the Linux optimization above:

| Platform and target/s | Weave batch | Asio batch | Native | Loss: Weave / Asio / native | Max CV |
| --- | ---: | ---: | ---: | --- | ---: |
| Windows 90k | 69,625 | 68,538 | 68,038 RIO | 19.7% / 20.6% / 22.1% | 2.2% |
| Linux 160k | 136,153 | 133,611 | 143,272 multishot | 2.7% / 5.3% / 0% | 4.0% |
| Linux 400k | 145,639 | 139,172 | 163,880 multishot | 50.1% / 49.6% / 43.3% | 5.2% |

At 90k on Windows the corresponding cycles per delivered echo were 59,846,
60,995 and 60,763. RIO's lower survivor P99 (654 vs 15,264 microseconds for
Weave) came with greater loss. Neither native control is a drop-in replacement
for cancellable, migratable Tasks. No Windows production code changed here.

### Integrated Linux Multishot

Same WSL2 setup, five shuffled blocks per target, 60 samples including
outliers. Prior batch binary `da6856831b15`, integrated binary `c8801a6345f8`
(before final fixes for buffered completion order and partial cancellation).
Changes are median paired changes versus prior Weave, not ratios of column medians.

| Target/s | Before | Default | Change | Multishot | Change | Asio | Multishot sent/s | Multishot loss | Max CV |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 50k | 49,725 | 49,732 | -0.3% | 49,572 | -0.2% | 49,848 | 49,572 | 0% | 32.3% |
| 160k | 139,972 | 140,571 | -1.0% | 139,017 | -2.3% | 132,562 | 142,065 | 2.9% | 2.8% |
| 400k | 140,702 | 145,938 | +5.1% | 141,762 | +4.5% | 135,080 | 279,787 | 49.4% | 27.3% |

At 160k multishot trailed prior Weave in every block. Default Weave and
Asio had 1.9% and 6.6% median loss respectively. At 50k and 400k the
outliers make comparisons inconclusive; at 400k even the median offered
load was far below target. The integrated path remains opt-in.

### Linux Vector Batching

Same WSL2 setup and pinned Asio. Five shuffled blocks, 45 samples, all
retained. Use `--batch-only --before old-pressure-binary` with the prior
scalar-tail build (`20b6fd0dde15`). Vector-tail build `028730da9ceb` predates
an ownership cleanup on the exceptional retained-packet path. Rates below
are median validated echoes/s. Change is the median paired change vs prior
Weave; CV is the largest throughput CV across the three implementations.

| Target/s | Before | After | Change | Asio | After sent/s | After loss | Max CV |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 50k | 49,698 | 49,610 | -0.2% | 49,650 | 49,610 | 0% | 0.7% |
| 160k | 137,372 | 141,210 | +1.4% | 135,425 | 142,527 | 1.3% | 2.0% |
| 400k | 141,313 | 152,772 | +4.6% | 141,280 | 286,897 | 47.6% | 6.6% |

At 50k the sender limited throughput and paired server CPU time per echo
rose 2.3%. At 160k the throughput change ranged from -0.5% to +5.1%.
At 400k all five paired changes were positive (+1.3% to +25.8%), but the
sender missed target and nearly half the packets were lost. Median survivor
P99 at 400k rose from 1.66 to 1.83 ms (Asio 1.80 ms); the vector path's
P99 CV was 18.3%. This is not evidence of a latency or lossless capacity win.
