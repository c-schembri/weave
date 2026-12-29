# Live Qualification

The runner owns fresh loopback servers and disposable datastores. It never accepts
an existing service address. The server and matching CLI are private test tools,
not Weave dependencies. POSIX process groups are required for server cleanup.

Qualified 2026-10-16 on Ubuntu 26.04 / WSL2 x64, GCC 15.2,
OpenSSL `3.5.5-1ubuntu3.7` (Ubuntu security backports), liburing 2.14:

| Vendor | Version | Debug | Release | ASan | Work-Stealing |
| --- | --- | --- | --- | --- | --- |
| Redis Open Source | 8.10.2 | Passed | Passed | Passed | Passed |
| Valkey | 9.1.2 | Passed | Passed | Passed | Passed |

Each cell covers standalone, Cluster and Sentinel, RESP2/RESP3, TLS/ACL and blocking
facades. Debug/Release/ASan use Context; the last column uses Debug Runtime. Server
processes were reaped in every qualified run. Raw evidence stays under `build/redis-live/`.

| Coverage | Cases |
| --- | --- |
| Standalone | RESP2/RESP3, plaintext and verified TLS/ACL; every typed family, Streams, pub/sub, batches and transactions |
| Session safety | Pool RESET/AUTH/HELLO/SELECT, binary values, errors, bounds, cancellation and blocking APIs |
| Cluster | Three TLS primaries; actual slot migration, ASK/ASKING, MOVED, cross-slot rejection and refresh |
| Sentinel | Three TLS Sentinels and a TLS primary/replica; separate trust/credentials, two real failovers, role checks and no write replay |

## Run

Build TLS-enabled server tools from the pinned sources in [sources.json](sources.json):

```sh
make -C "$REDIS_SOURCE/src" redis-server redis-cli -j4 MALLOC=libc BUILD_TLS=yes
make -C "$VALKEY_SOURCE/src" valkey-server valkey-cli -j4 MALLOC=libc BUILD_TLS=yes

cmake -S . -B build/redis-live -G Ninja -DCMAKE_BUILD_TYPE=Debug \
  -DWEAVE_MODULES=redis -DWEAVE_BUILD_TESTS=ON -DWEAVE_BUILD_BENCHMARKS=OFF \
  -DWEAVE_REDIS_LIVE_SERVER="$REDIS_SOURCE/src/redis-server" \
  -DWEAVE_REDIS_LIVE_CLI="$REDIS_SOURCE/src/redis-cli"
cmake --build build/redis-live --target weave_redis_live_tests
ctest --test-dir build/redis-live -R '^weave_redis_live$' --output-on-failure --no-tests=error
```

Use a separate Release build and repeat with `WEAVE_ENABLE_ASAN=ON` for sanitizers.
Select the matching Valkey binaries to qualify Valkey. Without explicit server/CLI
paths, ordinary CTest runs only synthetic fixtures and runner-tooling checks.
Library-only builds do not require Python, server tools or test dependencies.

The standalone runner also accepts `--mode standalone|cluster|sentinel`,
`--expect-version`, and `--source-archive` together with `--vendor redis|valkey`.
The latter verifies the pinned archive hash and records its primary-source URL.
Add Runtime to `WEAVE_MODULES` to use `--driver affine` or `--driver stealing`.
Every invocation writes a fresh evidence directory; failures are not overwritten.

It verifies owned server PIDs before setup, generates private certificates/ACLs,
and terminates/reaps server groups on success or failure. Credentials and datastores
are removed. Evidence retains logs, assertion counts, driver/platform, archive pins
and server/CLI/client/runner hashes. Embedded tarball-build Git banners may reflect
an enclosing checkout; use archive hashes, not that banner, as source provenance.

## Limits

Feature minimums in the [module table](../../README.md) describe wire availability,
not deployment qualification or recommendations to run obsolete releases. Only
explicitly recorded vendor/version/build combinations are qualified. Redis Software,
Redis Cloud, KeyDB, Dragonfly, older releases, mTLS deployments and Windows-hosted
live servers are not qualified by this runner. TLS is never downgraded or replaced
with plaintext authentication. No benchmarks or independent security audit.
