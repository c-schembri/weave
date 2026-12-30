# TCP Echo Servers

Four small servers that send back what they receive:

| Source | Program | Style |
| --- | --- | --- |
| [minimal/context.cpp](minimal/context.cpp) | `echo_server_context_minimal` | Data callback, one thread |
| [minimal/runtime.cpp](minimal/runtime.cpp) | `echo_server_runtime_minimal` | Data callback, four workers |
| [stream/context.cpp](stream/context.cpp) | `echo_server_stream_context` | Own read and write loop, one thread |
| [stream/runtime.cpp](stream/runtime.cpp) | `echo_server_stream_runtime` | Own read and write loop, four workers |

```sh
cmake --preset windows-ci
cmake --build --preset ci-release --parallel 4
./build/windows-ci/Release/echo_server_context_minimal.exe 8080
```

The port is optional. Zero picks a free one and prints it. Ctrl+C stops the program at once, without a
clean shutdown.

## The Same Server In Other Libraries

These compare how the code reads, not how fast it runs:

| Source | Program |
| --- | --- |
| [comparisons/weave.cpp](comparisons/weave.cpp) | `echo_weave` |
| [comparisons/asio.cpp](comparisons/asio.cpp) | `echo_asio` |
| [comparisons/libuv.cpp](comparisons/libuv.cpp) | `echo_libuv` |
| [comparisons/usockets.cpp](comparisons/usockets.cpp) | `echo_usockets` |
| [comparisons/trantor.cpp](comparisons/trantor.cpp) | `echo_trantor` (the TCP layer of Drogon) |

```sh
cmake --preset windows
cmake --build --preset release --target echo_weave echo_asio echo_libuv echo_usockets echo_trantor --parallel 4
ctest --preset release -R '^echo_(weave|asio|libuv|usockets|trantor)_integration$'
```

The programs are in `build/windows/examples/echo_servers/Release/`.

- All of them use one I/O thread and pass the same test, **except Trantor 1.5.28**. It
  [closes the connection](https://github.com/an-tao/trantor/blob/63a4e5e164e219dc3bf30cdbfa1462ae5602fa97/trantor/net/inner/TcpConnectionImpl.cc#L136)
  before sending everything when a slow client stops sending first. Its test stays on, and fails.
- uSockets and Trantor queue unsent data without a limit, so slow readers can use a lot of memory.
- On Windows, uSockets runs on libuv.
- Trantor needs exceptions. The others are built without them.
