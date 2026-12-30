# Redis

A native Redis client. It doesn't use hiredis or need a Runtime. Include `<weave/redis.hpp>` and link
`weave::redis`.

```cpp
#include <weave/redis.hpp>

weave::Task<void> example(weave::redis::Options options)
{
  auto db = co_await weave::redis::connect(std::move(options));
  co_await db.set("recipient", "Ada");
  auto recipient = co_await db.get("recipient"); // Empty if the key doesn't exist.
  co_await db.disconnect();
}
```

- **TLS is required and verified by default.** Set `plaintext = true` for a server without TLS. Passwords
  are never sent that way.
- A connection runs one operation at a time.
- Nothing is retried for you.

## What It Covers

| Feature | Needs | Guide |
| --- | --- | --- |
| Strings, hashes, lists, sets, sorted sets | Any supported server | [Commands](docs/commands.md) |
| Streams and consumer groups | Redis 5+ | [Commands](docs/commands.md#streams) |
| Any other command | Any supported server | [Usage](docs/usage.md) |
| Pipelines and transactions | Any supported server | [Usage](docs/usage.md#pipelines-and-transactions) |
| Publish and subscribe | Sharded channels need Redis 7+ | [Pub/sub](docs/pubsub.md) |
| Connection pool | Redis 6.2+ | [Pool](docs/pool.md) |
| Cluster | Redis 3+ | [Cluster](docs/cluster.md) |
| Sentinel | Redis 2.8.12+ | [Sentinel](docs/sentinel.md) |
| RESP3, user names, TLS | Redis 6+ | [Usage](docs/usage.md) |

It was [tested](tests/live/README.md) with Redis 8.10.2 and Valkey 9.1.2. Other versions should work, but
haven't been tested.

[Usage guide](docs/usage.md) | [Command examples](examples/commands/README.md)
