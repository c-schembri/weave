# Redis Sentinel

`Sentinel` finds the current primary server and moves to the new one after a failover.

```cpp
auto db = co_await weave::redis::Sentinel::connect({
  .sentinels = {{"sentinel-a.example", 26379}, {"sentinel-b.example", 26379}},
  .service = "shipping",
});
co_await db.set("recipient", "Ada");
auto recipient = co_await db.get("recipient");
co_await db.disconnect();
```

It has the same methods as a normal connection.

- **The command that hits a failover fails, and isn't repeated.** It may or may not have run. The next call
  finds the new primary.
- Weave checks that the server really is the primary. This doesn't guarantee that an old primary has
  stopped, or that no writes are lost.
- `sentinel` and `connection` have separate TLS and login settings. The host and port in them are ignored.
- A failed certificate or login check stops the search; other servers aren't tried.
- By default, each Sentinel gets 500 ms to answer, and each data server 2 s.
- `refresh()` looks for the primary now. `primary()` and `sentinels()` show the last known addresses.
- Weave doesn't watch for failovers in the background.
- A client runs one operation at a time. Finish every Task before you move or destroy it.
- `BlockingSentinel` does the same but blocks your thread.

Sentinel passwords need Redis 5.0.1+, and user names 6.2+. Reading from replicas and subscriptions aren't
supported.

The [example](../examples/sentinel/README.md) overwrites `weave:example:sentinel:recipient`. It reads
`REDIS_SENTINEL_USER` and `REDIS_SENTINEL_PASSWORD` for Sentinel, and `REDIS_USER` and `REDIS_PASSWORD` for
the data server.

[Running Sentinel](https://redis.io/docs/latest/operate/oss_and_stack/management/sentinel/)
