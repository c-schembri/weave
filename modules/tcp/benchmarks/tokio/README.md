# Tokio Comparison

Weave, Asio and Tokio 1.53.2 on Windows. You need Rust.

For scaling across cores, use the [runtime benchmark](../../../runtime/benchmarks/README.md), which also
has the latest results.

## Four-Worker Stress Test

This needs 12 physical cores: four for the server and eight for the client.

```sh
cmake --preset windows-runtime-bench
cmake --build --preset runtime-bench --parallel 4
rustup run 1.94.0 cargo build --release --locked --manifest-path modules/tcp/benchmarks/tokio/Cargo.toml --target-dir build/tokio
python modules/runtime/benchmarks/tools/bench_tokio.py
```

It runs four workloads: 1,024 and 4,096 connections sending 1 KiB, 256 connections sending 64 KiB, and
uneven CPU work. Each is measured for two seconds, seven times, in random order. The run stops after five
minutes.

To check that everything works without measuring:

```sh
python modules/runtime/benchmarks/tools/bench_tokio.py --smoke --duration-ms 100 --repetitions 1 --timeout-seconds 60
cargo test --locked --manifest-path modules/tcp/benchmarks/tokio/Cargo.toml --target-dir build/tokio
```

- Clients wait for each reply over loopback, so latency here doesn't predict a real service.
- Don't build or test anything else while it runs.
- Keep every sample in `benchmarks/results/`, including failures.

[Earlier stress tests](https://github.com/c-schembri/weave/blob/4f24d614b31708b10007072b2b9e6aa323249bad/modules/tcp/benchmarks/tokio/README.md)
are in Git history.
