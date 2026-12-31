# Pool

`redis_pool` ([source](main.cpp)) shares a few connections between several tasks. It needs
Redis 6.2+ and permission to run `RESET`.

Reads `REDIS_URL`, such as `rediss://user:password@cache.example`, or `redis://localhost` without TLS.

See the [pool guide](../../docs/pool.md).
