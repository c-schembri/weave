# Documentation

Start with the [project README](../README.md), then open the guide for the feature you need.

| Guide | Contents |
| --- | --- |
| [Features and versions](features.md) | Implemented/planned feature tables, minimum versions and dependencies |
| [Build](build.md) | Requirements, CMake components, installation and Windows/Linux setup |
| [JSON](../modules/json/README.md) | Glaze struct conversion, buffer APIs, diagnostics and validation boundaries |
| [Execution](../modules/io/README.md) | Context, Runtime, Tasks, ownership, cancellation and timers |
| [Networking](../modules/tcp/README.md) | TCP, addresses, DNS, local sockets and stream helpers |
| [UDP](../modules/udp/README.md) | Datagram sockets, batching, truncation and cancellation |
| [Synchronization](../modules/sync/README.md) | Bounded channels and semaphores |
| [TLS](../modules/tls/README.md) | Verified connections, mTLS, sessions, revocation and credential policy |
| [HTTP](../modules/http/README.md) | HTTP/1.1 and HTTP/2 clients, routing, middleware, JSON, ALPN and connection lifetime |
| [PostgreSQL](../modules/postgres/README.md) | Connect, execute and map rows into structs |
| [MySQL](../modules/mysql/README.md) | Connect, execute and map rows into structs |
| [Redis](../modules/redis/README.md) | RESP2/RESP3, Streams, pub/sub, Cluster/Sentinel, TLS and blocking APIs |
| [Redis usage](../modules/redis/docs/usage.md) | Raw commands, owning replies, bounds, security and cancellation |
| [Redis commands](../modules/redis/docs/commands.md) | Typed keys, hashes, lists, sets, scans, publishing and Streams |
| [Redis pub/sub](../modules/redis/docs/pubsub.md) | Dedicated channels, patterns and sharded subscriptions |
| [Redis Cluster](../modules/redis/docs/cluster.md) | Primary routing, MOVED/ASK, bounded caches and explicit refresh |
| [Redis Sentinel](../modules/redis/docs/sentinel.md) | Named-service discovery, ROLE checks, separate credentials and failover without replay |
| [Redis pooling](../modules/redis/docs/pool.md) | Exclusive leases, bounded admission, reset, expiry and cancellation |
| [Redis/Valkey qualification](../modules/redis/tests/live/README.md) | Disposable standalone, Cluster and Sentinel deployments; tested versions and limits |
| [PostgreSQL usage](../modules/postgres/docs/usage.md) | Parameters, primitive values, pooling, streaming, COPY and lifetime contracts |
| [MySQL usage](../modules/mysql/docs/usage.md) | Prepared statements, primitive values, streaming, pooling and security contracts |
| [Database driver adapters](../modules/database/examples/adapters/README.md) | In-memory column and struct-mapping examples for driver authors |
| [Migrations](../modules/database/docs/migrations.md) | Schema DSL, per-file CMake registration, execution and recovery |
| [PostgreSQL connections](../modules/postgres/docs/connections.md) | Configuration, authentication, TLS modes, failover and cancellation |
| [PostgreSQL advanced](../modules/postgres/docs/advanced.md) | Pipelines, portals, mixed exchanges, replication and large objects |
| [PostgreSQL observability](../modules/postgres/docs/observability.md) | Diagnostics, metadata, callbacks, tracing and result storage |
| [libpq mapping](../modules/postgres/docs/api-audit.md) | Function-by-function compatibility and intentional differences |
| [Benchmarks](../development/benchmarks/README.md) | Running and interpreting local comparisons |
| [Runtime scaling](../modules/runtime/benchmarks/README.md) | Weave/Asio/Tokio methodology and measured limits |
| [PostgreSQL benchmarks](../modules/postgres/benchmarks/README.md) | Matched libpq results and reproduction |
| [Testing](../development/testing/README.md) | Correctness gates, sanitizer coverage and deployment limits |
| [Architecture](architecture.md) | Module layout and implementation boundaries |

Examples: [TCP echo](../modules/tcp/examples/echo/README.md),
[TLS echo](../modules/tls/examples/echo/README.md),
[PostgreSQL](../modules/postgres/examples/README.md),
[MySQL](../modules/mysql/examples/README.md),
[Redis commands](../modules/redis/examples/commands/README.md).

Implementation diaries and superseded qualification notes remain in Git history,
not in the user guide. Current guides describe supported contracts; tests are not
an independent security audit or a promise of drop-in libpq compatibility.
