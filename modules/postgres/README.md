# PostgreSQL

Native PostgreSQL wire-protocol client. Include `<weave/postgres.hpp>` and link
`weave::postgres`; no libpq or Runtime dependency.

## Struct Queries

```cpp
#include <weave/postgres.hpp>
#include <weave/log.hpp>
#include <string>
#include <utility>

struct Shipment {
  weave::i64 id;
  std::string recipient;
};

weave::Task<void> example(weave::pg::Options options)
{
  auto db = co_await weave::pg::connect(std::move(options));
  auto shipment = co_await db.query_one<Shipment>(
    "SELECT $1::bigint AS id, $2::text AS recipient", 42, "Ada");
  WEAVE_LOG_INFO("Shipment %lld for %s", static_cast<long long>(shipment.id), shipment.recipient.c_str());

  co_await db.disconnect();
}
```

Member names select matching columns automatically; no registration is needed.
These shortcuts return owning values, not views into a temporary result.
SQL and arguments are captured when the call is made. The connection is borrowed
until the Task is dropped or drained. Query and decode errors propagate through the Task.

```cpp
auto shipment = co_await db.query_optional<Shipment>("SELECT id, recipient FROM shipments WHERE id = $1", id);
auto count = co_await db.scalar<weave::i64>("SELECT count(*) FROM shipments WHERE active = $1", true);
auto rows = co_await db.execute("SELECT * FROM shipments WHERE id > $1", weave::pg::params(id));
```

`query_one<T>` requires one row; `scalar<T>` also requires a single column.
`query_optional<T>` accepts records or scalars and returns an empty optional for
no row. All three reject multiple rows; they do not silently add a LIMIT.
Use `query_optional<std::optional<int>>` for separate missing-row and SQL NULL states.
For multiple rows or borrowed `string_view` fields, keep the result of `execute`
alive and check each synchronous `row.as<T>()`.

Parameters travel separately from SQL. Text is owned, numbers and booleans bind
as text with server-inferred types, and empty optionals, `nullopt` and `nullptr`
bind SQL NULL. Cast placeholders in SQL when inference needs help, or supply a
`pg::Parameter` for an explicit type OID or binary format.

Pass connection settings in `Options` and run the Task with
[Context or Runtime](../io/README.md). The query needs no application tables.
[Complete program and connection setup](examples/README.md).

## More Examples

| Example | Shows |
| --- | --- |
| [Struct query](examples/queries/simple_struct.cpp) | Connect, execute, map rows and disconnect |
| [Parameters](examples/queries/borrowed.cpp) | Prepared statements, borrowed inputs and caller-buffer COPY |
| [Primitive values](examples/queries/primitives.cpp) | Individual fields, views and NULL |
| [Cached mapping](examples/queries/struct.cpp) | Reusable column binding and text/binary results |
| [Column aliases](examples/queries/shared_mapping.cpp) | Explicit mappings when member and column names differ |
| [Pooling](examples/connections/pool.cpp) | Scoped checkout and automatic return |
| [Migrations](examples/migrations/main.cpp) | Per-file schema changes |

## Contracts

TLS verifies certificates and hostnames by default. Use one connection per
concurrent operation, or a pool. Drain outstanding Tasks and handles before
destroying a connection; `disconnect()` performs graceful shutdown.

Experimental, not production-certified, independently security audited or a
drop-in libpq replacement. OpenSSL Crypto and ICU provide authentication primitives.
[Detailed APIs and lifetimes](docs/usage.md) |
[Configuration and authentication](docs/connections.md) |
[Streaming, pipelines and COPY](docs/usage.md#streaming-and-copy) |
[Results and diagnostics](docs/observability.md) |
[API mapping](docs/api-audit.md) |
[Qualification](../../development/testing/README.md) |
[Benchmarks](benchmarks/README.md).
