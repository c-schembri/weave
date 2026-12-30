# TCP, DNS And Local Sockets

Include `<weave/tcp.hpp>` and link `weave::tcp`. You don't need a Runtime.

## Client

```cpp
auto client = co_await weave::tcp::connect("localhost", 8080);
co_await client.write_all(request);
auto received = co_await client.read(buffer);
```

On Windows, connecting to `localhost` can take about two seconds if the server listens only on IPv4.
Windows tries IPv6 first and is slow to give up. Use `127.0.0.1` to avoid the wait.

## Server

The simplest server handles data as it arrives:

```cpp
co_await weave::tcp::serve(
  "127.0.0.1",
  8080,
  {.backlog = 512, .no_delay = true},
  weave::tcp::on_data(
    [](weave::TcpStream &client, std::span<const std::byte> data) {
      return client.write_all(data);
    }));
```

The data is valid only until the callback finishes. TCP has no message boundaries, so a callback may get
part of a message or several at once.

For full control, pass a function that takes a `TcpStream` and returns `Task<void>`. Either way:

- Clients are handled at the same time.
- Stopping the server cancels its clients and waits for them.
- One client's failure doesn't stop the others. Pass an error handler to hear about it.

You can also accept connections yourself:

```cpp
auto listener = co_await weave::tcp::listen("127.0.0.1", 8080);
auto client = co_await listener.accept({.no_delay = true});
```

[Complete echo servers](examples/echo/README.md) show each style.

## Reading And Writing

| Call | What it does |
| --- | --- |
| `co_await read(buffer)` | Reads what is available. Zero means the other side finished |
| `co_await read_exactly(buffer)` | Fills the buffer, or fails if the connection ends first |
| `co_await write_all(buffer)` | Sends everything |
| `shutdown_send()` | Says you are done sending. You can still read |
| `cancel()` | Stops running operations, without waiting for them |
| `close()` | Closes the socket. Fails while operations are running |
| `no_delay`, `keep_alive`, `user_timeout` | Set socket options |

The calls without `co_await` return a `Result`, so check them.

- You can read and write at the same time, but only one of each. A second read or write fails with `busy`.
- Keep buffers alive until the call finishes.
- Don't move or destroy a stream while it is in use.
- After a cancelled write, some data may already have been sent.
- Port 0 picks a free port. Read it with `local_port()`.
- IPv6 listeners accept only IPv6 unless you turn on dual stack.

`connect` and `listen` use the Context running the task. To set up a listener before running anything,
pass the Context: `weave::tcp::listen(*ctx, ...)` returns a `Result`.

## Addresses And DNS

```cpp
#include <weave/resolve.hpp>

auto endpoint = weave::Endpoint::parse("192.0.2.10", 443); // No DNS. Check the Result.
auto addresses = co_await weave::resolve("example.com", 443);
```

Weave uses the system's DNS resolver. A lookup that has already started may not stop at once, so a timeout
can run late.

`weave::parse_port(text)` in `<weave/port.hpp>` checks a port number from user input.

## Local Sockets

Local sockets connect programs on one machine. Include `<weave/local.hpp>` and link `weave::local`:

```cpp
auto listener = co_await weave::local::listen(path);
auto client = co_await weave::local::connect(path);
```

They read and write like TCP streams.

- Weave never deletes a socket file. Remove a stale one yourself, and set its permissions.
- Linux also supports abstract addresses, and `peer_credentials()` to see who connected. Windows supports
  neither.

## Write Code For Any Stream

`<weave/stream.hpp>` in `weave::core` has the concepts `ReadStream`, `WriteStream`, `DuplexStream` and
`CancellableStream`, so one function can take TCP, TLS or local streams. It also has `stream::read_exactly`
and `stream::copy`.
