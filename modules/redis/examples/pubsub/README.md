# Pub/Sub

`redis_pubsub [port] [--plaintext]` ([source](main.cpp)) sends a message on one connection and receives it on
another.

Reads `REDIS_USER` and `REDIS_PASSWORD`. TLS is verified unless you pass `--plaintext`.

See the [pub/sub guide](../../docs/pubsub.md).
