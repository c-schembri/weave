# HTTP Benchmarks

Weave against libcurl, Go and .NET over loopback on one Windows machine. **In short:** Weave is faster
than libcurl in most cases, and close to Go and .NET, sometimes ahead and sometimes behind.

These numbers don't predict performance over a real network or a server's maximum capacity.

## Setup

- 2026-12-30 to 2026-12-31, Ryzen 9 9900X, Windows 11 build 22631, MSVC 19.44 Release.
- libcurl 8.24.0 with nghttp2 1.72.0, Go 1.27.4 `net/http` and .NET 10 `HttpClient`.
- Client and server each get one physical core. All clients talk to the same Weave server.
- One request at a time on one open connection, unless noted.
- Medians of five runs in random order, keeping outliers. Weave's column also shows [lowest-highest].
- Each table comes from its own runs, so don't compare rows between tables. The builds were local
  snapshots leading up to `f211c2e`.

## Client Throughput With TLS

MiB/s of response body; higher is better. The TLS libraries differ between clients.

| Response | Weave | libcurl | Go | .NET |
| --- | ---: | ---: | ---: | ---: |
| HTTP/1.1, 64 KiB | 587 [371-671] | 274 | 428 | 489 |
| HTTP/1.1, 1 MiB | 1,227 [896-1,399] | 495 | 1,242 | 1,001 |
| HTTP/1.1, 4 MiB | 1,113 [1,078-1,201] | 597 | 1,021 | 751 |
| HTTP/1.1, 1 MiB streamed | 1,641 [1,575-1,696] | 1,056 | 1,615 | 1,851 |
| HTTP/2, 64 KiB | 431 [241-585] | 244 | 275 | 284 |
| HTTP/2, 1 MiB | 819 [745-978] | 406 | 762 | 823 |
| HTTP/2, 4 MiB | 978 [897-1,012] | 475 | 905 | 797 |

## Client Throughput Without TLS

| Response | Weave | libcurl | Go | .NET |
| --- | ---: | ---: | ---: | ---: |
| HTTP/1.1, 64 KiB | 877 [827-911] | 440 | 690 | 721 |
| HTTP/1.1, 1 MiB | 1,950 [1,930-2,008] | 782 | 1,894 | 1,713 |
| HTTP/1.1, 4 MiB | 1,930 [1,373-1,934] | 1,095 | 1,633 | 1,344 |
| HTTP/1.1, 1 MiB streamed | 2,109 [1,795-2,223] | 2,340 | 2,149 | 2,189 |
| HTTP/2, 64 KiB | 621 [375-625] | 444 | 407 | 500 |
| HTTP/2, 1 MiB | 1,746 [1,726-1,771] | 666 | 1,142 | 1,385 |
| HTTP/2, 4 MiB | 1,653 [1,111-1,746] | 553 | 1,369 | 1,220 |

## HTTP/2 Streaming

| Response | Weave | libcurl | Go | .NET |
| --- | ---: | ---: | ---: | ---: |
| No TLS, 1 MiB | 1,976 [1,875-1,995] | 1,983 | 1,605 | 1,526 |
| No TLS, 4 MiB | 2,291 [2,199-2,331] | 2,312 | 1,827 | 1,814 |
| TLS, 1 MiB | 1,503 [1,497-1,530] | 909 | 1,226 | 1,321 |
| TLS, 4 MiB | 1,675 [1,559-1,686] | 1,069 | 1,384 | 1,524 |

An earlier run of the same builds had unexplained stalls in two of its five rounds, so expect more
variation than the ranges show.

## Small Responses

Requests per second with 32-byte bodies:

| Case | Weave | libcurl | Go | .NET |
| --- | ---: | ---: | ---: | ---: |
| HTTP/1.1 | 28,978 [26,666-29,748] | 25,163 | 24,178 | 23,714 |
| HTTP/2 | 22,729 [21,793-23,475] | 19,531 | 20,116 | 21,731 |
| HTTP/2, 16 at once | 143,923 [142,519-145,069] | 45,033 | 43,499 | 125,058 |
| HTTP/1.1 with TLS | 16,982 [14,343-19,685] | 15,168 | 14,411 | 16,637 |
| HTTP/2 with TLS | 12,799 [11,813-16,380] | 10,552 | 11,404 | 14,095 |

