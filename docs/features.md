# Features

## Implemented

| Feature | Versions and requirements |
| --- | --- |
| Tasks, Context, Runtime, cancellation and timers | C++23 |
| Windows backend | Windows x64, IOCP, Visual Studio 2022 |
| Linux backend | Linux 5.11+, io_uring, GCC 14+, glibc, liburing 2.3+ |
| TCP, UDP and DNS | IPv4 and IPv6 |
| Local sockets | AF_UNIX |
| Channels and semaphores | |
| TLS and mutual TLS | TLS 1.2 and 1.3; OpenSSL 3.5+ |
| HTTP client and server | HTTP/1.1 and HTTP/2; OpenSSL 3.5+ and zlib |
| JSON | Bundled Glaze 9.0.0 |
| PostgreSQL client | Protocol 3.0 and 3.2; OpenSSL 3.5+ and ICU 70+ |
| MySQL client | Classic protocol; OpenSSL 3.5+ |
| Database migrations | PostgreSQL 10+ with UTF-8, or MySQL |

### Redis

The client needs OpenSSL 3.5+. Each feature also needs a recent enough server:

| Feature | Minimum server |
| --- | --- |
| Pub/sub | Redis 2 |
| Sentinel | Redis 2.8.12; Sentinel passwords 5.0.1, Sentinel users 6.2 |
| Cluster | Redis 3 |
| Streams | Redis 5; `xautoclaim` 6.2 |
| RESP3, user accounts and built-in server TLS | Redis 6 |
| Connection pooling | Redis 6.2 |
| Sharded pub/sub | Redis 7 |

Tested against [Redis 8.10.2 and Valkey 9.1.2](../modules/redis/tests/live/README.md).

## Planned

Nothing below exists yet, and there are no dates.

| Area | Plans |
| --- | --- |
| Web protocols | WebSocket, QUIC, HTTP/3, gRPC, GraphQL client, server and subscriptions |
| SQL databases | SQLite, DuckDB, SQL Server, Oracle, Db2, ClickHouse |
| Compatible databases | Testing with MariaDB, CockroachDB, YugabyteDB, ScyllaDB and other PostgreSQL-compatible services |
| Other databases | MongoDB, Cassandra, Couchbase, DynamoDB, Memcached, Neo4j, Elasticsearch, OpenSearch |
| Messaging | Kafka, NATS and JetStream, RabbitMQ, AMQP 0.9.1 and 1.0, MQTT 5, Pulsar |
| Cloud messaging | AWS SQS and SNS, Azure Service Bus, Google Pub/Sub |
| Cloud storage | S3-compatible storage, Azure Blob Storage, Google Cloud Storage |
| Data formats | Protobuf, Avro, BSON, MessagePack, Schema Registry |
| Execution | Worker pool for blocking code, asynchronous files, shared metrics and tracing |
| Project | API stability and versioning policy, wider fuzzing and interoperability tests |
