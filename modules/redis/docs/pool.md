# Connection Pooling

| Implemented | Minimum / Behavior |
| --- | --- |
| `Pool::create`, `acquire` | Standalone Redis 6.2+; exclusive `PooledConnection` leases |
| Session reset | RESET permission; restore AUTH, selected RESP and database before reuse |
| Bounded admission | `PoolOptions`: max 16, prewarm 1 by default; capacity range 1..65536 |
| Acquisition deadline | Default 30 s, including waiting, connect and reset; no implicit retry |
| Expiry | Checked at acquisition: idle 5 min, lifetime 30 min by default; zero disables either limit |
| `close`, `stats` | Wake waiters and retire idle sessions; existing leases drain independently |

```cpp
auto pool = co_await weave::redis::Pool::create(std::move(options), {.max_connections = 8});
{
  auto db = co_await pool.acquire();
  co_await db->set("recipient", "Ada");
  auto recipient = co_await db->get("recipient");
} // Return; the next borrower waits for reset.
pool.close();
```

RESET discards open MULTI/WATCH state, selects database zero, deauthenticates and
returns the server to RESP2. The pool then reauthenticates, renegotiates RESP3 when
configured and restores the configured database. Old pushes and diagnostics are
discarded. Reset/connection failure fails that acquisition and retires its transport;
only a later explicit acquisition may create another. Application commands are never replayed.

Configuration and immutable credential/TLS snapshots are retained for reset and
replacement. Passwords require verified TLS, as on ordinary connections. Raw
AUTH/HELLO/RESET and other mode-changing commands remain blocked. Reuse on servers
without RESET or without its ACL permission fails rather than silently skipping reset.

The pool belongs to its creating Context/work-stealing domain. Keep that Context alive
until all pool state, leases and deferred acquisitions drain. Tasks retain pool state
before suspension; destroying the public handle closes admission, not existing leases.
Drain every Connection Task before returning/discarding a lease. Moving the Connection
out, or returning it while borrowed, is a fatal lifetime violation. Moving the lease
itself preserves its stable Connection address. `stats()` is a thread-safe historical
snapshot, not an admission or liveness guarantee.

No background reader, Cluster/Sentinel pool, dedicated-subscription pooling or blocking
pool facade. The [blocking connection](../README.md) remains available independently.
Redis Software/Cloud currently do not advertise RESET support.
[Qualified vendor/version matrix](../tests/live/README.md) |
[RESET reference](https://redis.io/docs/latest/commands/reset/).

[Example](../examples/pool/README.md) uses executable-only `REDIS_USER`/`REDIS_PASSWORD`,
verified TLS by default, and writes `weave:example:pool:a` / `weave:example:pool:b`.
