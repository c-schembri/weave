# HTTP Guide

Start with the [HTTP overview](../README.md). Examples assume `namespace http = weave::http;`.

- **Clients:** [connections](#client-connections), [redirects and compression](#redirects-and-compression),
  [cookies](#cookies)
- **Bodies:** [downloads](#stream-a-download), [uploads and responses](#stream-an-upload-or-response), [forms](#forms)
- **Servers:** [routing](#routing), [handler failures](#handler-failures), [middleware](#middleware),
  [files](#files), [events](#server-sent-events), [timeouts](#timeouts), [shutdown](#shutdown)
- **Reference:** [JSON](#json), [protocol versions](#protocol-versions), [limits](#limits),
  [optional tests](#optional-tests), [third-party code](#third-party-code)

## Client Connections

Keep a client in one place, and its Context alive, until every call has finished. Calls may overlap.
Finish them before you move, close or destroy the client.

**HTTP/1.1** uses one connection by default, so calls wait for each other. Raise `max_connections` for more.

A half-finished exchange closes its connection.

**HTTP/2** runs calls side by side on one connection, up to `limits.streams`.

- Cancelling one call doesn't affect the others.
- If the connection fails, every running call fails.

With either version, one client can last as long as your program:

- If a connection is lost, the next call opens a new one.
- A failed call is never repeated for you, since the server may already have acted on it.
- A connection idle for 30 seconds is replaced before its next call. Keep `idle_timeout` below the
  server's, or the first call after a quiet spell can fail.

`close()` refuses to run while calls are active.

URLs must already be encoded, and can't contain a username or `#fragment`. Hostnames must be ASCII.

## Redirects And Compression

- `redirects = 5` follows up to five redirects for plain buffered GETs, only within the same origin. A
  redirect elsewhere fails before anything is sent.
- `decompress = true` asks for gzip or deflate and unpacks the response. Both the packed and unpacked
  sizes must fit `limits.body_bytes`.

Neither applies to streamed responses.

## Cookies

Set `ClientOptions::max_cookies` to keep cookies in memory. The jar covers one exact origin, isn't saved
to disk and doesn't share between subdomains. Use a separate client for each user.

To set them by hand, `http::cookies(pairs)` and `http::set_cookie(name, value)` build checked headers.
Server cookies default to `Secure`, `HttpOnly` and `SameSite=Lax`.

## Stream A Download

Use `open` to see the status before reading the body:

```cpp
auto stream = co_await client.open("/download");
if (stream.response().status != 200) {
  co_return;
}

std::array<std::byte, 8192> buffer;
while (auto count = co_await stream.read(buffer)) {
  // Use the first `count` bytes.
}
```

Zero means the end. Read to the end to reuse the connection; dropping the stream early discards it.
While a stream is open it occupies one of the client's connections or streams.

Or receive the body through a callback:

```cpp
std::size_t total = 0;
auto reply = co_await client.stream("/download",
  [&](std::span<const std::byte> bytes) -> weave::Task<void> {
    total += bytes.size();
    co_return;
  });
```

The callback runs **before** you see the status, and also receives the bodies of error responses. Its
bytes are valid only until it finishes. For methods other than GET, set `Request::sink`.

## Stream An Upload Or Response

Set `Request::source` or `Response::source` instead of `body`. It is called with a buffer to fill and
returns how many bytes it wrote. Zero ends the body.

- Write every byte you count. The buffer may hold old data.
- The buffer size can change between calls.
- A response source outlives the handler, so it must own everything it uses.

To read uploads as they arrive, set `ServerOptions::stream_requests = true`:

```cpp
weave::Task<http::Response> upload(http::Request &request)
{
  std::array<std::byte, 8192> buffer;
  std::size_t count = 0;
  while (auto bytes = co_await request.source(buffer)) {
    count += bytes;
  }
  co_return http::text(std::to_string(count));
}
```

The source works only inside the handler. On HTTP/1.1, leaving data unread closes the connection.

Streaming limits how much is held in memory at once, not the total. Enforce your own upload quota, and
don't do blocking file I/O in a handler.

## Forms

- `form(target, fields)` and `multipart(target, parts)` build a POST request.
- `co_await read_multipart(request)` reads an uploaded form, streamed or not.
- `parse_multipart(request)` does the same for a buffered request, without waiting.

Uploads are limited to 4 MiB, 128 parts and 8 KiB of headers per part. Change that with
`MultipartLimits`. Too large fails with `message_size`; malformed fails with `invalid_argument`.

Treat uploaded filenames as untrusted text, never as a path. `filename*`, nested multipart and
`Content-Transfer-Encoding` are not supported.

## Routing

Register routes with `get`, `post`, `put`, `patch`, `del` or `add(method, pattern, handler)`. `serve` reports the
first mistake before it listens, and `check()` reports it earlier. Don't change a router while it is serving.

- `:name` matches one path segment. Exact text wins over a parameter.
- Paths are case-sensitive, and a trailing slash matters.
- HEAD uses the GET route.
- Registering the same method and pattern twice is a mistake.

| Call | Gives you |
| --- | --- |
| `request.param("id")` | The decoded path segment. It can contain `/`, so don't use it as a file path |
| `request.query("q")` | The first decoded value, or `nullopt` |
| `request.query_all("q")` | Every value, in order |
| `request.path()` | The path as sent, without the query |

## Handler Failures

| How the handler ends | What the client gets |
| --- | --- |
| Returns a response | That response |
| `co_await weave::fail(http::status_error(404))` | A plain response with that status, 400 to 599 |
| Fails with any other error | A plain 500, without the reason |
| Returns an invalid response, such as a bad header name | A plain 500 |

The connection stays usable. Failures with a 5xx status go to `on_error`, or to the log if you didn't set it.

Three things still close the connection or stream: a failed read of the request body, a response source that
fails partway, and cancellation.

To answer some errors differently, wrap `next` in middleware with `weave::as_result`.

## Middleware

`router.use(filter)` wraps every request, including 404 and 405 responses. Filters run in the order you
add them, before parameters are matched:

```cpp
weave::Task<http::Response> no_store(http::Request &request, http::Handler &next)
{
  auto response = co_await next(request);
  response.headers.push_back({"Cache-Control", "no-store"});
  co_return response;
}
```

Call `next` at most once, or return early without it.

## Files

`StaticFile::load(path, type, limit)` reads one trusted file into memory. Load it before serving, then
return `file.serve(request)`. Single byte ranges work. It is not a directory server.

## Server-Sent Events

`events(next)` streams events to a browser. `next` returns the next `http::Event`, or `nullopt` to finish.
No heartbeats are sent. Send a periodic event yourself if you need to notice clients that disappear.

## Timeouts

The defaults are in the [overview](../README.md#timeouts).

- **Headers:** the first request is timed from when the client connects, later ones from their first byte.
- **Body:** covers the whole upload, however it is read.
- **Idle:** counts only time spent waiting for the client. Slow handlers and quiet event streams are not
  cut off.

An unused connection closes quietly. Any other timeout closes the connection, including its other
HTTP/2 streams, and reports `timed_out` to `on_error`.

Clients have no default deadline. `ClientOptions::request_timeout` limits every request, including waiting
for a free connection, redirects and the body. For `open` it covers only the headers. A request that times
out may still have reached the server.

## Shutdown

Pass a token as `ServerOptions::drain`. Cancelling its source stops new connections and lets running
handlers finish. Cancelling the `serve` Task cancels them instead. Neither can interrupt a handler that
never awaits, so put a timeout around shutdown.

`on_error` reports failed connections and failed handlers, but not other failures of a single HTTP/2 stream.

To accept connections yourself, pass a listener to `serve`, or an accepted socket to `serve_connection`.

## JSON

- `co_await unwrap_json<T>(request)` fails the handler with a 400 if the body is invalid. `read_json` returns a
  `Result` for you to check.
- `json(value, status)` builds a response. A handler can `co_return` its `Result` directly.
- Neither reader checks the status or content type.
- Text views in the decoded struct point into the body, so keep the body unchanged while you use them.
- Unknown fields fail. Pass `weave::json::ignore_unknown` to skip them.
- Pass a `weave::json::Failure *` to learn where parsing failed.
- `post_json` converts the value straight away. If that fails, nothing is sent.

## Protocol Versions

| Version | Without TLS | With TLS |
| --- | --- | --- |
| `automatic` | HTTP/1.1 | HTTP/2 or HTTP/1.1, chosen during the handshake |
| `http1` | HTTP/1.1 | HTTP/1.1 |
| `http2` | HTTP/2, with no negotiation | HTTP/2, or the connection fails |

Setting `ClientOptions::tls` replaces the default TLS settings, including the offered protocols. A
failed TLS connection is never retried without TLS.

## Limits

| `Limits` | Default |
| --- | ---: |
| `body_bytes` | 4 MiB per buffered body |
| `header_bytes` | 32 KiB |
| `streams` | 16 HTTP/2 streams at once |

These limit the protocol, not exact memory use. HTTP/2 can also buffer up to 4 MiB per connection.

- Repeated headers are kept. `http::header` returns the first match.
- Weave sets `Host`, `Connection` and body-length headers itself. Read the host from
  `Request::authority`.

## Optional Tests

`WEAVE_HTTP_INTEROP=ON` tests against Go's HTTP library and needs Go 1.24+. `WEAVE_HTTP_ROUNDTRIP=ON`
runs a form fuzzer and needs MSVC or Clang.

```sh
cmake --preset windows-ci -B build/http -DWEAVE_MODULES=http -DWEAVE_HTTP_INTEROP=ON -DWEAVE_HTTP_ROUNDTRIP=ON
cmake --build build/http --config Release --parallel 1 --target weave_http_tests weave_http_interop weave_http_roundtrip
ctest --test-dir build/http -C Release --no-tests=error -j 1 -R "^weave_http_" --output-on-failure
```

## Third-Party Code

| Used for | Source |
| --- | --- |
| HTTP/1.1 parsing | llhttp 9.4.3 |
| URLs | uriparser 1.0.2 |
| HTTP/2 | [nghttp2 1.72.0](https://github.com/nghttp2/nghttp2/releases/tag/v1.72.0), tarball SHA-256 `0c26590f19f5f152fc05e67eef1d9bae41ffb334d813b8fbd0cb88c30178a4c5` |
| Byte ranges and multipart | Adapted from [cpp-httplib 0.25.0](https://github.com/yhirose/cpp-httplib/blob/v0.25.0/httplib.h#L5317) (MIT) |
| Set-Cookie parsing | Ported from [jshttp/cookie 1.1.1](https://github.com/jshttp/cookie/blob/v1.1.1/src/index.ts#L406) (MIT) |

The C libraries are private, with renamed symbols so they can't clash with your own copies. When
upgrading one, refresh its list of renamed symbols and build on both platforms.