## Server Throughput

Thousands of requests per second, shown as **Weave / Go**, for 32-byte responses without TLS. Each
server core runs its own process. The Go load generator uses four other cores.

| Protocol and connections | 1 core | 2 cores | 4 cores | 8 cores |
| --- | ---: | ---: | ---: | ---: |
| HTTP/1.1, 16 | 53.3 / 47.1 | 91.9 / 82.6 | 138.2 / 141.4 | 143.1 / 146.5 |
| HTTP/1.1, 64 | 53.5 / 45.7 | 98.9 / 87.2 | 132.7 / 136.5 | 141.6 / 142.6 |
| HTTP/2, 16 | 46.9 / 27.9 | 88.3 / 53.3 | 135.2 / 95.2 | 143.5 / 120.5 |
| HTTP/2, 64 | 47.3 / 26.9 | 95.0 / 52.1 | 130.4 / 96.6 | 137.8 / 116.0 |

- Little is gained past four cores. This setup can't tell whether the server or the client is the limit.
- HTTP/1.1 at four and eight cores is too close to call.
- This measures separate processes, not Weave's multicore Runtime, on a build from before the
  large-transfer changes.
- This machine can't test 16 or 32 server cores.

## Run It

You need two installed Release builds of the HTTP module, in
`build/http-comparison/before-install` and `build/http-comparison/current-install`. In a Visual Studio x64
prompt, set `$b` to the full path of `build/http-comparison` and `$curl` to an unpacked x64 curl. The
OpenSSL, zlib and curl DLLs must be on `PATH`.

Build the two versions and the other clients:

```powershell
lib /def:$curl/bin/libcurl-x64.def /machine:x64 /name:libcurl-x64.dll /out:$b/libcurl-x64.lib
foreach ($name in "before", "current") {
  cmake -G "Visual Studio 17 2022" -A x64 -S modules/http/benchmarks -B "$b/$name" "-Dweave_DIR=$b/$name-install/lib/cmake/weave" "-DCURL_INCLUDE_DIR=$curl/include" "-DCURL_LIBRARY=$b/libcurl-x64.lib"
  cmake --build "$b/$name" --config Release --parallel 1
}
go build -p 1 -o "$b/nethttp.exe" modules/http/benchmarks/peers/nethttp.go
dotnet build modules/http/benchmarks/peers/dotnet/Client.csproj -c Release -m:1 --artifacts-path "$b/dotnet" -o "$b/client"
```

Then measure and summarize, using a new output file each time:

```powershell
python -B modules/http/benchmarks/matrix.py $b benchmarks/results/http/tls1m.jsonl --variant tls1m
python -B modules/http/benchmarks/report.py benchmarks/results/http/tls1m.jsonl
```

| Option | Measures |
| --- | --- |
| None | Server throughput with 16 connections, and one-connection clients |
| `--batch` | HTTP/2 with 16 requests at once |
| `--variant tcp32`, `tcp64k`, `tcp1m`, `tcp4m` | Clients without TLS |
| `--variant tls32`, `tls64k`, `tls1m`, `tls4m` | Clients with TLS |
| `--variant stream-tcp1m`, `stream-tcp4m`, `stream-tls1m`, `stream-tls4m` | Streamed responses |
| `--variant wide` | Server throughput with 64 connections |
| `--smoke` | A quick check that everything runs, not a measurement |

In streaming reports, `vs_before_pair_pct` shows the server's change on the `before` row and the client's
change on the `current_on_before` row.

On Linux, `compare.py` compares two builds with libcurl:

```sh
cmake -S modules/http/benchmarks -B build/http-after -DCMAKE_BUILD_TYPE=Release -Dweave_DIR=/path/to/after/lib/cmake/weave
cmake --build build/http-after --parallel 1
python3 modules/http/benchmarks/compare.py build/http-before/http_compare build/http-after/http_compare
```

Repeat the first two commands for the older build.

[Older results](https://github.com/c-schembri/weave/blob/c361e4b/modules/http/README.md#comparison), including the
before-and-after change for each optimization, build hashes and a Linux run, are in Git history.
