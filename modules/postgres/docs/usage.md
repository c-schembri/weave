# PostgreSQL Usage

Start with the [overview](../README.md) and the [examples](../examples/README.md).

- [Query methods](#query-methods) and [reading rows](#reading-rows)
- [Transactions](#transactions)
- [Avoiding copies](#borrowed-inputs)
- [Pooling](#pooling)
- [Streaming and COPY](#streaming-and-copy)
- [Text encoding and quoting](#encoding-and-quoting)
- [Lifetime and cancellation](#ownership-and-cancellation)
- [Blocking use](#blocking-use)

## Query Methods

| Method | Use it for |
| --- | --- |
| `query_one`, `query_optional`, `query_all`, `scalar` | [Rows as structs or values](../README.md#choose-a-query) |
| `execute` | One statement with parameters |
| `query` | SQL without parameters, including several statements |
| `prepare`, `execute_prepared` | Statements you run often |
| `stream` | [Big results, row by row](#streaming-and-copy) |
| `batch` | Several commands in one trip |

Everything else is on `db.advanced()`: [pipelines](advanced.md#pipelines), [COPY](#streaming-and-copy),
[borrowed inputs](#borrowed-inputs), cancel handles, encodings and connection details. It is the same connection, so
the same rules apply.

An SQL error fails the Task. To get it as a value instead, use `query_outcomes`, `execute_outcome` or
`execute_prepared_outcome` there. Lost connections still fail the Task.

`query` stops at the first statement that fails.

## Reading Rows

Results own their data, so they outlive the connection.

```cpp
const auto &row = result.rows.front(); // Check for an empty result first.
auto weight = co_await row["weight"].unwrap_as<double>();
auto notes = co_await row["notes"].unwrap_as<std::optional<std::string_view>>();
auto shipment = co_await row.unwrap_as<Shipment>();
```

`unwrap_as` fails the Task if the value doesn't convert. Outside a Task, or to handle the error yourself, use
`as`, which returns a `Result`. For many rows, `result.decoder<T>()` looks up the columns once. See
[conversion rules](observability.md#primitive-access) and [struct rules](observability.md#struct-access).

## Transactions

```cpp
auto total = co_await weave::pg::transaction(
  database,
  [](weave::pg::Connection &tx) {
    return tx.scalar<weave::i64>("SELECT sum(balance)::bigint FROM accounts");
  },
  {.isolation = weave::pg::Isolation::serializable, .read_only = true});
```

- It returns whatever the function returns. The options are optional.
- After a failure, `last_error()` still has the server's message for it.
- Ignoring an SQL error inside the function doesn't help: PostgreSQL refuses to commit, so the transaction
  rolls back and fails.
- `transaction(pool, body)` borrows a connection from a [pool](#pooling) for it.
- Transactions don't nest, and aren't retried after a deadlock or serialization failure.
- If rolling back fails, the connection closes. The server then rolls back by itself.
- If the connection is lost during the commit, you can't tell whether it happened.

## Borrowed Inputs

Normal calls copy your SQL and parameters. To avoid that in hot paths, use the `_borrowed` methods on `db.advanced()`:

```cpp
const std::array parameters{
  weave::pg::ParameterView{.data = "42", .type = 23}
};

auto result = co_await database.execute_borrowed("SELECT $1::int", parameters);
```

**Keep the SQL, the array and everything it points to alive and unchanged until the Task finishes**, even
if it is cancelled. Don't pass temporaries.

`prepare_borrowed`, `execute_prepared_borrowed` and the `_outcome_borrowed` versions work the same way. See
the [example](../examples/queries/borrowed.cpp).

## Pooling

```cpp
auto pool = co_await weave::pg::Pool::create("postgresql://app@db.example/app", {.max_connections = 16});
auto shipments = co_await pool.query_all<Shipment>("SELECT id, recipient FROM shipments WHERE id > $1", id);
co_await weave::pg::transaction(pool, [&](weave::pg::Connection &tx) {
  return tx.execute("DELETE FROM shipments WHERE id = $1", id);
});
```

A pool has `execute`, `query_one`, `query_optional`, `query_all` and `scalar`. Each borrows a connection and returns
it, so two calls may use different sessions. For streams, `last_error()` or several statements on one session, borrow
one yourself:

```cpp
{
  auto database = co_await pool.acquire();
  co_await database->execute("SET search_path = shipping");
  auto count = co_await database->scalar<weave::i64>("SELECT count(*) FROM shipments");
} // The connection goes back to the pool here.
```

| `PoolOptions` | Default | Meaning |
| --- | ---: | --- |
| `max_connections` | 16 | Most connections at once |
| `min_connections` | 1 | Opened at startup. Zero waits until the first use |
| `acquire_timeout` | 30 s | Longest wait for a connection, including connecting |
| `idle_timeout` | 5 min | Close connections unused this long. Zero never does |
| `max_lifetime` | 30 min | Replace connections this old. Zero never does |

**Between uses**, the pool rolls back open transactions and runs `DISCARD ALL`. Settings, temporary tables,
prepared statements, `LISTEN` and advisory locks don't carry over. If this fails, the connection is closed
and that `acquire` fails.

**Before returning a connection:**

- Finish every query, stream and pipeline on it.
- Don't keep references, prepared statement names or cancel handles from it.
- Don't move the connection out of its lease.

Call `discard()` instead to close a connection you don't trust.

**Threads:** a pool belongs to the Context that created it, or to one work-stealing Runtime. With a
worker-affine Runtime, create one pool per worker. The Context must outlive the pool.

`close()` stops new acquires and closes idle connections. Borrowed ones close when they come back. Pools
don't support replication connections, and never retry a query.

## Streaming And COPY

For big results, handle rows as they arrive:

```cpp
auto rows = co_await database.stream("SELECT id FROM shipments WHERE id > $1", first);
while (auto row = co_await rows.next()) {
  auto id = co_await row["id"].unwrap_as<weave::i64>();
}
```

You can use the connection again after the last row. To stop early, call `finish()`, which skips the rest.
Dropping an unfinished stream closes the connection.

For SQL with several statements, use `start_rows` and `read_row` on `db.advanced()`.

To receive rows in groups, use `db.advanced().exchange(sql, {.chunk_rows = 256})`. See
[mixed exchanges](advanced.md#mixed-exchanges).

On `db.advanced()`, `start_copy`, `write_copy`, `read_copy` and `end_copy` run a `COPY`. To read into your own buffer:

```cpp
std::array<std::byte, 8192> buffer;

while (auto received = co_await database.advanced().read_copy(buffer)) {
  auto bytes = std::span{buffer}.first(received->size);
  // Use the bytes before the next read.
}
```

Large messages arrive in pieces, and `received->end_of_message` marks the last one. An empty message is
valid; only `nullopt` means the end.

## Encoding And Quoting

These are on `db.advanced()`. Text is sent and received as is. `set_client_encoding` changes the session's encoding.

Use parameters rather than building SQL from text. When you can't, for example for a table name,
`escape_identifier` and `escape_literal` return quoted text. Don't change the encoding before you use it.

`change_password` sends a hash, not the password. See [passwords](connections.md#passwords).

## Ownership And Cancellation

- **One operation at a time.** A connection is not thread-safe.
- **Creating a Task reserves the connection**, even before you await it.
- **Cancelling a running query closes the connection.** PostgreSQL may still finish it.

To stop a query but keep the connection, use a `CancelHandle` from
`db.advanced().cancel_handle()`: call `request()`, then keep waiting for the
query. It may have finished anyway. See
[cancellation and reset](connections.md#cancellation-and-reset).

`disconnect()` says goodbye to the server. `close()` just drops the connection.

After a failure, `last_failure()` explains what happened. See [diagnostics](observability.md#diagnostics).

## Blocking Use

`BlockingConnection` blocks your thread and returns `Result<T>`. It has the same methods except `query_one`,
`query_optional`, `query_all`, `scalar`, `stream` and `transaction`. Don't use it inside a Task. There is no blocking pool, but you can drive a normal one with `Context::run`.
