# Redis Cluster

`Cluster` finds the right server for each key.

```cpp
auto cluster = co_await weave::redis::Cluster::connect({
  .seeds = {{"node-a.example", 6379}, {"node-b.example", 6379}},
});
co_await cluster.set("shipment:{42}:recipient", "Ada");
auto recipient = co_await cluster.get("shipment:{42}:recipient");
co_await cluster.disconnect();
```

For other commands, say which arguments are keys:

```cpp
auto values = co_await cluster.execute(
  {"MGET", "shipment:{42}:recipient", "shipment:{42}:status"}, {1, 2});
```

- **Keys used together must share a slot.** Give them the same `{tag}`, as above. Otherwise the command
  fails.
- With no key positions, the command goes to one server, not all of them.
- When the cluster moves a key, Weave follows it.
- **After a lost connection, nothing is retried.** The next call reconnects.
- `refresh()` reloads the cluster layout, and `topology()` returns it.
- The same login and TLS settings are used for every server. Each server's name is checked.
- A cluster client runs one operation at a time. Finish every Task before you move or destroy it.
- `BlockingCluster` does the same but blocks your thread.

**Not supported:** pipelines, transactions, subscriptions, reading from replicas, commands across slots, and
databases other than 0.

[Example](../examples/cluster/README.md) |
[How Redis Cluster works](https://redis.io/docs/latest/operate/oss_and_stack/reference/cluster-spec/)
