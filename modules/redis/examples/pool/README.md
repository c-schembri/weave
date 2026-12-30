# Pool

`redis_pool [port] [--plaintext]` ([source](main.cpp)) shares a few connections between several tasks. It needs
Redis 6.2+ and permission to run `RESET`.

Reads `REDIS_USER` and `REDIS_PASSWORD`. TLS is verified unless you pass `--plaintext`.

See the [pool guide](../../docs/pool.md).
