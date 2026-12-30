# Commands

| Source | Program |
| --- | --- |
| [Reading and writing a key](async/main.cpp) | `redis_key_value [port] [--plaintext]` |
| [Blocking pipelines and transactions](blocking/main.cpp) | `redis_batch [port] [--plaintext]` |

Reads `REDIS_USER` and `REDIS_PASSWORD`. TLS is verified unless you pass `--plaintext`.

See the [usage guide](../../docs/usage.md).
