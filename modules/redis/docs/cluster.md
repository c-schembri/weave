# Cluster

| Implemented | Requirements / Behavior |
| --- | --- |
| `Cluster::connect` / `BlockingCluster::connect` | Redis Cluster 3+; database zero; same TLS/auth policy on every node |
| Primary slot discovery | SHARDS on Redis 7+; SLOTS only after an explicit unsupported-subcommand reply |
| `get`, `set`, `execute` | Primary routing; binary-safe owning inputs/results |
| Hash tags | Native CRC16/XMODEM and first `{...}` pair semantics |
| MOVED | Validate the slot and endpoint, update that slot, bounded resend |
| ASK | ASKING then one command on the target; do not remap the slot |
| `refresh`, `topology` | Explicit discovery; commit validated maps atomically; owning compressed ranges |
| Bounds and lifecycle | Bounded primary routes, LRU connection cache and redirections; deferred-task borrows |

```cpp
auto cluster = co_await weave::redis::Cluster::connect({
  .seeds = {{"node-a.example", 6379}, {"node-b.example", 6379}},
});
co_await cluster.set("shipment:{42}:recipient", "Ada");
auto recipient = co_await cluster.get("shipment:{42}:recipient");
co_await cluster.disconnect();
```

Raw commands list **every key's argument index**, including module/script keys:

```cpp
auto values = co_await cluster.execute(
  {"MGET", "shipment:{42}:recipient", "shipment:{42}:status"}, {1, 2});
```

Empty indexes mean one keyless command on a reachable cached node, not broadcast.
Cross-slot commands fail locally; there is no scatter/gather, replica-read policy,
Cluster pipeline/transaction wrapper or routed subscription session. Standalone
`Connection` retains its pipeline, transaction and dedicated pub/sub APIs.

Only MOVED/ASK permit resending. Transport loss, TRYAGAIN, CLUSTERDOWN, READONLY,
TLS/authentication errors and caller cancellation never replay application work.
Closing a failed node allows a **later explicit call** to reconnect, not retry the
failed operation. Pre-cancellation/local preflight preserve idle connections;
admitted failures drain before retiring the affected transport. The client itself
remains usable until explicitly closed. Failed refresh preserves the old map.

One operation at a time, on the creating Context/work-stealing domain. Tasks own
inputs and borrow the client before suspension; drain before move/destruction.
TLS verifies each advertised hostname/address; missing TLS endpoints never select
plaintext. Credentials remain owned for later node connections and are never sent
on plaintext. Caller timeouts cover application commands; setup/refresh each use
one `connection.connect_timeout`. Each exchange retains connection byte/value limits.

[Runnable example](../examples/cluster/README.md). [Qualified vendor/version matrix](../tests/live/README.md).
[Cluster protocol](https://redis.io/docs/latest/operate/oss_and_stack/reference/cluster-spec/) |
[SHARDS metadata](https://redis.io/docs/latest/commands/cluster-shards/).
