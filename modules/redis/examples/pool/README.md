# Pool

[Source](main.cpp): `redis_pool [port] [--plaintext]`.
Shares bounded connection leases across tasks. Uses `REDIS_USER` / `REDIS_PASSWORD` and system TLS trust by default.
Requires Redis 6.2+ and RESET permission. See [pool contracts](../../docs/pool.md).
