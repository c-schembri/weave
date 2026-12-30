# PostgreSQL

A native PostgreSQL client. It doesn't use libpq or need a Runtime. Include `<weave/postgres.hpp>` and link
`weave::postgres`.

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

Struct members are matched to columns by name, so there is nothing to register.

## Choose A Query

| Call | Returns | Rows |
| --- | --- | --- |
| `query_one<T>(sql, args...)` | `T` | Exactly one |
| `query_optional<T>(sql, args...)` | `std::optional<T>` | None or one |
| `scalar<T>(sql, args...)` | One value | Exactly one, with one column |
| `execute(sql, params(...))` | Every row | Any number |

```cpp
auto shipment = co_await db.query_optional<Shipment>("SELECT id, recipient FROM shipments WHERE id = $1", id);
auto count = co_await db.scalar<weave::i64>("SELECT count(*) FROM shipments WHERE active = $1", true);
auto rows = co_await db.execute("SELECT * FROM shipments WHERE id > $1", weave::pg::params(id));
```

- The first three fail if there are too many rows. They don't add a `LIMIT`.
- Convert rows from `execute` with `row.as<T>()`, and check each result.
- Arguments are sent separately from the SQL, so they are safe from injection. `nullptr` and empty
  optionals become NULL.
- If PostgreSQL can't work out an argument's type, cast it in the SQL: `$1::bigint`.

## Connect

```cpp
auto options = weave::pg::Options::parse(
  "postgresql://app@db.example/app?sslmode=verify-full&sslrootcert=ca.pem");
```

- **TLS is required and verified by default.** libpq is less strict, so an existing connection string may
  need a trusted CA.
- `Options::parse` ignores `PG*` environment variables and password files. `Options::load` reads them.
- One connection runs one query at a time. Use a [pool](docs/usage.md#pooling) for more.
- Finish every query before you destroy its connection.

## Learn More

- [Examples](examples/README.md)
- [Usage](docs/usage.md): prepared statements, pooling, streaming and COPY
- [Connections](docs/connections.md): configuration, TLS, passwords, OAuth, Kerberos and failover
- [Results and diagnostics](docs/observability.md): conversion, errors, notifications and tracing
- [Advanced](docs/advanced.md): pipelines, portals, replication and large objects
- [Migrations](../database/docs/migrations.md)
- [Coming from libpq](docs/api-audit.md)
- [Benchmarks](benchmarks/README.md)

The client is experimental and hasn't had an independent security audit.
