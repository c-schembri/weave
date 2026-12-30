# Sentinel

`redis_sentinel [sentinel-port] [service] [--plaintext]` ([source](main.cpp)) finds the primary server, then
writes and reads a key.

Sentinel and the data server have separate logins. See the [Sentinel guide](../../docs/sentinel.md).
