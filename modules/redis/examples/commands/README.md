# Commands

| Example | Target | Arguments |
| --- | --- | --- |
| [Async key/value](async/main.cpp) | `redis_key_value` | `[port] [--plaintext]` |
| [Blocking batches and transactions](blocking/main.cpp) | `redis_batch` | `[port] [--plaintext]` |

Both use `REDIS_USER` / `REDIS_PASSWORD` and system TLS trust by default.
Plaintext requires no credentials. See [usage and ownership](../../docs/usage.md).
