# Benchmark Rules

Read the [general rules](../../AGENTS.md) first.

## When To Run

- Only when changing performance on purpose, or when asked. Style, naming, docs and linkage changes need builds and
  correctness tests, not timings.
- Never in CI. Correctness CI sets `WEAVE_BUILD_BENCHMARKS=OFF`. Benchmark smoke tests check correctness, not speed.
- Run benchmark processes one at a time, away from correctness and release work.

## What To Compare

- Compare with the pinned Asio baseline, using the same workload and build. Protocol modules use their own client
  instead, such as libpq for PostgreSQL.
- For Weave/Asio/Tokio scaling, use `modules/runtime/benchmarks/tools/bench_scaling.py` with 1, 2, 4, 8, 16 and 32
  server cores, one worker per physical core and a fixed set of client cores. Mark counts the machine can't run as
  unavailable. Never oversubscribe or move the clients to improve scaling.

## Reporting

- After a performance change or a benchmark request, show Weave before and after, the percentage change and the
  matched baseline, with units, repetitions and variation. If there was no earlier version, say "unavailable". If
  nothing was rerun, say so.
- Report regressions and uncertainty. Don't claim a win from one noisy run; call a noisy metric inconclusive.
- Noise in P99 doesn't invalidate stable throughput. A saturated client doesn't prove the server's limit.
- Keep failures and outliers. Never drop samples or rerun only the bad ones. A failed sweep may be archived if it's
  labelled as failed.
- Put curated results in the README with hardware, sampling and source. Upload raw evidence to a GitHub release,
  not Git. `benchmarks/results/` is ignored local output.

## Code

- Shared harness code goes in `support/`, and whole-system workloads in `integration/`. Modules own their benchmark
  sources and tool tests.
- TCP comparisons belong to TCP, and scheduler comparisons to Runtime.
- Keep benchmark names, parameters, workloads and executable paths when reorganizing.
- Keep the gate's five-minute total limit, suspended-start job assignment, child process cleanup, evidence checks,
  statistics and exit codes. Never overwrite archived evidence when testing or reanalyzing.
