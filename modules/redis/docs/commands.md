# Typed Commands

All helpers own their arguments before their lazy Task starts. `BlockingConnection`
provides the same methods with `Result<T>` instead of `Task<T>`. Results own their
data; malformed successful replies retire the connection. Use `execute()` for
commands/options not listed here, raw attributes or exact wire-value inspection.

| Family | Helpers | Requirements / Behavior |
| --- | --- | --- |
| Strings and keys | `set`, `del`, `exists`, `increment`, `expire`, `ttl`, `mget`, `mset` | Conditional SET supports NX/XX, PX and KEEPTTL; no implicit retries |
| Hashes | `hget`, `hset`, `hgetall`, `hdel` | Owning ordered field/value pairs; no ORM or name deduplication |
| Lists | `lpush`, `rpush`, `lrange` | Native insertion order and inclusive signed indexes |
| Sets | `sadd`, `srem`, `smembers` | RESP2 arrays / RESP3 sets; server-defined ordering |
| Sorted sets | `zadd`, `zrange`, `zscore` | Round-trip double formatting; infinities preserved; NaN rejected |
| Key scans | `scan` | Opaque unsigned-decimal cursor; COUNT is a hint, not a response bound |
| Publishing | `publish`, `spublish` | SPUBLISH requires Redis 7+; count is not processing acknowledgement |
| Streams | `xadd`, `xrange`, `xread`, `xlen`, `xdel` | Redis 5+; IDs remain exact owning strings |
| Consumer groups | `xgroup_create`, `xreadgroup`, `xack`, `xpending` | Redis 5+; explicit ownership and acknowledgement |
| Pending recovery | `xautoclaim` | Redis 6.2+; Redis 7+ deleted-ID reporting is retained |

Feature minimums are wire-availability limits; [live qualification](../tests/live/README.md)
covers the explicitly listed Redis/Valkey versions, not every older release.
Newer server options remain available through raw commands, not silently emulated.

## Nulls And Numbers

`get`, `hget` and each `mget` element preserve nullopt versus an empty string.
`zscore` preserves an absent member separately from a numeric score. `increment`
uses exact signed 64-bit INCRBY; overflow is a server error, not truncation.
`ttl` retains -1 (no expiration) and -2 (absent); `expire` takes seconds, and
nonpositive lifetimes explicitly request deletion. Conditional/expiring `set`
returns false only for a valid NX/XX non-application, not a transport/server failure.

## Streams

```cpp
co_await db.xgroup_create("orders", "shipping", "0", true);
auto id = co_await db.xadd("orders", {{"recipient", "Ada"}});
auto streams = co_await db.xreadgroup("shipping", "worker-1",
  {{"orders", ">"}}, {.count = 10, .block = std::chrono::milliseconds{1000}});
for (const auto &stream : streams) {
  for (const auto &entry : stream.entries) {
    if (!entry.deleted) {
      // Process entry.fields before explicitly acknowledging entry.id.
      co_await db.xack(stream.key, "shipping", {entry.id});
    }
  }
}
```

Existing groups return BUSYGROUP; applications choose whether to recover that error.
There is no automatic ACK, replay, claim, delivery retry or exactly-once guarantee.
Deleted pending payloads set `StreamEntry::deleted`; they are not empty records.
`xautoclaim` explicitly transfers pending ownership and returns the continuation ID,
claimed entries and any deleted IDs reported by the server. `deleted_ids` is absent
before Redis 7, distinct from a reported empty list. `xpending` is inspection.

No BLOCK option means nonblocking; BLOCK zero waits indefinitely. Native BLOCK expiry
returns an empty stream-read list without closing the session. A caller `timeout()`
cancels/drains the operation and retires the session, because cancellation does not
prove whether a consumer-group delivery was added to its pending list. `no_ack` is
an explicit XREADGROUP-only opt-out from pending-entry tracking, not processing success.

[Runnable stream example](../examples/streams/README.md) | [Protocol and lifetime contracts](usage.md)
