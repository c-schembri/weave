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
  expiry is checked at checkout. A partial exchange retires the transport.
  A pool can connect again for a later request, without replay. A default
  single connection that was retired returns `not_connected` for ordinary
  requests. Pull readers allow replacement of a discarded connection.
- HTTP/2 uses a single reader and writer per connection. Concurrent requests
  have separate completion, cancellation and flow control. Local capacity
  is `limits.streams`; nghttp2 also honors peer stream limits. One cancelled
  request normally sends RST_STREAM. GOAWAY stops new submissions; existing
  accepted streams can finish. A connection fault affects all outstanding
  requests. There is no automatic replay or second HTTP/2 transport.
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
`Response::source`, instead of filling `body`. Fill the supplied span,
return the count, and return zero at EOF. HTTP/1.1 uses chunked encoding.
HTTP/2 defers DATA until the producer is ready. Producers and sinks are
awaited, never given ownership of their buffers. A response producer must
own its state beyond handler return, including any callable captures.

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
the budget can receive up to 1 MiB of credit at a time. Streaming readers
keep the initial window even if the length is known. Connection credit
is separate (4 MiB), not an aggregate memory limit.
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

Set `idle_timeout`, `header_timeout` and `body_timeout` to bound read waits.
Zero disables a deadline. For HTTP/2 the initial header deadline also covers
the preface. The earliest pending header/body deadline applies to the shared
transport read, so expiry may close the entire connection. These are not
handler execution or write timeouts.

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
- Plain TCP starts with a 16 KiB read buffer. After a full read, the next
  read allocates a reusable 64 KiB buffer for that connection. TLS keeps
  the 16 KiB read size. A large Content-Length alone does not cause
  allocation of the body.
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
Release, 2026-12-30. Persistent loopback GET /bench, status, version,
body and request counts checked. Five randomized repetitions (seed 712),
one case at a time. Medians [min-max], retaining outliers. Changes use
unrounded medians. Neither synthetic tests nor smoke runs are timing data.

**Buffered transfers** use one outstanding request on one connection,
one dedicated physical core per endpoint. Cleartext HTTP/2 uses prior
knowledge. TLS uses ALPN and a trusted test CA, excluding setup and
handshakes; peers use different TLS backends. The 32 B and 64 KiB cases
use 128 warmups and 1,024 measured requests; 1 MiB uses 16 and 128.
All 385 samples passed, including small-message controls.

Before = previous Weave client and server (local Release HTTP archive
SHA-256 prefix `3e50053de05639fc`); after = both updated
(`a1b6f7ca92a94634`). Pair compares those endpoints. Client isolates
the client change against the **same updated server** used for libcurl
8.24.0 with nghttp2 1.72.0, Go 1.27.4 net/http and .NET 10 HttpClient
(tiered compilation off). Throughput is response payload MiB/s, not
wire speed or a measurement of streamed files, uploads or remote links.

| HTTP, transport, body | Before | After | Pair | Client | libcurl | Go | .NET |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 1.1 TCP 64 KiB | 559 | 839 [789-851] | +50.0% | +48.2% | 551 | 801 | 824 |
| 2 TCP 64 KiB | 343 | 666 [639-668] | +94.3% | +77.2% | 490 | 409 | 513 |
| 1.1 TLS 64 KiB | 641 | 651 [623-662] | +1.5% | +3.1% | 444 | 593 | 654 |
| 2 TLS 64 KiB | 332 | 552 [519-578] | +66.3% | +76.7% | 400 | 382 | 454 |
| 1.1 TCP 1 MiB | 852 | 1,677 [1,587-1,686] | +96.8% | +92.2% | 805 | 1,866 | 1,584 |
| 2 TCP 1 MiB | 450 | 1,752 [1,743-1,765] | +289.1% | +292.3% | 661 | 1,195 | 1,395 |
| 1.1 TLS 1 MiB | 754 | 997 [958-1,008] | +32.3% | +32.4% | 602 | 1,014 | 961 |
| 2 TLS 1 MiB | 394 | 815 [799-826] | +107.2% | +114.3% | 516 | 657 | 801 |

At 1 MiB all five paired runs improved: HTTP/1.1 by 88-111% on TCP and
26-33% on TLS, HTTP/2 by 277-311% and 101-120%. Go still leads HTTP/1.1
at 1 MiB. HTTP/2 TLS vs .NET at 1 MiB is inconclusive, as is HTTP/1.1
TLS before vs after at 64 KiB. Median HTTP/2 TCP p50 at 1 MiB fell from
2,098 to 518 us. Tail estimates are noisy: p99 ranged from 2,467 to
8,409 us before and 661 to 832 us after, with just 128 requests per run.

**Small-message controls**, requests/s. The x16 case waits for all 16
HTTP/2 responses per wave (32 warmup and 512 timed waves); its baseline
changes the client only. Several outliers affected 32 B TCP runs, including
a 14,964 requests/s HTTP/1.1 baseline. Treat small deltas as inconclusive.

| HTTP, transport, body | Before | After | Pair | Client | libcurl | Go | .NET |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 1.1 TCP 32 B | 28,363 | 28,978 [26,666-29,748] | +2.2% | +1.2% | 25,163 | 24,178 | 23,714 |
| 2 TCP 32 B | 21,361 | 22,729 [21,793-23,475] | +6.4% | -0.5% | 19,531 | 20,116 | 21,731 |
| 1.1 TLS 32 B | 26,679 | 26,581 [24,733-26,854] | -0.4% | +0.1% | 23,253 | 22,766 | 24,260 |
| 2 TLS 32 B | 19,643 | 21,399 [20,322-21,937] | +8.9% | +3.1% | 17,599 | 19,943 | 18,154 |
| 2 TCP x16 32 B | 142,097 | 143,923 [142,519-145,069] | n/a | +1.3% | 45,033 | 43,499 | 125,058 |

A separate `WEAVE_PROFILE_RUNTIME=ON` build counted operations, not packets
or timings. Over 108 TCP requests of 1 MiB including warmup, HTTP/1.1
client reads fell from 7,020 to 1,837. HTTP/2 client reads fell from
11,604 to 2,246, client writes from 2,601 to 379 and server writes from
7,670 to 2,378. At 65,535 vs 65,536 bytes HTTP/2 server writes were
434 vs 542 before, 218 for both after. The writer now collects immediately
ready nghttp2 output until 32 chunks or at least 48 KiB, without waiting
for more data.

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
python -B modules/http/benchmarks/matrix.py $b benchmarks/results/http/wide.jsonl --variant wide
python -B modules/http/benchmarks/report.py benchmarks/results/http/primary.jsonl
python -B modules/http/benchmarks/report.py benchmarks/results/http/batch.jsonl
python -B modules/http/benchmarks/report.py benchmarks/results/http/tcp1m.jsonl
```

Append `--smoke` to any matrix command to check peers without collecting
qualified measurements. The report rejects incomplete, failed, duplicate
or mixed-workload evidence. Keep the JSON Lines outside source control.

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
