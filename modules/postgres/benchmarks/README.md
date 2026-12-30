# PostgreSQL Benchmarks

Weave against libpq 18.4, PostgreSQL's own C client. **In short:** single queries are close to libpq.
Batches on one connection are about 26% slower. Weave uses more memory for narrow rows.

- [Latest change](#latest-change-smaller-rows)
- [One connection](#one-connection)
- [32 connections](#32-connections)
- [Borrowed inputs](#borrowed-inputs)
- [Run them](#run-them)
- [Raw data](#raw-data)

All results are from a Ryzen 9 9900X on Windows 11, with the server on its own cores of the same machine.
**Spread** is the gap between the fastest and slowest of seven runs. Above 10%, the result is too noisy to
call.

## Latest Change: Smaller Rows

2026-12-31, PostgreSQL 16.4, no TLS. Rows now share one block of memory. "Before" is `9b820f0`.

| Workload | Before ops/s | After ops/s | Change | libpq ops/s | After / libpq | Spread % before / after / libpq |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Rows | 973 | 1,405 | **+44%** | 1,447 | 0.97x | 0.8 / 4.0 / 2.1 |
| Prepared | 34,673 | 34,969 | +0.9% | 40,358 | 0.87x | 7.0 / 7.0 / 8.8 |
| Simple | 30,486 | 30,559 | +0.2% | 32,654 | 0.94x | 10.3 / 11.7 / 13.8 |
| Binary | 27,708 | 27,809 | +0.4% | 31,078 | 0.89x | 24.9 / 31.2 / 47.8 |
| Batch | 112,877 | 116,543 | +3.2% | 156,495 | 0.74x | 38.7 / 35.5 / 58.7 |

Only Rows really changed. Simple, Binary and Batch are too noisy to call.

Memory kept by a result, in bytes:

| Rows | Text per row | Before | After | Change | libpq |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | 16 | 1,280 | 1,176 | -8% | 3,288 |
| 1 | 128 | 1,392 | 1,688 | +21% | 3,288 |
| 1 | 1,024 | 2,288 | 2,268 | -1% | 3,288 |
| 1,000 | 16 | 499,448 | 182,960 | -63% | 65,752 |
| 1,000 | 128 | 611,448 | 281,264 | -54% | 180,440 |
| 1,000 | 1,024 | 1,507,448 | 1,208,597 | -20% | 1,083,023 |
| 10,000 | 16 | 5,190,248 | 1,566,384 | -70% | 700,632 |
| 10,000 | 128 | 6,310,248 | 2,713,264 | -57% | 1,839,320 |
| 10,000 | 1,024 | 15,270,248 | 11,898,133 | -22% | 10,868,303 |

## One Connection

2026-10-10, PostgreSQL 18.6. **This is from before the row change above**, so Rows is now faster. The two
runs used different servers, so don't compare their numbers directly.

| Workload | Weave ops/s | libpq ops/s | Weave / libpq | Spread % | With TLS | Spread % |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Simple | 26,707 | 27,271 | 0.98x | 7.8 / 7.8 | 0.98x | 8.4 / 5.6 |
| Extended | 24,574 | 25,904 | 0.95x | 12.9 / 13.2 | 0.96x | 8.8 / 7.4 |
| Prepared | 27,829 | 27,950 | 1.00x | 4.9 / 7.3 | 1.03x | 6.5 / 12.7 |
| Binary | 24,681 | 25,417 | 0.97x | 8.8 / 8.7 | 0.98x | 10.6 / 7.0 |
| Batch | 144,209 | 194,740 | 0.74x | 6.4 / 8.2 | 0.74x | 12.6 / 10.0 |
| Rows | 1,003 | 1,407 | 0.71x | 3.3 / 5.1 | 0.92x | 4.2 / 7.3 |
| COPY | 1,269 | 1,281 | 0.99x | 3.3 / 1.9 | 0.99x | 6.8 / 10.6 |
| Large object read | 5,292 | 5,838 | 0.91x | 21.8 / 9.7 | 0.94x | 6.2 / 4.9 |

Batch counts statements. Rows returns 1,000 rows of 256-byte text per query. Connecting and large-object
writes were too noisy to compare.

## 32 Connections

Same date and setup, four worker threads. Weave's two schedulers against libpq with one polling loop per
thread. All spreads are below 10%.

| Workload | Worker-affine | Work-stealing | libpq | Affine / libpq | Stealing / libpq |
| --- | ---: | ---: | ---: | ---: | ---: |
| Simple | 105,239 | 108,303 | 114,188 | 0.92x | 0.94x |
| Prepared | 113,959 | 112,678 | 123,078 | 0.93x | 0.92x |
| Batch | 528,713 | 527,864 | 535,137 | 0.99x | 1.00x |
| Rows | 27,897 | 27,473 | 33,266 | 0.84x | 0.83x |
| Simple, TLS | 91,606 | 92,526 | 95,791 | 0.95x | 0.97x |
| Prepared, TLS | 97,302 | 97,481 | 102,172 | 0.95x | 0.95x |
| Batch, TLS | 470,737 | 468,698 | 470,659 | 1.00x | 0.99x |
| Rows, TLS | 11,214 | 11,233 | 11,309 | 1.00x | 1.00x |

Rows here returns 128 rows per query. The server may have been the limit in some rows. Most P99 values were
too noisy to compare.

## Borrowed Inputs

2026-10-11. The `_borrowed` methods make fewer allocations. Their effect on speed was too noisy to measure.

| Workload | C++ allocations per call, normal | Borrowed | Bytes requested, normal | Borrowed |
| --- | ---: | ---: | ---: | ---: |
| Extended | 43 | 40 | 7,684 | 6,548 |
| Prepared | 36 | 34 | 7,507 | 6,403 |
| Binary | 43 | 40 | 7,686 | 6,550 |
| COPY output | 403 | 275 | 982,708 | 434,724 |

## Run Them

Build with `WEAVE_POSTGRES_BENCHMARKS=ON`, `WEAVE_MODULES="postgres;runtime"` and libpq 18+. Use a database
made for testing, and put its password in `WEAVE_PG_PASSWORD`.

One connection:

```text
python modules/postgres/benchmarks/run.py --executable <Release benchmark> \
  --host 127.0.0.1 --port 55432 --ca <trusted CA file or plain> \
  --seconds 2 --repetitions 7 --output <new ignored path>
```

Many connections:

```text
python modules/postgres/benchmarks/run_concurrent.py \
  --executable <Release weave_postgres_concurrent> \
  --workers 1 2 4 --connections 32 --reserve-cores 2 \
  --seconds 2 --repetitions 7 --ca <trusted CA file or plain> \
  --server-description <actual placement> --output <new ignored path>
```

- `--reserve-cores` only keeps the client off those cores. Pin the server yourself, and describe how.
- `buffers.py` measures borrowed inputs on Windows. It starts its own server from `--server-bin`.
- The scripts never overwrite old results. Keep every sample, including failures.
- Pooling isn't measured.

## Raw Data

- [2026-10-10 results](https://github.com/c-schembri/weave/releases/tag/benchmarks-20261010-postgres-final),
  SHA-256 `051b66ba58b15520bcb19b3c622c740bbfa4d7b843b5813cad876225b929c77c`. They measured uncommitted code
  based on `258683c`.
- The 2026-10-11 and 2026-12-31 data hasn't been published.
- [The previous version of this page](https://github.com/c-schembri/weave/blob/c361e4b/modules/postgres/benchmarks/README.md)
  has the full tables, including P99, noisy workloads and method details.
- Older Linux results: [one connection](https://github.com/c-schembri/weave/blob/4f24d614b31708b10007072b2b9e6aa323249bad/docs/postgres-benchmarks.md)
  and [many connections](https://github.com/c-schembri/weave/blob/4f24d614b31708b10007072b2b9e6aa323249bad/docs/postgres-concurrency.md).
