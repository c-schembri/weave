# Sentinel

`redis_sentinel [service]` ([source](main.cpp)) finds the primary server, then
writes and reads a key.

Reads `REDIS_SENTINEL_URL`, such as `redis://localhost:26379`, for Sentinel and `REDIS_URL` for the data server, which has its own login. See the [Sentinel guide](../../docs/sentinel.md).
