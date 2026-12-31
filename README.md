# Weave

[![Windows](https://github.com/c-schembri/weave/actions/workflows/windows.yml/badge.svg?branch=main)](https://github.com/c-schembri/weave/actions/workflows/windows.yml)
[![Linux](https://github.com/c-schembri/weave/actions/workflows/linux.yml/badge.svg?branch=main)](https://github.com/c-schembri/weave/actions/workflows/linux.yml)

C++23 coroutine libraries for networked services: TCP, UDP, TLS, HTTP, PostgreSQL,
MySQL and Redis. Runs on Windows (IOCP) and Linux (io_uring), without exceptions.

> **Experimental.** Weave has not had an independent security audit. Read the
> [deployment limits](development/testing/README.md#deployment-limits) before relying on it.

```cpp
#include <weave>

static weave::Task<weave::http::Response> hello(weave::http::Request &)
{
  co_return weave::http::text("Hello from Weave\n");
}

int main()
{
  return weave::run_main(weave::http::serve("127.0.0.1", 8080, hello));
}
```

- Asynchronous calls return `Task<T>`. Awaiting one gives you the value or passes the error up.
- Synchronous calls that can fail return `Result<T>`. Check it, or use `co_await weave::unwrap(result)`.
- `run_main` prints errors and stops cleanly on Ctrl+C.
- `Context` runs tasks on your thread. `Runtime` adds a pool of worker threads.

## Modules

| Module | What it does |
| --- | --- |
| [Execution](modules/io/README.md) | Tasks, errors, cancellation, timers, Context and Runtime |
| [TCP](modules/tcp/README.md) | Clients, servers, DNS and local sockets |
| [UDP](modules/udp/README.md) | Datagrams, batches, multicast and broadcast |
| [TLS](modules/tls/README.md) | Verified TLS and mutual TLS, using OpenSSL |
| [HTTP](modules/http/README.md) | HTTP/1.1 and HTTP/2 client and server, with routing |
| [PostgreSQL](modules/postgres/README.md) | Native client, pooling, streaming and struct mapping |
| [MySQL](modules/mysql/README.md) | Native client, pooling, streaming and struct mapping |
| [Redis](modules/redis/README.md) | RESP2/RESP3, Streams, pub/sub, Cluster and Sentinel |
| [Migrations](modules/database/docs/migrations.md) | Database schema changes written in C++ |
| [JSON](modules/json/README.md) | Convert structs to and from JSON |
| [Channels and semaphores](modules/sync/README.md) | Coordinate tasks |

Not here yet: WebSocket, HTTP/3, gRPC, Kafka and [more](docs/features.md#planned).

`#include <weave>` brings in every module you link. Precompile it, as below, and rebuilds stay fast.

## Add It To Your Project

You need CMake 3.25+ and Visual Studio 2022 or GCC 14+. Pick only the modules you use:

```cmake
set(WEAVE_MODULES "http;runtime" CACHE STRING "" FORCE)
add_subdirectory(external/weave)

target_link_libraries(my_app PRIVATE weave::http weave::runtime)
target_precompile_headers(my_app PRIVATE <weave>)
```

TLS, HTTP and the database clients also need OpenSSL and a few other packages.
See the [build guide](docs/build.md).

## Examples

- [TCP echo servers](modules/tcp/examples/echo/README.md)
- [TLS echo server](modules/tls/examples/echo/README.md)
- [HTTP client and server](modules/http/examples/hello/README.md)
- [PostgreSQL](modules/postgres/examples/README.md), [MySQL](modules/mysql/examples/README.md) and
  [Redis](modules/redis/examples/commands/README.md)

## More

- [All documentation](docs/README.md)
- [Benchmarks](development/benchmarks/README.md)
- Contributing: [architecture](docs/architecture.md), [testing](development/testing/README.md) and
  [development rules](AGENTS.md)

## License

[MIT](LICENSE). Bundled third-party code keeps its own licenses.
