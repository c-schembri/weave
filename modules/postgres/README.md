# PostgreSQL

A native PostgreSQL client. It doesn't use libpq or need a Runtime. Include `<weave>` and link
`weave::postgres`.

```cpp
#include <weave>
#include <string>

struct Shipment {
  weave::i64 id;
  std::string recipient;
};

weave::Task<void> example()
{
  auto db = co_await weave::pg::connect("postgresql://app@db.example/app");
  auto shipment = co_await db.query_one<Shipment>(
    "SELECT $1::bigint AS id, $2::text AS recipient", 42, "Ada");
  WEAVE_LOG_INFO("Shipment {} for {}", shipment.id, shipment.recipient);

  co_await db.disconnect();
}
```

Struct members are matched to columns by name, so there is nothing to register.

## Choose A Query

| Call | Returns | Rows |
| --- | --- | --- |
| `query_one<T>(sql, args...)` | `T` | Exactly one |
| `query_optional<T>(sql, args...)` | `std::optional<T>` | None or one |
| `query_all<T>(sql, args...)` | `std::vector<T>` | Any number |
| `scalar<T>(sql, args...)` | One value | Exactly one, with one column |
| `execute(sql, args...)` | Rows you convert yourself | Any number |

```cpp
auto shipment = co_await db.query_optional<Shipment>("SELECT id, recipient FROM shipments WHERE id = $1", id);
auto count = co_await db.scalar<weave::i64>("SELECT count(*) FROM shipments WHERE active = $1", true);
auto shipments = co_await db.query_all<Shipment>("SELECT id, recipient FROM shipments WHERE id > $1", id);
co_await db.execute("DELETE FROM shipments WHERE id = $1", id);
```

- `query_one`, `query_optional` and `scalar` fail if there are too many rows. They don't add a `LIMIT`.
- For results too big to hold in memory, use a [stream](docs/usage.md#streaming-and-copy).
- Arguments are sent separately from the SQL, so they are safe from injection. `nullptr` and empty
  optionals become NULL.
- If PostgreSQL can't work out an argument's type, cast it in the SQL: `$1::bigint`.

A [pool](docs/usage.md#pooling) has the same calls. Rarer operations, such as COPY, pipelines and cancel handles, are
behind `db.advanced()`.

## Transactions

```cpp
namespace pg = weave::pg;

co_await pg::transaction(db, [&](pg::Connection &tx) -> weave::Task<void> {
  co_await tx.execute("UPDATE accounts SET balance = balance - $1 WHERE id = $2", amount, from);
  co_await tx.execute("UPDATE accounts SET balance = balance + $1 WHERE id = $2", amount, to);
});
```

It commits if the function succeeds. If it fails or is cancelled, it rolls back and passes the error up.
[More about transactions](docs/usage.md#transactions).

## Connect

```cpp
auto db = co_await weave::pg::connect("postgresql://app@db.example/app?sslmode=verify-full&sslrootcert=ca.pem");
```

- **TLS is required and verified by default.** libpq is less strict, so an existing connection string may
  need a trusted CA.
- `connect(url)`, like `Options::parse`, ignores `PG*` environment variables and password files. `Options::load`
  reads them.
- One connection runs one query at a time. Use a [pool](docs/usage.md#pooling) for more.
- Finish every query before you destroy its connection.

## Learn More

- [Examples](examples/README.md)
- [Usage](docs/usage.md): transactions, prepared statements, pooling, streaming and COPY
- [Connections](docs/connections.md): configuration, TLS, passwords, OAuth, Kerberos and failover
- [Results and diagnostics](docs/observability.md): conversion, errors, notifications and tracing
- [Advanced](docs/advanced.md): pipelines, portals, replication and large objects
- [Migrations](../database/docs/migrations.md)
- [Coming from libpq](docs/api-audit.md)
- [Benchmarks](benchmarks/README.md)

The client is experimental and hasn't had an independent security audit.
