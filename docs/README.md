# Documentation

New to Weave? Read [Execution](../modules/io/README.md) first. Every other module builds on it.

## Start Here

- [Build and install](build.md)
- [Features and versions](features.md)
- [Execution](../modules/io/README.md): tasks, errors, cancellation and timers

## Networking

- [TCP, DNS and local sockets](../modules/tcp/README.md)
- [UDP](../modules/udp/README.md)
- [TLS](../modules/tls/README.md)
- [HTTP](../modules/http/README.md) and the [detailed HTTP guide](../modules/http/docs/usage.md)

## Databases

- [PostgreSQL](../modules/postgres/README.md)
  - [Usage](../modules/postgres/docs/usage.md): queries, pooling, streaming and COPY
  - [Connections](../modules/postgres/docs/connections.md): configuration, TLS, authentication and failover
  - [Results and diagnostics](../modules/postgres/docs/observability.md): conversion, errors, callbacks and tracing
  - [Advanced](../modules/postgres/docs/advanced.md): pipelines, portals, replication and large objects
  - [Coming from libpq](../modules/postgres/docs/api-audit.md)
- [MySQL](../modules/mysql/README.md) and [detailed usage](../modules/mysql/docs/usage.md)
- [Redis](../modules/redis/README.md)
  - [Usage](../modules/redis/docs/usage.md), [commands](../modules/redis/docs/commands.md) and [pooling](../modules/redis/docs/pool.md)
  - [Pub/sub](../modules/redis/docs/pubsub.md), [Cluster](../modules/redis/docs/cluster.md) and [Sentinel](../modules/redis/docs/sentinel.md)
- [Migrations](../modules/database/docs/migrations.md)
- [Writing a database driver](../modules/database/examples/adapters/README.md)

## Data And Coordination

- [JSON](../modules/json/README.md)
- [Channels and semaphores](../modules/sync/README.md)

## Benchmarks

- [How to run them](../development/benchmarks/README.md)
- Results: [runtime scaling](../modules/runtime/benchmarks/README.md), [HTTP](../modules/http/benchmarks/README.md),
  [PostgreSQL](../modules/postgres/benchmarks/README.md) and [UDP](../modules/udp/benchmarks/README.md)

## Working On Weave

- [Architecture](architecture.md)
- [Testing and deployment limits](../development/testing/README.md)
- [Shared infrastructure](../development/README.md)
- [Development rules](../AGENTS.md)
