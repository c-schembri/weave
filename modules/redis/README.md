# Redis

Native asynchronous RESP2/RESP3 client. Reuses portable Database pool inventory;
no hiredis, SQL vendor SDK or Runtime dependency.
Link `weave::redis`; include `<weave/redis.hpp>`.

```cpp
#include <weave/redis.hpp>

weave::Task<void> example(weave::redis::Options options)
{
  auto db = co_await weave::redis::connect(std::move(options));
  co_await db.set("recipient", "Ada");
  auto recipient = co_await db.get("recipient");
  // recipient is an owning optional<string>; nullopt means the key is absent.
  co_await db.disconnect();
}
```

Run inside a Context or Runtime. TLS verifies the certificate and hostname by default;
set `options.tls` for private trust or mTLS. `plaintext = true` is an explicit opt-in
for unauthenticated connections only. Password-only and ACL `user`/`password` AUTH
require verified TLS. Nonzero `database` sends SELECT during startup.
Set `protocol = Protocol::resp3` for HELLO 3 negotiation, without fallback.

| Implemented | Requirements |
| --- | --- |
| `connect`, `disconnect`, local `close` | Standalone TCP/TLS; OpenSSL 3.5+ |
| `ping`, `get`, unconditional `set` | Binary-safe owned keys/values |
| Typed keys, hashes, lists, sets, sorted sets and scans | [Commands](docs/commands.md); same asynchronous/blocking methods |
| Streams and consumer groups | Redis 5+; XAUTOCLAIM 6.2+; explicit ACK/claim policy |
| Publishing | PUBLISH; SPUBLISH requires Redis 7+ |
| Dedicated pub/sub sessions | [Channels/patterns](docs/pubsub.md); sharded subscriptions require Redis 7+; async/blocking |
| Cluster primary routing | [Discovery, MOVED/ASK and explicit refresh](docs/cluster.md); Cluster 3+, SHARDS 7+; async/blocking |
| Sentinel discovery/failover | [Verified primary, separate credentials and no replay](docs/sentinel.md); Redis 2.8.12+; Sentinel ACL 6.2+ |
| Connection pooling | [Bounded leases and reset before reuse](docs/pool.md); Redis 6.2+ and RESET permission |
| `execute({"INCR", "counter"})` | Owned RESP2/RESP3 replies, attributes and streamed encodings |
| Bounded push delivery | RESP3; explicit `take_push()` / `next_push()`, no background reader |
| `pipeline` and `transaction` | Ordered outcomes; bounded duplex windows; explicit MULTI/EXEC |
| `BlockingConnection` | Same protocol engine; private caller-thread Context |
| AUTH and SELECT | ACL usernames require Redis 6+; TLS requires a TLS-enabled server |
| Bounds, cancellation and diagnostics | Configurable wire bytes, arguments, values, depth and line limits |
| Coverage-guided parser fuzzing | [Clang/libFuzzer + ASan](tests/fuzz/README.md); RESP2/RESP3 and fragmentation invariants |
| Live server/vendor qualification | [Redis 8.10.2 / Valkey 9.1.2](tests/live/README.md); Linux Debug/Release/ASan and work-stealing |

Other vendor/version/deployment combinations remain unqualified; feature minimums
describe wire availability, not recommendations to deploy obsolete releases.

[Command examples](examples/commands/README.md) | [Usage and contracts](docs/usage.md)
