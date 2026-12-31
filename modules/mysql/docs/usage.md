# MySQL Usage

Start with the [overview](../README.md) and the [examples](../examples/README.md).

- [Connecting](#connecting), [queries](#queries), [parameters](#parameters) and [transactions](#transactions)
- [Reading rows](#reading-rows) and [streaming](#streaming)
- [Pooling](#pooling) and [blocking use](#blocking-use)
- [Security](#security), [errors and cancellation](#errors-and-cancellation)
- [Not supported](#not-supported)
- [Testing](#test-against-a-server) and [benchmarks](#benchmarks)

## Connecting

```cpp
auto db = co_await weave::mysql::connect("mysql://app:secret@db.example:3306/shipping");
```

`Pool::create` and `BlockingConnection::connect` take the same URLs. For more settings, fill in `Options`, or start
from `Options::parse(url)`.

- TLS is on and verified. Add `?ssl-mode=disabled` to turn it off. No other option is accepted.
- Percent-encode special characters in the user name, password and database: `@` is `%40`, `/` is `%2F`.
- `connect(std::getenv("MYSQL_URL"))` fails with an error if the variable isn't set.

## Queries

| Call | Use it for |
| --- | --- |
| `query_one<T>(sql, args...)` | Exactly one row, as a struct |
| `query_optional<T>(sql, args...)` | One row or none |
| `query_all<T>(sql, args...)` | Every row, in a `std::vector<T>` |
| `scalar<T>(sql, args...)` | One value |
| `execute(sql, args...)` | One result, as rows you convert yourself |
| `prepare(sql)`, then `Statement::execute(parameters)` | Statements you run often |
| `query(sql)` | Several results, such as from a stored procedure |
| `stream(sql, args...)` | Large results, row by row |
| `batch(commands)` | Several commands in order. SQL errors come back with the results |
| `reset()` | Clear the session state |

- To send several statements separated by `;`, set `Options::multi_statements = true`.
- A batch runs one command after another. It isn't faster, and isn't a transaction.
- `execute` fails with `ClientError::multiple_results` if there is more than one result.

## Parameters

Use `?` in the SQL. Never build SQL from user input.

```cpp
auto shipment = co_await db.query_optional<Shipment>("SELECT id, recipient FROM shipments WHERE id = ?", id);
co_await db.execute("DELETE FROM shipments WHERE id = ?", id);
```

A parameter can be a number, boolean, string, bytes, date, time or exact decimal. `nullptr` and empty
optionals become NULL. For a list built at run time, pass a `std::vector<Parameter>`.

Normal calls copy your SQL and parameters. The `_borrowed` versions don't, so **keep everything you pass
alive and unchanged until the Task finishes**, even if it is cancelled.

`send_long_data` sends a large value in pieces. Then run the statement with an empty string or bytes at
that position.

With GCC 15, if you write a parameter list in braces, put it in a named array first. A compiler bug breaks nested lists inside `co_await`.

## Transactions

```cpp
namespace mysql = weave::mysql;

co_await mysql::transaction(db, [&](mysql::Connection &tx) -> weave::Task<void> {
  co_await tx.execute("UPDATE accounts SET balance = balance - ? WHERE id = ?", amount, from);
  co_await tx.execute("UPDATE accounts SET balance = balance + ? WHERE id = ?", amount, to);
});
```

- It commits if the function succeeds. If it fails or is cancelled, it rolls back and passes the error up.
- It returns whatever the function returns.
- Set the isolation level or read-only mode with `TransactionOptions` as the last argument.
- Transactions don't nest, and aren't retried after a deadlock.
- MySQL commits at once on schema changes such as `CREATE TABLE`, so keep them out.
- If the connection is lost during the commit, you can't tell whether it happened.

## Reading Rows

Results own their data and outlive the connection.

```cpp
const auto &row = result.rows.front(); // Check for an empty result first.
auto weight = co_await row["weight"].unwrap_as<double>();
auto shipment = co_await row.unwrap_as<Shipment>();
```

- `unwrap_as` fails the Task if the value doesn't convert. `as` returns a `Result` for you to check.
- NULL fails unless you ask for a `std::optional`.
- Numbers that don't fit fail.
- Names must match exactly, including case. Duplicate names fail.
- `string_view` values point into the row. `std::string` makes a copy.
- Use `Decimal` for exact numbers. Dates aren't converted between time zones.

To map names that differ, use `weave::db::RowTraits`.

## Streaming

```cpp
auto stream = co_await db.stream("SELECT id FROM shipments");
while (auto row = co_await stream.next()) {
  auto id = co_await row["id"].unwrap_as<weave::i64>();
}
co_await stream.finish();
```

- Call `finish()` before using the connection again. Dropping an unfinished stream closes the connection.
- For several results, call `next_result()` after each one ends.

## Pooling

```cpp
auto pool = co_await weave::mysql::Pool::create(url, {.max_connections = 8});
auto shipments = co_await pool.query_all<Shipment>("SELECT id, recipient FROM shipments WHERE id > ?", id);
co_await weave::mysql::transaction(pool, [&](weave::mysql::Connection &tx) {
  return tx.execute("DELETE FROM shipments WHERE id = ?", id);
});
```

- A pool has `execute`, `query_one`, `query_optional`, `query_all` and `scalar`. Each borrows a connection and
  returns it, so two calls may use different sessions.
- For streams, `last_failure()` or several statements on one session, borrow one yourself:
  `auto db = co_await pool.acquire()`, then `db->execute(...)`.

- The session is reset before it is used again. Transactions, temporary tables, variables and locks don't
  carry over.
- Finish every query, statement and stream before returning a connection.
- `discard()` closes a connection you don't trust.
- `close()` stops new acquires, but doesn't wait for borrowed connections.
- A pool belongs to the Context that created it, or to one work-stealing Runtime.
- Set a database in the options. A reset can't undo a later `USE` if you didn't.

## Blocking Use

```cpp
auto db = weave::mysql::BlockingConnection::connect(options);
if (!db) {
  return weave::report_error(db);
}

auto result = db->execute("SELECT 42 AS id");
if (!result) {
  return weave::report_error(result);
}
```

It blocks your thread, and has the same methods except `query_one`, `query_optional`, `query_all`, `scalar`
and `transaction`. Use it from one thread, and never inside a Task.

## Security

- The server's certificate and hostname are always checked. For a private CA or a client certificate, set
  `Options::tls`.
- `plaintext = true` turns off encryption. Even then, Weave never sends the password itself, so some
  `caching_sha2_password` logins will fail.
- It supports `caching_sha2_password` and `mysql_native_password`.
- Weave wipes its own copies of passwords where it can, but can't wipe yours.
- It doesn't read option files or environment variables.

Size limits in the options apply to each message or result. They aren't an exact cap on memory.

## Errors And Cancellation

- After an SQL error, you can keep using the connection. `last_failure()` has the number, SQLSTATE and
  message until the next command.
- After a lost connection or a cancelled query, the connection is closed. **The server may still finish the
  query.**
- `Options::command_timeout` limits each command. Reaching it fails with `timed_out` and closes the
  connection. Streams and migrations aren't limited.
- Nothing is retried or reconnected for you.
- A connection isn't thread-safe. Creating a Task reserves it, even before you await it.
- `disconnect()` says goodbye to the server. `close()` just drops the connection.

## Not Supported

Compression, `LOCAL INFILE`, server cursors, query attributes, session tracking, replication, the X Protocol
and other login methods.

## Test Against A Server

These tests start their own private MySQL server. They never use one you already run. You need `mysqld`,
`mysql` and the `openssl` program.

```sh
cmake -S . -B build/mysql -DWEAVE_MODULES="mysql;runtime" -DWEAVE_BUILD_TESTS=ON \
  -DWEAVE_MYSQL_TEST_SERVER=/path/to/mysqld -DWEAVE_MYSQL_TEST_CLIENT=/path/to/mysql
cmake --build build/mysql --config Release --parallel 4
ctest --test-dir build/mysql -C Release -R "mysql|package_components_mysql" --output-on-failure --no-tests=error
```

## Benchmarks

This compares Weave with MySQL's own C client, and needs its SDK:

```sh
cmake -S . -B build/mysql -DWEAVE_MODULES="mysql;runtime" \
  -DWEAVE_MYSQL_BENCHMARKS=ON -DWEAVE_MYSQL_NATIVE_ROOT=/path/to/mysql-sdk
cmake --build build/mysql --config Release --target weave_mysql_compare
python modules/mysql/tests/live.py --server /path/to/mysqld --client /path/to/mysql \
  --test /path/to/weave_mysql_compare --test-timeout 180
```

To compare two builds of Weave, use [paired.py](../benchmarks/paired.py):

```sh
export WEAVE_MYSQL_BENCHMARK_BEFORE=/absolute/path/to/before/weave_mysql_compare
export WEAVE_MYSQL_BENCHMARK_AFTER=/absolute/path/to/after/weave_mysql_compare
export WEAVE_MYSQL_PAIRED_SETTLE_SECONDS=60
python modules/mysql/tests/live.py --server /path/to/mysqld --client /path/to/mysql \
  --test modules/mysql/benchmarks/paired.py --test-timeout 600 \
  --client-cpus 0,2,4,6 --server-cpus 1,3,5,7 > paired.csv 2> paired.log
```

Give the client and server different CPUs. On Windows, the settle time can be 0. There are no published
results yet. See the [benchmark rules](../../../development/benchmarks/README.md).
