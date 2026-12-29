# Cluster

[Source](main.cpp): `redis_cluster [seed-port] [--plaintext]`.
Routes a key/value operation through a Cluster seed. Uses `REDIS_USER` / `REDIS_PASSWORD` and system TLS trust by default.
See [routing and retry limits](../../docs/cluster.md).
