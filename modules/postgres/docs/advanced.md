# PostgreSQL Advanced Features

Most programs only need the [usage guide](usage.md). The rules there still apply: use one operation at a
time unless noted, and keep the connection alive until every Task finishes.

- [Pipelines](#pipelines)
- [Portals](#portals)
- [Mixed exchanges](#mixed-exchanges)
- [Replication](#replication)
- [Large objects](#large-objects)

## Pipelines

A pipeline sends several commands without waiting for each answer. If you just want to run a list of
commands, `batch` is simpler.

```cpp
auto pipeline = database.pipeline();
if (!pipeline) {
  co_await weave::fail(pipeline.error());
}

auto command = pipeline->execute({"SELECT $1::int", {{"42", 23}}});
if (!command) {
  co_await weave::fail(command.error());
}

if (auto barrier = pipeline->sync(); !barrier) {
  co_await weave::fail(barrier.error());
}

co_await pipeline->flush();

while (auto result = co_await pipeline->next()) {
  // result->id matches the command. Results arrive in order.
}

if (auto finished = pipeline->finish(); !finished) {
  co_await weave::fail(finished.error());
}
```

Adding commands only queues them.

- **`sync()`** marks a recovery point. After an SQL error, PostgreSQL skips commands until the next one.
  It is never added for you.
- **`flush()`** sends everything and reads the answers.
- **`next()`** returns the next result.
- **`finish()`** gives the connection back. Every result must have been read first.

Dropping an unfinished pipeline closes the connection. Nothing is retried.

`send()` and `receive()` do the two halves of `flush()` separately. `request_flush()` asks the server to
send its answers early.

### Large Results

Set `RowOptions::chunk_rows` to receive rows in groups. The queue is limited, so **read results while you
send**, or `flush` can wait forever:

```cpp
co_await weave::scope([&](weave::TaskScope &tasks) -> weave::Task<void> {
  auto transport = tasks.spawn(weave::when_all(pipeline.send(), pipeline.receive()));
  if (!transport) {
    co_await weave::fail(transport.error());
  }

  co_await consume(pipeline);
});
```

Keep the pipeline outside the scope. Don't spawn `send` and `receive` as separate tasks.

Rows from an unfinished command can still be followed by an error.

## Portals

A portal fetches a large result one page at a time:

```cpp
co_await database.query("BEGIN");
co_await database.open_portal("items", "SELECT id FROM items ORDER BY id");

weave::pg::ResultSet page;
do {
  page = co_await database.fetch("items", 64);
  // Use page.rows.
} while (page.suspended);

co_await database.close_portal("items");
co_await database.query("COMMIT");
```

`suspended` means more rows are waiting. Close portals before you commit. `describe_portal` returns the
columns without fetching.

## Mixed Exchanges

`exchange(sql)` runs SQL that mixes queries and COPY. Call `next()` for each event:

| Event | Meaning |
| --- | --- |
| `ResultSet` | Rows, part of the rows, or a finished command |
| `CopyFormat` | A COPY has started |
| `std::vector<std::byte>` | COPY data from the server |
| `CopyDone` | The server has finished sending data |
| Empty | Everything has finished |

While the server is receiving COPY data, use `write(span)` and then `finish_send()`. Read events until the
empty one, then call `finish()`. Dropping an unfinished exchange closes the connection.

With `chunk_rows` set, rows arrive in groups, followed by an empty result with the command tag. If the
query fails, groups you already have may be incomplete.

## Replication

Weave carries replication messages, but doesn't interpret them. Decoding WAL, saving it, sending feedback
and following timelines are up to you.

- Choose physical or database replication in the connection options.
- Use `query` for `IDENTIFY_SYSTEM`, and `start_copy` or `exchange` for `START_REPLICATION` and
  `BASE_BACKUP`.
- You can read and write at the same time.
- `finish_copy_send()` ends only your side. Stop reading before you call `end_copy()`, which discards
  whatever is left.
- Prepared statements, portals, batches and pipelines don't work on these connections.

## Large Objects

`pg::lo` creates, opens, reads, writes, seeks, truncates and removes large objects.

- Use them inside a transaction that you start yourself. Descriptors stop working when it ends.
- Blocking import and export copy whole files on the client machine. Export overwrites the file, and can
  leave part of it behind if it fails.

## Blocking Versions

`BlockingPipeline` and `BlockingExchange` work the same way but block. Don't send a lot before reading:
both sides can end up waiting for each other.
