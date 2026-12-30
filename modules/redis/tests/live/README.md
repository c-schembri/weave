# Redis Live Tests

Runs the client against real Redis or Valkey servers. The script starts its own private servers and stops
them afterwards. It never uses one you already run. Linux only.

## Tested Versions

2026-10-16, Ubuntu 26.04 on WSL2, GCC 15.2, OpenSSL 3.5.5:

| Server | Version | Debug | Release | ASan | Work-stealing |
| --- | --- | --- | --- | --- | --- |
| Redis | 8.10.2 | Passed | Passed | Passed | Passed |
| Valkey | 9.1.2 | Passed | Passed | Passed | Passed |

Each run covers:

- **One server:** every typed command, streams, pub/sub, pipelines, transactions, pooling and blocking calls,
  with RESP2 and RESP3, and with and without TLS.
- **Cluster:** three servers, with a key slot moving between them.
- **Sentinel:** three Sentinels and two real failovers.

Redis Cloud, Redis Software, KeyDB, Dragonfly, older versions and client certificates haven't been tested.

## Run

Build a server with TLS from the version listed in [sources.json](sources.json):

```sh
make -C "$REDIS_SOURCE/src" redis-server redis-cli -j4 MALLOC=libc BUILD_TLS=yes
```

Then build and run the tests:

```sh
cmake -S . -B build/redis-live -G Ninja -DCMAKE_BUILD_TYPE=Debug \
  -DWEAVE_MODULES=redis -DWEAVE_BUILD_TESTS=ON -DWEAVE_BUILD_BENCHMARKS=OFF \
  -DWEAVE_REDIS_LIVE_SERVER="$REDIS_SOURCE/src/redis-server" \
  -DWEAVE_REDIS_LIVE_CLI="$REDIS_SOURCE/src/redis-cli"
cmake --build build/redis-live --target weave_redis_live_tests
ctest --test-dir build/redis-live -R '^weave_redis_live$' --output-on-failure --no-tests=error
```

For Valkey, build `valkey-server` and `valkey-cli` the same way and pass those instead.

To run the script directly:

| Option | Effect |
| --- | --- |
| `--mode standalone`, `cluster` or `sentinel` | Run one part |
| `--driver affine` or `stealing` | Use a Runtime. Needs `WEAVE_MODULES="redis;runtime"` |
| `--expect-version` | Fail if the server is another version |
| `--vendor` with `--source-archive` | Check the source download against the pinned hash |

Logs go to a new folder in `build/redis-live/`. Passwords and data are deleted.
