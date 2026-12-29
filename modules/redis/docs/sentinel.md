# Sentinel

| Implemented | Minimum / Behavior |
| --- | --- |
| `Sentinel::connect`, `BlockingSentinel::connect` | Sentinel v2 / Redis 2.8.12+; GET-MASTER-ADDR-BY-NAME plus data-server ROLE |
| Typed commands, pipelines, transactions and pushes | Same owning methods and protocol engine as `Connection` |
| Separate connection policies | Independent Sentinel/data TLS, credentials, protocol and limits |
| Sentinel authentication | Password-only: 5.0.1+; ACL usernames: 6.2+; always verified TLS |
| RESP3 / native TLS | Redis 6+; HELLO never silently falls back |
| Explicit failover | Retire on transport loss/READONLY; a later caller operation rediscovers before sending |
| `refresh`, `primary`, `sentinels` | Explicit rediscovery and owning address snapshots; no background watcher |
| Optional peer discovery | `discover_sentinels`; bounded, validated SENTINEL SENTINELS metadata |

```cpp
auto db = co_await weave::redis::Sentinel::connect({
  .sentinels = {{"sentinel-a.example", 26379}, {"sentinel-b.example", 26379}},
  .service = "shipping",
});
co_await db.set("recipient", "Ada");
auto recipient = co_await db.get("recipient");
co_await db.disconnect();
```

TLS verifies each selected endpoint. `sentinel` and `connection` options own
separate trust/credential snapshots; passwords never go over plaintext. Their
host/port fields are replaced by discovered endpoints. Sentinel database must be
zero; the data policy may select another database.

The failed application operation is **never replayed**, including an uncertain
write, a pipeline or EXEC. READONLY outcomes and EXECABORT retire the data session
for rediscovery on a later explicit call. Raw session controls are rejected; use
the explicit transaction helper. No replica-read, subscription replay or INFO-based
fallback for servers without ROLE. ROLE checks are not a fencing or durability guarantee.

One discovery deadline covers Sentinel attempts, ROLE checks and cooperative stale-primary
waits. Per-Sentinel probes default to 500 ms; data connection/ROLE attempts to 2 s.
Unknown services and unreachable Sentinels have distinct client errors. TLS verification,
protocol errors and AUTH-stage rejection, loss or timeout never try another endpoint.

Calls are serialized on the creating Context/work-stealing domain. Tasks own inputs
and borrow the client before suspension; deferred calls use the primary current at
execution. Drain Tasks before moving/destroying. Cancellation drains native I/O;
pre-cancellation preserves idle state. `refresh` retires the old transport first;
failure leaves rediscovery required. Address snapshots are history, not liveness.

[Example](../examples/sentinel/README.md) uses separate `REDIS_SENTINEL_USER`/`REDIS_SENTINEL_PASSWORD`
and `REDIS_USER`/`REDIS_PASSWORD` inputs only in the executable. It overwrites
`weave:example:sentinel:recipient` and never runs automatically against a user service.
[Qualified vendor/version matrix](../tests/live/README.md).

[Client specification](https://redis.io/docs/latest/develop/reference/sentinel-clients/) |
[Sentinel commands and deployment](https://redis.io/docs/latest/operate/oss_and_stack/management/sentinel/).
