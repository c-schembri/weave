# Redis Commands

These methods return ready-to-use C++ types. For anything else, use
[`execute`](usage.md#any-command). `BlockingConnection` has the same methods.

| Kind | Methods |
| --- | --- |
| Strings and keys | `set`, `get`, `del`, `exists`, `increment`, `expire`, `ttl`, `mget`, `mset` |
| Hashes | `hget`, `hset`, `hgetall`, `hdel` |
| Lists | `lpush`, `rpush`, `lrange` |
| Sets | `sadd`, `srem`, `smembers` |
| Sorted sets | `zadd`, `zrange`, `zscore` |
| Scanning | `scan` |
| Publishing | `publish`, and `spublish` on Redis 7+ |
| Streams | `xadd`, `xrange`, `xread`, `xlen`, `xdel` |
| Consumer groups | `xgroup_create`, `xreadgroup`, `xack`, `xpending`, and `xautoclaim` on Redis 6.2+ |

## Good To Know

- `get`, `hget`, `mget` and `zscore` return an empty optional for something that doesn't exist.
- `ttl` returns -1 if the key never expires, and -2 if it doesn't exist.
- `expire` with zero or less deletes the key.
- `set` can apply only if the key exists or doesn't. It returns false if it didn't apply.
- `increment` fails if the number gets too big.
- `scan` may return more or fewer keys than you ask for. Continue with the cursor it returns.

## Streams

```cpp
co_await db.xgroup_create("orders", "shipping", "0", true);
auto id = co_await db.xadd("orders", {{"recipient", "Ada"}});
auto streams = co_await db.xreadgroup("shipping", "worker-1",
  {{"orders", ">"}}, {.count = 10, .block = std::chrono::milliseconds{1000}});
for (const auto &stream : streams) {
  for (const auto &entry : stream.entries) {
    if (!entry.deleted) {
      // Process entry.fields before you acknowledge entry.id.
      co_await db.xack(stream.key, "shipping", {entry.id});
    }
  }
}
```

- **You must acknowledge entries yourself.** An entry can arrive more than once, so handle repeats.
- Creating a group that exists fails with `BUSYGROUP`. You can usually ignore that.
- Without `block`, reads return at once. A `block` of zero waits forever.
- To limit a read, prefer `block`. `weave::timeout` closes the connection, and the entry may already have
  been handed to you.
- `command_timeout` doesn't cut off reads that use `block`.
- `xautoclaim` takes over entries another worker didn't finish.
- `no_ack` skips tracking, so a crash can lose entries.

[Stream example](../examples/streams/README.md) | [Usage guide](usage.md)
