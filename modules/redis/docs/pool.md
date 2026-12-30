# Redis Connection Pool

```cpp
auto pool = co_await weave::redis::Pool::create(std::move(options), {.max_connections = 8});
{
  auto db = co_await pool.acquire();
  co_await db->set("recipient", "Ada");
  auto recipient = co_await db->get("recipient");
} // The connection goes back to the pool here.
pool.close();
```

The pool needs Redis 6.2+ and permission to run `RESET`. Redis Cloud and Redis Software don't list `RESET`
as supported.

| `PoolOptions` | Default |
| --- | --- |
| Most connections | 16 |
| Opened at startup | 1 |
| Longest wait for a connection | 30 s |
| Close if unused for | 5 min |
| Replace after | 30 min |

- **Each connection is reset before it is used again**, then logged in and set up as before. If that fails,
  your `acquire` fails.
- Finish every operation before returning a connection, and don't move it out of its lease.
- `close()` stops new acquires, but doesn't wait for borrowed connections.
- A pool belongs to the Context that created it, or to one work-stealing Runtime. Keep the Context alive
  until every connection is back.
- Commands are never retried.

There is no pool for Cluster, Sentinel, subscriptions or blocking connections.

The [example](../examples/pool/README.md) overwrites `weave:example:pool:a` and `weave:example:pool:b`.
