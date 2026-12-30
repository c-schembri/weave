# HTTP

Build with `-DWEAVE_MODULES=http`, link `weave::http`, and include
`<weave/http.hpp>`. The module uses Weave TCP, TLS and zlib, not Runtime. See
[hello](examples/hello/README.md) for a runnable client and server.

## Requests

```cpp
auto response = co_await weave::http::get("https://example.com/hello");
```

For a synchronous boundary, use `ctx->run(weave::http::get(url))` on a
checked, idle Context. Within a Task, use `as_result` to recover from an
error or wrap the operation in `weave::timeout` for a deadline. A 404 is
a response, not a failed Task. The default policy follows no redirects and
never retries a failed exchange.

For more than one request, connect once to an origin. Paths are
origin-form, already encoded, and may include a query. The URL parser
rejects userinfo and fragments. Provide ASCII hostnames or IP literals.

```cpp
namespace http = weave::http;

weave::Task<http::Response> submit(std::string origin, std::string payload)
{
  http::ClientOptions options;
  options.base_url = std::move(origin);
  auto client = co_await http::Client::create(std::move(options));
  http::Headers headers{{"Content-Type", "application/octet-stream"}};
  auto result = co_await client.post("/events", std::move(payload), std::move(headers));
  co_await client.close();
  co_return result;
}
```

`http::get(url)` and `http::post(url, body)` make one request. The matching
`client.get(path)` and `client.post(path, body)` use an existing connection.

```cpp
auto response = co_await client.get("/search", http::query("q", "C++ & C", "page", 2, "live", true));
// /search?q=C%2B%2B%20%26%20C&page=2&live=true
```

The same query argument works with `http::get(url, fields)`. Give it raw
name/value pairs, not escaped strings. It owns the text, preserves duplicate keys
and appends to existing fields. An embedded NUL fails before network I/O.

All four take optional headers as their last argument. For other methods
pass a complete `Request` to `client.request(message)`.
`client.batch(requests)` takes a vector by value and returns responses in
input order. HTTP/2 submits all streams before waiting for replies. HTTP/1.1
runs requests sequentially. A batch is not atomic: failure does not tell
you which requests reached the application.

Keep the client unmoved and its Context alive through all deferred calls.
Run on the original Context or a compatible work-stealing domain. Independent
calls can overlap. Use `when_all` with tasks returning `Task<void>` or spawn
and join callers. Join before moving, destroying or closing the client.

- HTTP/1.1 uses one connection by default. Increase `max_connections` to
  pool transports to the same origin. Admission waits for capacity; idle
  expiry (30 s by default) is checked at checkout and reconnects. Keep it below
  the server's idle limit. A partial exchange retires the transport.
  A pool can connect again for a later request, without replay. A default
  single connection that was retired returns `not_connected` for ordinary
  requests. Pull readers allow replacement of a discarded connection.
- HTTP/2 uses a single reader and writer per connection. Concurrent requests
  have separate completion, cancellation and flow control. Local capacity
  is `limits.streams`; nghttp2 also honors peer stream limits. One cancelled
  request normally sends RST_STREAM. GOAWAY stops new submissions; existing
  accepted streams can finish. A connection fault affects all outstanding
  requests. There is no automatic replay or second HTTP/2 transport, so create
  a new client after a server closes an idle HTTP/2 connection.
- `close()` rejects active calls and requests GOAWAY and TLS close_notify
  where possible; a pending TLS read may require abort instead. Dropping
  the last owner (client or live pull reader) requests cancellation, not
  a synchronous join of the HTTP/2 connection task. The owning Context
  must remain alive through cleanup.
- `redirects` is a hop limit for bodyless buffered GETs only. Relative
  Location values resolve against the current target. Cross-origin,
  credential-bearing or scheme-changing targets fail before forwarding.
  Explicit and implicit default ports are treated as distinct.
- `decompress = true` advertises gzip and deflate for buffered responses.
  Wire and decoded bodies must both fit `body_bytes`. Decoding accepts a
  single gzip member or zlib-wrapped deflate. It removes the encoding and
  old length. Other codings are not supported by this option.

## Streaming

```cpp
// Inside a Task. The callback must finish using bytes before it returns.
std::size_t total = 0;
auto reply = co_await client.stream("/download",
  [&](std::span<const std::byte> bytes) -> weave::Task<void> {
    total += bytes.size();
    co_return;
  });
```

`client.stream` is a GET with a response sink. Set `Request::sink` for
other methods. The sink receives raw body bytes **before** the final status
is returned, including error response bodies. The returned body is empty.
There is no implicit decompression or redirect handling for sinks.

To inspect the final status and headers **before** consuming any bytes,
use the pull API instead:

```cpp
auto stream = co_await client.open("/download");
const auto &head = stream.response();
std::array<std::byte, 8192> buffer;
std::size_t total = 0;
while (auto count = co_await stream.read(buffer))
  total += count;
```

