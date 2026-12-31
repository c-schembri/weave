# Redis Usage

- [Any command](#any-command)
- [Pipelines and transactions](#pipelines-and-transactions)
- [RESP3 and push messages](#resp3-and-push-messages)
- [Errors and cancellation](#errors-and-cancellation)
- [Security and limits](#security-and-limits)
- [Blocking use](#blocking-use)
- [Examples](#examples)

For everyday commands such as `get` and `set`, see [commands](commands.md).

## Any Command

`execute` sends any normal command. Pass each argument separately; nothing is split or quoted:

```cpp
auto reply = co_await db.execute({"MGET", "first", "second"});
for (const auto &value : reply.elements) {
  if (value.kind == weave::redis::ValueKind::bulk_string) {
    // value.text holds the bytes.
  }
}
```

- Replies own their data and outlive the connection.
- A missing value and an empty one are different.
- Maps hold keys and values one after the other.

Commands that change how the connection works are refused: `AUTH`, `HELLO`, `RESET`, `CLIENT`,
`SUBSCRIBE`, `MONITOR`, `SHUTDOWN`, `QUIT` and replication commands. Use the options or the matching Weave
API.

## Pipelines And Transactions

- **`pipeline(commands)`** sends many commands at once and returns the replies in order. A failed command
  is an error value in the list; the others still run.
- **`transaction(commands)`** wraps them in `MULTI` and `EXEC`. If one fails while running, **Redis doesn't
  undo the others**. A null reply means a watched key changed and nothing ran.

## RESP3 And Push Messages

Set `protocol = Protocol::resp3` to use RESP3. If the server doesn't support it, connecting fails.

Push messages are queued separately from replies. Use `take_push()` to get a queued one, or `next_push()` to
wait for one. You can't run a command while `next_push()` is waiting.

## Errors And Cancellation

- A server error fails the Task. `last_failure()` has the message, and you can keep using the connection.
- **Cancelling a running command closes the connection.** The server may still have done it.
- `command_timeout` limits every command, and `weave::timeout` a single one. Either closes the connection.
  `connect_timeout` covers the whole connection setup.
- A second operation at the same time fails with `busy`. That isn't a lock, so don't share a connection
  between threads.
- Creating a Task reserves the connection. Finish or destroy it before you move or destroy the connection.

`disconnect()` ends TLS properly. `close()` just drops the connection.

## Security And Limits

- The certificate and hostname are always checked. For a private CA or a client certificate, set
  `options.tls`.
- `plaintext` can't be combined with a user name or password.
- Weave wipes its own copies of passwords where it can, but can't wipe yours.
- The options limit the size, number and depth of values. Requests that are too big are refused; replies
  that are too big close the connection. This isn't an exact cap on memory.

## Blocking Use

`BlockingConnection` has the same methods, but returns `Result<T>` and blocks your thread. Don't use it
inside a Task. `next_push()` can block forever.

## Examples

Build with `WEAVE_BUILD_EXAMPLES=ON`. Most programs take a port and an optional `--plaintext`, and read
`REDIS_USER` and `REDIS_PASSWORD`.

| Program | What it changes on the server |
| --- | --- |
| `redis_key_value` | Overwrites `weave:example:recipient` |
| `redis_batch` | Overwrites `weave:example:counter`. Needs RESP3 |
| `redis_streams` | Adds and removes one entry in `weave:example:events` |
| `redis_pubsub` | Sends one message on `weave:example:messages` |

Each guide links its own example. There is no independent security audit.
