# Redis Pub/Sub

A subscription uses its own connection. Publish from a normal one.

```cpp
auto messages = co_await weave::redis::subscribe(options, {"shipments"});
auto message = co_await messages.next();
if (message) {
  // Use message->channel and message->payload.
}
co_await messages.unsubscribe();
co_await messages.disconnect();
```

| Call | What it does |
| --- | --- |
| `subscribe(names)`, `unsubscribe(names)` | Change what you listen to. `unsubscribe` with no names removes all |
| `next()` | Waits for a message. Empty once you are unsubscribed and nothing is left |
| `take_message()` | Returns a queued message without waiting |

Pass `SubscriptionMode::patterns` to match patterns, or `SubscriptionMode::sharded` for sharded channels on
Redis 7+. Sharded channels aren't routed across a cluster.

## Good To Know

- **Messages can be lost.** Redis doesn't store them, and Weave doesn't reconnect or resubscribe. Use
  [streams](commands.md#streams) if every message matters.
- Weave doesn't read in the background, so keep calling `next()`.
- If too many messages queue up, the subscription fails instead of dropping some. The options set the limit.
- Finish or cancel a waiting `next()` before you change subscriptions. Cancelling one that has started
  reading closes the connection.
- `BlockingSubscription` does the same but blocks your thread.

[Example](../examples/pubsub/README.md)
