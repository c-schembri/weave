# Pub/Sub

| API | Minimum / Behavior |
| --- | --- |
| `subscribe(options, names)` | Dedicated channel subscription; Redis 2+ |
| `SubscriptionMode::patterns` | PSUBSCRIBE; Redis 2+ |
| `SubscriptionMode::sharded` | SSUBSCRIBE; Redis 7+; no automatic Cluster routing |
| RESP3 subscriptions | Redis 6+; explicit HELLO 3, no fallback |
| `subscribe(names)` / `unsubscribe(names)` | Wait for every acknowledgement; empty unsubscribe removes all |
| `next()` / `take_message()` | Owning binary-safe messages; no background reader |
| `BlockingSubscription` | Same engine; caller-thread Context, no helper thread |

```cpp
auto messages = co_await weave::redis::subscribe(options, {"shipments"});
auto message = co_await messages.next();
if (message) {
  // message->channel and message->payload own their bytes.
}
co_await messages.unsubscribe();
co_await messages.disconnect();
```

Publish through a separate `Connection`. Messages carry an optional `pattern` only
for pattern subscriptions. Pub/sub is at-most-once, not durable or acknowledged.
There is no reconnect, replay or automatic resubscription after topology changes.

One operation at a time. Deferred Tasks own input names and borrow the session
immediately; drain them before moving or destroying it. Cancel and drain a pending
`next()` before changing subscriptions. Pre-cancellation preserves queued messages;
I/O, protocol, server, limit or cancellation failures after admission close the session.

Interleaved messages stay queued while subscription acknowledgements drain. Queue
overflow fails rather than silently dropping delivery. Options bound the inventory
with `max_subscriptions` / `max_subscription_bytes` and queued messages with
`max_pending_pushes` / `max_pending_push_bytes`. Exchange wire/value limits still apply.
After the final unsubscribe, queued messages remain available; `next()` returns
`nullopt` only when unsubscribed and drained. `take_message()` only inspects the queue.

[Runnable publishing/subscription example](../examples/pubsub/README.md)