`open` performs one GET, with no redirects or automatic decompression.
The returned `ResponseStream` owns its lease and retains the client state;
`response()` borrows its metadata and always has an empty body. Serialize
reads and keep the stream, Context and nonempty destination buffer alive and
unmoved until each Task completes. Zero is EOF. An error terminates the
reader. A read through EOF releases capacity even if the reader stays alive.
Dropping a reader before EOF discards its HTTP/1.1 transport or resets just
that HTTP/2 stream. Drain or drop it **before** awaiting another request
when no spare slots remain. `client.close()` rejects a live lease.

An upload uses `Request::source`, and a server producer uses
`Response::source`, instead of filling `body`. Fill as much of the supplied
span as is ready, return the count, and return zero only at EOF. Span sizes
can change between calls. HTTP/1.1 uses chunked encoding.
HTTP/2 defers DATA until the producer is ready. Producers and sinks are
awaited, never given ownership of their buffers. A response producer must
own its state beyond handler return, including any callable captures.

On TCP a producer that fills its buffer can be offered up to 64 KiB
including HTTP/1.1 chunk framing or four HTTP/2 DATA frame headers.
Only the returned prefix is sent. Write every byte in that prefix;
the buffer may still contain data from a previous call.
With TLS the initial buffer leaves room for framing within 16 KiB.
After a full chunk, a producer can fill up to three records at once,
including the HTTP/1.1 chunk framing or an HTTP/2 DATA header per frame.
These are sizing targets, not guaranteed record or packet boundaries.
See [TLS buffering](../tls/README.md#io-and-lifetime) for output limits.

Servers opt into streaming uploads with `stream_requests = true`:

```cpp
weave::Task<http::Response> upload(http::Request &request)
{
  std::array<std::byte, 8192> buffer;
  std::size_t count = 0;
  while (auto bytes = co_await request.source(buffer))
    count += bytes;
  co_return http::text(std::to_string(count));
}
```

The incoming reader is serialized and valid only in that handler. Consume
to EOF to reuse HTTP/1.1; leaving data unread closes the connection after
the response. HTTP/2 returns stream credit as the application consumes
data, without withholding connection credit from unrelated streams.
The initial per-stream receive window is `body_bytes` clamped to
65,535 bytes through 256 KiB. Buffered bodies with a known length within
the budget can receive up to 1 MiB of credit at a time. Pull readers and
streamed uploads keep the initial window. One response sink per connection
can grow its window after successfully consuming 128 KiB while the extra
credit is available, capped by both `body_bytes` and 1 MiB. The sink holds
that allowance until its exchange ends, including failure or cancellation.
Connection credit is separate (4 MiB), not an aggregate memory limit.
HTTP/2 can retain one empty receive buffer per client connection (up to 512 KiB of string
capacity) after a sink returns. A suspended callback keeps its own bytes
until it completes. Reuse does not return that stream's credit early.
Streaming limits in-flight buffering, not total bytes. Enforce application
quotas and deadlines separately. Do not call blocking file I/O on workers.

## Serving

```cpp
weave::Task<http::Response> handle(http::Request &request)
{
  if (request.path() == "/ready")
    co_return http::text("ready");
  co_return http::text("not found", 404);
}

// Inside a Task:
co_await http::serve("127.0.0.1", 8080, handle);
```

The listener owns its move-only handler but not references captured by it.
Connections can call the handler concurrently. HTTP/1.1 maintains response
order. HTTP/2 dispatches independent handlers per stream. Shared mutable
application state requires synchronization. The request reference expires when the
handler completes. Return a response for application errors. A Task error
terminates an HTTP/1.1 connection or resets an HTTP/2 stream.

Pass `ServerOptions` to either `serve` overload. Accepting a pre-bound
listener borrows it through the entire operation. `max_connections` limits
admission before accept. The optional `on_error` observer receives isolated
connection failures, not individual reset stream errors. For custom
admission, await `serve_connection` with an owned accepted socket instead.

Connections are bounded by default. Zero disables a limit.

| `ServerOptions` | Default | Covers |
| --- | ---: | --- |
| `header_timeout` | 30 s | Complete headers. The first message counts from accept, later ones from their first byte |
| `body_timeout` | 5 min | The whole incoming body, including streamed uploads. Raise it for long uploads |
| `idle_timeout` | 60 s | No transport progress while waiting for the peer to send or receive |

Idle time excludes handlers and body producers, so a slow handler or quiet event
stream is not cut off. These are not handler execution limits, and a silent
event stream does not detect a vanished peer; send periodic comments or events for that.
An unused keep-alive connection closes after `idle_timeout` without an `on_error`
report, and HTTP/2 sends GOAWAY first. Other expiries report `timed_out` and close the
connection, including its other HTTP/2 streams. For HTTP/2 the first header
deadline also covers the preface.

Supply a `CancelSource::token()` as `ServerOptions::drain` and cancel the
source to stop accepting, finish admitted handlers, and send HTTP/2 GOAWAY.
Cancelling the serve Task instead cancels and drains child work. Neither can
preempt uncooperative handlers. Use an outer timeout for bounded shutdown.

## Content

- `form(target, fields)` and `multipart(target, parts)` return
  `Result<Request>`. They encode buffered POST bodies, not incoming uploads.
  Multipart file bytes are supplied by the caller.
- `parse_multipart(request)` synchronously decodes buffered form data.
  `co_await read_multipart(request)` also handles a streaming server request,
  incrementally consuming its borrowed source. Both return owned parts in
  wire order, including repeated fields. Data is buffered in the output;
  filenames are untrusted metadata, never paths to open. `MultipartLimits`
  defaults to 4 MiB of encoded data, 8 KiB of headers per part and 128 parts.
  Budget failures report `message_size`; malformed or unsupported forms
  report `invalid_argument`. No preamble, epilogue, escaped quotes,
  `filename*` or Content-Transfer-Encoding. No recursive multipart decoding.
- `cookies(pairs)` and `set_cookie(name, value)` return checked fields.
  Append them to request or response headers. Cookie storage is off by default.
  Set `ClientOptions::max_cookies` to opt into a bounded in-memory jar per
  client. Each redirect hop updates it. An explicit Cookie field overrides it.
  Path matches prefer longer paths; replacement preserves insertion order.
  The oldest entry is evicted at capacity. Max-Age overrides Expires
  (IMF-fixdate only). Secure requires HTTPS. Fields over 4096 bytes,
  partitioned cookies and non-matching domains are ignored. Only the exact
  origin is supported, with no subdomain sharing, browser SameSite policy
  or disk persistence. Use separate clients for separate identities.
- `StaticFile::load(path, type, limit)` reads a trusted file synchronously
  before serving. Capture the resulting immutable snapshot by value and
  return `file.serve(request)`. Single GET byte ranges support prefix,
  suffix and open-ended positions. Unsatisfiable ranges return 416.
  Multiple, malformed and conditional ranges fall back to the full response.
  This is not a directory server or an async filesystem backend.
- `events(next)` creates a streamed SSE response. The callable returns
  `Task<std::optional<http::Event>>`; nullopt ends the response. Each event
  carries data and optional event and id fields. No automatic heartbeats.

## Routing

```cpp
weave::Task<http::Response> user(http::Request &request)
{
  auto id = request.param("id");
  if (!id)
    co_return http::text("Missing id", 400);
  auto format = request.query("format").value_or("short");
  co_return http::text(std::string(*id) + ": " + format);
}

weave::Task<void> listen()
{
  http::Router router;
  auto route = router.get("/users/:id", user);
  if (!route)
    co_await weave::fail(route.error());
  co_await http::serve("127.0.0.1", 8080, std::move(router));
}
```

Register routes with `get`, `post` or `add(method, pattern, handler)`.
Check each synchronous result before serving. The router owns its callbacks,
not their reference captures. Do not change the router while it is in use.

- Paths are case-sensitive and trailing slashes matter. A `:name` captures
  one nonempty segment. Names use ASCII letters, digits and underscores,
  with no leading digit. A duplicate method and pattern fails even when
  only the parameter names differ.
- Literal segments beat captures at the first difference, **before**
  method selection. A missing path yields 404. The wrong method on a
  known path yields 405 with Allow. HEAD falls back to GET.
- `request.path()` borrows the encoded path without its query. Captures
  decode once after matching, so `a%2Fb+c` becomes one value `a/b+c`.
  `param(name)` borrows the decoded parameter, not a filesystem-safe path.
  No dot-segment or slash normalization is performed.
- `query(name)` returns the first decoded value or `nullopt`.
  `query_all(name)` preserves repeated values in order. Each lookup parses
  the query on demand and returns owning strings. A bare key and a key
  with an empty value both yield an empty string. In queries, `+` means
  space and `%2B` means plus. Invalid escapes and encoded NUL are rejected.

Use `router.use(filter)` before serving to wrap dispatch, including 404 and
405 responses. Filters run in registration order, before parameters are
matched. Each may return early or await the borrowed next handler once:

```cpp
weave::Task<http::Response> no_store(http::Request &request, http::Handler &next)
{
  auto response = co_await next(request);
  response.headers.push_back({"Cache-Control", "no-store"});
  co_return response;
}
```

## JSON

Select `"-DWEAVE_MODULES=http;json"`, link both `weave::http` and
`weave::json`, and include `<weave/http/json.hpp>`. The adapter is absent
from HTTP-only builds. Plain HTTP does not depend on Glaze.

```cpp
struct User {
  std::string name;
};

weave::Task<http::Response> create_user(http::Request &request)
{
  auto user = http::read_json<User>(request);
  if (!user)
    co_return http::text("Invalid user", 400);
  auto response = http::json(*user, 201);
  if (!response)
    co_await weave::fail(response.error());
  co_return std::move(*response);
}

// Inside a client Task:
auto response = co_await http::post_json(client, "/users", User{"Alex"});
if (response.status == 201) {
  auto user = http::read_json<User>(response);
  if (!user)
    co_await weave::fail(user.error());
}
```

`http::post_json(url, value)` also works without a client. Both overloads
serialize immediately, own the bytes through the lazy POST and supply
Content-Type. Pass extra headers last, without a second Content-Type.
Encoding failures fail the Task before network I/O. Response creation
and decoding are synchronous and return checked results. Decoding does
not check status or media type. Views in decoded records borrow the
unchanged body. Pass a `weave::json::Failure *` to `read_json` for the
native error and byte offset.

## Protocol selection

| Version | Cleartext TCP | TLS |
| --- | --- | --- |
| `automatic` | HTTP/1.1 | ALPN h2 or http/1.1; no selection means HTTP/1.1 |
| `http1` | HTTP/1.1 | http/1.1 or no selection |
| `http2` | HTTP/2 prior knowledge | h2 required |

HTTPS uses verified TLS by default. An explicitly supplied
`ClientOptions::tls` replaces the default TLS policy, including ALPN.
For HTTPS servers set `ServerOptions::tls` to a checked
`TlsContext::server` result with a certificate and key. Configure
`.alpn = {"h2", "http/1.1"}` for both versions, or advertise only the
required version. Load reusable credentials outside the I/O loop when
possible. There is no plaintext retry after a TLS failure.

## Limits

- Bodies are buffered binary strings. Defaults: 4 MiB per body, 32 KiB
  header budget, 16 HTTP/2 streams and up to 16 requests per client batch.
  These are protocol budgets, not exact heap limits. HTTP/1.1 counts raw
  incoming framing including chunk metadata. HTTP/2 charges decoded name
  and value lengths plus 32 bytes per field on receipt.
- Plain TCP starts with a 16 KiB read buffer. A full buffered HTTP/1.1
  or HTTP/2 read triggers a reusable 64 KiB allocation on the next read.
  HTTP/1.1 streaming alone never triggers that allocation, but reuses it
  if already present. TLS keeps the 16 KiB plaintext read size.
  A large Content-Length alone does not allocate
  the body. For known lengths, buffered reads can reserve up to 128 KiB,
  1 MiB and 4 MiB after receiving 16 KiB, 128 KiB and 1 MiB respectively,
  capped by the declared length. Larger bodies still obey `body_bytes`.
- Repeated fields are preserved. `http::header` borrows the first matching
  value. Use `Request::authority` rather than relying on a Host field.
  Outgoing authority, connection and framing fields are managed by the
  library. HEAD suppresses the response body. Received trailers are not
  exposed. HTTP/1.1 accepts chunked and close-delimited responses.
- No server push, CONNECT, Expect, protocol upgrades, HTTP/3, QUIC or WebSockets.

## Private parsers

HTTP/1.1 uses llhttp 9.4.3; URLs use uriparser 1.0.2. These are the same
pinned sources used by PostgreSQL OAuth, compiled with independent C
symbol prefixes. Neither module links the other. HTTP/2 framing, HPACK,
flow control and stream state use nghttp2. The vendor directory contains
only the unmodified C library sources, headers, version template and license
from [nghttp2 v1.72.0](https://github.com/nghttp2/nghttp2/releases/tag/v1.72.0)
(tag tarball SHA-256 `0c26590f19f5f152fc05e67eef1d9bae41ffb334d813b8fbd0cb88c30178a4c5`).
On upgrades refresh the private symbol list and check both platforms.
Single byte ranges and multipart form decoding adapt the MIT-licensed
[cpp-httplib v0.25.0 parsers](https://github.com/yhirose/cpp-httplib/blob/v0.25.0/httplib.h#L5317)
with checked conversion and bounded incremental input. Set-Cookie handling
ports the MIT-licensed [jshttp/cookie v1.1.1 parser](https://github.com/jshttp/cookie/blob/v1.1.1/src/index.ts#L406)
without URL decoding. No native parser headers or targets are exported.

## Local qualification

With tests enabled, `WEAVE_HTTP_INTEROP=ON` builds an independent Go 1.24+
standard-library peer. The tests run loopback transfers in both directions
for HTTP/1.1 and HTTP/2 over TCP and verified TLS, with ephemeral certificates.
They check version selection, repeated fields, streamed downloads and
multipart uploads, not exhaustive protocol conformance.

`WEAVE_HTTP_ROUNDTRIP=ON` requires MSVC or Clang with libFuzzer. It generates
application data and checks form/query and multipart round trips for 2,000
iterations per CTest run. Use Release for decoder coverage: MSVC Debug
instruments the generator only. Neither option changes the installed library.
For example, with OpenSSL and zlib configured:

```sh
cmake --preset windows-ci -B build/http -DWEAVE_MODULES=http -DWEAVE_HTTP_INTEROP=ON -DWEAVE_HTTP_ROUNDTRIP=ON
cmake --build build/http --config Release --parallel 1 --target weave_http_tests weave_http_interop weave_http_roundtrip
ctest --test-dir build/http -C Release --no-tests=error -j 1 -R "^weave_http_" --output-on-failure
```

## Comparison

### Windows client and server matrix

Local Windows 11 build 22631, Ryzen 9 9900X (12 physical cores), MSVC 19.44
Release, 2026-12-30 to 2026-12-31. Persistent loopback GET /bench, status, version,
body and request counts checked. Five randomized repetitions (seed 712),
one case at a time. Medians [min-max], retaining outliers. Changes use
unrounded medians. Neither synthetic tests nor smoke runs are timing data.

**Client comparisons** use one outstanding request per connection unless
noted, with one dedicated physical core per endpoint. Cleartext HTTP/2
uses prior knowledge. TLS uses ALPN and a trusted test CA, excluding
setup and handshake time. The 32 B and 64 KiB cases use 128 warmups and
1,024 measured requests; 1 and 4 MiB use 16 and 128.

Pair compares updating both Weave endpoints. Client isolates the client
change against the **same updated server** used for libcurl 8.24.0 with
nghttp2 1.72.0, Go 1.27.4 net/http and .NET 10 HttpClient (tiered
compilation off). TLS backends differ. Throughput is response payload
MiB/s, not wire speed or a measurement of file I/O, uploads or remote
links. Buffered clients materialize the response. For streaming, a Weave
producer serves 1 or 4 MiB from memory without a declared length. Clients
compare bytes as they arrive and verify the exact count at EOF. Weave and
libcurl use callbacks; Go and .NET read into reusable 64 KiB buffers.

**HTTP/2 streaming** compares sink credit and four-frame TCP batches
(HTTP archive SHA-256 prefixes `410d3e50e4a17af9` to `62794c9c493a055c`).
The crossed comparison runs all four combinations of old and new clients
and servers. All 280 samples including HTTP/1.1 controls passed validation.

| HTTP/2 stream | Before | After | Pair | Client | libcurl | Go | .NET |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| TCP 1 MiB | 1,751 | 1,976 [1,875-1,995] | +12.8% | +1.4% | 1,983 | 1,605 | 1,526 |
| TCP 4 MiB | 1,889 | 2,291 [2,199-2,331] | +21.3% | +3.2% | 2,312 | 1,827 | 1,814 |
| TLS 1 MiB | 1,397 | 1,503 [1,497-1,530] | +7.6% | +8.4% | 909 | 1,226 | 1,321 |
| TLS 4 MiB | 1,519 | 1,675 [1,559-1,686] | +10.3% | +8.8% | 1,069 | 1,384 | 1,524 |

On TCP the server change alone improved throughput by 11.3% and 17.5%
at 1 and 4 MiB. Differences from libcurl were inconclusive. On TLS the
client change helped with either server: +6.6% and +7.8% against the old
server, and positive in every repetition against both servers.

The earlier comparison with the same binaries and core placement showed
1 MiB TCP improving 17.3% but TLS dropping 13.7%, from 1,409 [407-1,429]
to 1,216 [607-1,510] MiB/s. All six HTTP/2 combinations, including the
unchanged pair, slowed in repetitions 1 and 5. TLS changes ranged from
-15% to +49% there versus +6% to +10% in the crossed comparison.
The cause of those stalls is unknown. Neither run excludes outliers.
A separate instrumented 108-request TCP run counted 835 vs 375 client
write submissions and 2,600 vs 2,057 server writes including warmup.

**TLS record batching** compares HTTP archive SHA-256 prefixes
`5b38edfa903c1827` and `6c07cf2bac4c851e` before and after record
batching (TLS archives `a5e901f1007bd967` and `e7822cffb1b9a499`).
All 300 samples passed. The last two rows are 32 B controls in requests/s.

| HTTP over TLS | Before | After | Pair | Client | libcurl | Go | .NET |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 1.1 64 KiB buffered | 391 | 587 [371-671] | +49.9% | +4.7% | 274 | 428 | 489 |
| 2 64 KiB buffered | 354 | 431 [241-585] | +21.9% | +10.0% | 244 | 275 | 284 |
| 1.1 1 MiB buffered | 789 | 1,227 [896-1,399] | +55.6% | +23.7% | 495 | 1,242 | 1,001 |
| 2 1 MiB buffered | 601 | 819 [745-978] | +36.2% | -2.3% | 406 | 762 | 823 |
| 1.1 4 MiB buffered | 791 | 1,113 [1,078-1,201] | +40.8% | -0.8% | 597 | 1,021 | 751 |
| 2 4 MiB buffered | 637 | 978 [897-1,012] | +53.6% | +0.6% | 475 | 905 | 797 |
| 1.1 1 MiB stream | 905 | 1,641 [1,575-1,696] | +81.4% | +1.5% | 1,056 | 1,615 | 1,851 |
| 2 1 MiB stream | 666 | 1,182 [1,143-1,219] | +77.4% | +2.4% | 848 | 1,012 | 1,053 |
| 1.1 32 B buffered | 17,207 | 16,982 [14,343-19,685] | -1.3% | +1.4% | 15,168 | 14,411 | 16,637 |
| 2 32 B buffered | 12,433 | 12,799 [11,813-16,380] | +3.0% | +2.6% | 10,552 | 11,404 | 14,095 |

Most of the gain came from sending the response, not receiving it.
All 1 and 4 MiB paired runs improved. Streaming improved 74-82% on
HTTP/1.1 and 72-80% on HTTP/2. The HTTP/2 streaming median p50 fell
from 1,389 to 792 us; p99 was noisy (1,222-2,695 us after). Weave
trailed .NET in all five HTTP/1.1 streaming pairs. The 32 B changes
and the HTTP/2 64 KiB change were inconclusive. HTTP/1.1 64 KiB
improved by 0.3-85%, too variable to predict the magnitude.

An instrumented build (`WEAVE_PROFILE_RUNTIME=ON`, not used for timing)
counted 13,468 vs 7,150 client TCP reads and 7,242 vs 2,720 server writes
over 108 HTTP/2 TLS streamed requests including warmup. For buffered
1 MiB responses those counts were 14,863 vs 6,903 and 9,292 vs 2,596.
These are transport submissions, not TLS records or network packets.

**TCP transfers** compare separate changes using the same workload.
Buffered rows measure staged allocation (`1049520`, HTTP archive
`a1b6f7ca92a94634`, to `ec7ae8d3c05c117b`). HTTP/1.1 streaming
measures avoiding the extra 64 KiB buffer (`6c07cf2bac4c851e` to
`410d3e50e4a17af9`).
The final 32 B rows are requests/s from the
earlier flow-control comparison (`3e50053de05639fc` to
`a1b6f7ca92a94634`); x16 waits for 16 responses per wave, 32 warmup
and 512 timed waves, changing the client only.

| HTTP over TCP | Before | After | Pair | Client | libcurl | Go | .NET |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 1.1 64 KiB | 831 | 877 [827-911] | +5.6% | +29.1% | 440 | 690 | 721 |
| 2 64 KiB | 654 | 621 [375-625] | -5.2% | -4.1% | 444 | 407 | 500 |
| 1.1 1 MiB | 1,666 | 1,950 [1,930-2,008] | +17.0% | +16.8% | 782 | 1,894 | 1,713 |
| 2 1 MiB | 1,774 | 1,746 [1,726-1,771] | -1.5% | -1.2% | 666 | 1,142 | 1,385 |
| 1.1 4 MiB | 1,328 | 1,930 [1,373-1,934] | +45.4% | +46.8% | 1,095 | 1,633 | 1,344 |
| 2 4 MiB | 1,271 | 1,653 [1,111-1,746] | +30.1% | +31.4% | 553 | 1,369 | 1,220 |
| 1.1 1 MiB stream | 2,042 | 2,109 [1,795-2,223] | +3.3% | -0.8% | 2,340 | 2,149 | 2,189 |
| 1.1 32 B | 28,363 | 28,978 [26,666-29,748] | +2.2% | +1.2% | 25,163 | 24,178 | 23,714 |
| 2 32 B | 21,361 | 22,729 [21,793-23,475] | +6.4% | -0.5% | 19,531 | 20,116 | 21,731 |
| 2 x16 32 B | 142,097 | 143,923 [142,519-145,069] | n/a | +1.3% | 45,033 | 43,499 | 125,058 |

The HTTP/1.1 streaming change saves storage, not a demonstrated speedup.
With the server fixed, client throughput moved from 2,126 to 2,109 MiB/s
(-13.2% to +1.6% across pairs). Smaller reads can require more submissions.
HTTP/1.1 buffered TCP improved in all five pairs at 1 MiB (+11% to +25%)
and 4 MiB (+3% to +46%). The HTTP/2 4 MiB result was inconclusive (-10%
to +41%). Treat small-message differences as noisy.

**Server scaling** below measures the earlier write-coalescing change
(`7ac59b31436c6ebe` to `3e50053de05639fc`), not the bulk transfer build.
Medians in requests/s with a fixed Go load generator on four separate cores.
One process and listener per server core, one Weave Context or Go
GOMAXPROCS=1 per process. Equal distribution of persistent connections
with one outstanding request each, cleartext 32-byte responses. 16
connections use 128 warmups and 1,024 measured requests each, 64 use
32 and 256. This compares independent shards, not Runtime scaling.
16/32 server cores unavailable with the fixed client budget.

| HTTP | Connections | Cores | Before | After | Change | Go | After vs Go |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 1.1 | 16 | 1 | 34,060 | 53,311 [52,800-53,579] | +56.5% | 47,083 | +13.2% |
| 1.1 | 16 | 2 | 64,472 | 91,870 [89,887-92,469] | +42.5% | 82,621 | +11.2% |
| 1.1 | 16 | 4 | 114,637 | 138,199 [128,302-138,724] | +20.6% | 141,401 | -2.3% |
| 1.1 | 16 | 8 | 122,661 | 143,108 [115,986-146,197] | +16.7% | 146,516 | -2.3% |
| 2 | 16 | 1 | 32,714 | 46,860 [46,606-48,173] | +43.2% | 27,898 | +68.0% |
| 2 | 16 | 2 | 61,824 | 88,273 [86,856-89,044] | +42.8% | 53,341 | +65.5% |
| 2 | 16 | 4 | 107,254 | 135,161 [134,342-138,812] | +26.0% | 95,161 | +42.0% |
| 2 | 16 | 8 | 118,649 | 143,519 [141,629-144,877] | +21.0% | 120,478 | +19.1% |
| 1.1 | 64 | 1 | 33,808 | 53,529 [53,114-54,634] | +58.3% | 45,726 | +17.1% |
| 1.1 | 64 | 2 | 66,187 | 98,930 [98,892-99,559] | +49.5% | 87,176 | +13.5% |
| 1.1 | 64 | 4 | 121,851 | 132,668 [123,945-134,490] | +8.9% | 136,534 | -2.8% |
| 1.1 | 64 | 8 | 125,162 | 141,554 [135,325-142,043] | +13.1% | 142,619 | -0.8% |
| 2 | 64 | 1 | 32,736 | 47,295 [46,147-47,542] | +44.5% | 26,879 | +76.0% |
| 2 | 64 | 2 | 62,883 | 94,962 [92,542-97,094] | +51.0% | 52,115 | +82.2% |
| 2 | 64 | 4 | 114,098 | 130,379 [104,425-132,315] | +14.3% | 96,611 | +35.0% |
| 2 | 64 | 8 | 120,086 | 137,846 [137,223-139,174] | +14.8% | 115,986 | +18.9% |

The 16-connection HTTP/1.1 improvement at eight cores and 64-connection
HTTP/2 improvement at four cores were inconsistent across paired runs.
At 64 connections, HTTP/1.1 versus Go is inconclusive at four and eight
cores (including a Go outlier of 69,821 requests/s at four). The plateau
is not evidence of either endpoint's maximum capacity.

A separate instrumented build (`WEAVE_PROFILE_RUNTIME=ON`, not used for
timings) counted 9,216 vs 4,608 server writes over 4,608 HTTP/1.1 requests
and 17,410 vs 546 over 544 HTTP/2 waves, including startup and shutdown.
HTTP/1.1 combines buffered messages up to 16 KiB without waiting on producers;
that HTTP/2 build collected ready output until 32 chunks or at least 16 KiB.
These are write submissions, not wire packet counts.

To reproduce, install two Release HTTP builds in
`build/http-comparison/{before,current}-install`. In a VS x64 developer
prompt, set `$b` to the absolute build/http-comparison directory and
`$curl` to the extracted x64 curl distribution. Make the OpenSSL, zlib
and curl runtime DLLs available on PATH. Repeat the two CMake commands
for each `$name` (before and current); use a new output filename per run.

```powershell
lib /def:$curl/bin/libcurl-x64.def /machine:x64 /name:libcurl-x64.dll /out:$b/libcurl-x64.lib
cmake -G "Visual Studio 17 2022" -A x64 -S modules/http/benchmarks -B "$b/$name" "-Dweave_DIR=$b/$name-install/lib/cmake/weave" "-DCURL_INCLUDE_DIR=$curl/include" "-DCURL_LIBRARY=$b/libcurl-x64.lib"
cmake --build "$b/$name" --config Release --parallel 1
go build -p 1 -o "$b/nethttp.exe" modules/http/benchmarks/peers/nethttp.go
dotnet build modules/http/benchmarks/peers/dotnet/Client.csproj -c Release -m:1 --artifacts-path "$b/dotnet" -o "$b/client"
python -B modules/http/benchmarks/matrix.py $b benchmarks/results/http/primary.jsonl
python -B modules/http/benchmarks/matrix.py $b benchmarks/results/http/batch.jsonl --batch
python -B modules/http/benchmarks/matrix.py $b benchmarks/results/http/tcp32.jsonl --variant tcp32
python -B modules/http/benchmarks/matrix.py $b benchmarks/results/http/tls32.jsonl --variant tls32
python -B modules/http/benchmarks/matrix.py $b benchmarks/results/http/tcp64k.jsonl --variant tcp64k
python -B modules/http/benchmarks/matrix.py $b benchmarks/results/http/tls64k.jsonl --variant tls64k
python -B modules/http/benchmarks/matrix.py $b benchmarks/results/http/tcp1m.jsonl --variant tcp1m
python -B modules/http/benchmarks/matrix.py $b benchmarks/results/http/tls1m.jsonl --variant tls1m
python -B modules/http/benchmarks/matrix.py $b benchmarks/results/http/tcp4m.jsonl --variant tcp4m
python -B modules/http/benchmarks/matrix.py $b benchmarks/results/http/tls4m.jsonl --variant tls4m
python -B modules/http/benchmarks/matrix.py $b benchmarks/results/http/stream-tcp1m.jsonl --variant stream-tcp1m
python -B modules/http/benchmarks/matrix.py $b benchmarks/results/http/stream-tls1m.jsonl --variant stream-tls1m
python -B modules/http/benchmarks/matrix.py $b benchmarks/results/http/stream-tcp4m.jsonl --variant stream-tcp4m
python -B modules/http/benchmarks/matrix.py $b benchmarks/results/http/stream-tls4m.jsonl --variant stream-tls4m
python -B modules/http/benchmarks/matrix.py $b benchmarks/results/http/wide.jsonl --variant wide
python -B modules/http/benchmarks/report.py benchmarks/results/http/primary.jsonl
python -B modules/http/benchmarks/report.py benchmarks/results/http/batch.jsonl
python -B modules/http/benchmarks/report.py benchmarks/results/http/tcp1m.jsonl
python -B modules/http/benchmarks/report.py benchmarks/results/http/tcp4m.jsonl
python -B modules/http/benchmarks/report.py benchmarks/results/http/stream-tls1m.jsonl
python -B modules/http/benchmarks/report.py benchmarks/results/http/stream-tls4m.jsonl
```

Append `--smoke` to any matrix command to check peers without collecting
qualified measurements. The report rejects incomplete, failed, duplicate
or mixed-workload evidence. Keep the JSON Lines outside source control.
In streaming reports, `before_pair` and `current` run matching builds at
both ends. The `vs_before_pair_pct` field isolates the server change on
the `before` row and the client change on the `current_on_before` row.

### Single-connection Linux comparison

The [local comparison](benchmarks/compare.py) measures one outstanding
GET on one persistent loopback connection, with a 32-byte body and a single
Context at each Weave endpoint. Cleartext HTTP/2 uses prior knowledge.
Each run validates status, protocol, payload and server request count. Five
repetitions per case rotate in order; each uses 32 warmups and 500 timed
requests. No measurements run as part of correctness tests.

Local diagnostic, Ryzen 9 9900X, WSL2 Linux (8 logical CPUs visible), GCC
15.2 Release, liburing 2.14, libcurl 8.18.0 with nghttp2 1.68.0. No CPU
pinning. The client comparison holds the new server fixed. Medians below;
brackets are full min/max across repetitions. Latencies are microseconds.

| Client | Requests/s | p50 | p99 |
| --- | ---: | ---: | ---: |
| HTTP/1.1 before | 8,920 [8,483-9,296] | 102.7 | 241 [182-266] |
| HTTP/1.1 after | 8,739 [8,471-9,034] | 105.3 | 239 [223-272] |
| HTTP/1.1 libcurl | 7,739 [7,531-8,051] | 121.6 | 268 [201-317] |
| HTTP/2 before | 8,117 [7,876-8,162] | 116.5 | 262 [224-305] |
| HTTP/2 after | 7,881 [7,579-8,018] | 118.4 | 276 [261-301] |
| HTTP/2 libcurl | 6,653 [6,577-6,988] | 141.0 | 309 [258-354] |

Median throughput changed by -2.0% and -2.9% for the two Weave clients.
The run ranges overlap; the magnitude is inconclusive, especially for p99.
With libcurl fixed and the **server** varied, HTTP/1.1 went from 7,710
to 7,739 requests/s (+0.4%) and HTTP/2 from 6,933 to 6,653 (-4.0%).
These are end-to-end measurements, not server capacity or scaling results.
Both snapshots were local working trees: buffered client/serialized server
versus concurrent streaming implementation before the listener error
observer, GOAWAY and content cleanup. The two Linux HTTP archives had SHA-256
prefixes `6afedad17d669325` and `477a65ea4c1e082b`. No failed samples.

To reproduce, install each HTTP build to its own prefix and install the
libcurl development files with HTTP/2 support. From the repository root,
repeat the first two commands per prefix using separate build directories:

```sh
cmake -S modules/http/benchmarks -B build/http-after -DCMAKE_BUILD_TYPE=Release -Dweave_DIR=/path/to/after/lib/cmake/weave
cmake --build build/http-after --parallel 1
python3 modules/http/benchmarks/compare.py build/http-before/http_compare build/http-after/http_compare
```

Preserve all emitted JSON Lines, including failures, outside source control.
