#include <weave/http.hpp>
#include <weave/timer.hpp>
#include "tls_certificates.hpp"
#include <chrono>
#include <algorithm>
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

using namespace weave;
using namespace std::chrono_literals;
using http::Version;

// The query overload must not steal braced headers from existing calls.
static_assert(requires(http::Client &client) {
  client.get("/", {});
  client.get("/", {{"accept", "text/plain"}});
  http::get("http://localhost/", {{"accept", "text/plain"}});
});

static Task<http::Response> echo(http::Request &request)
{
  CHECK(!request.authority.empty());
  CHECK(request.version != Version::automatic);
  if (request.target == "/missing") {
    co_return http::text("missing", 404);
  }
  if (request.method == "POST") {
    co_return http::text(std::move(request.body));
  }
  co_return http::text(request.target);
}

static Task<void> accept_one(TcpListener &listener, http::ServerOptions options)
{
  auto stream = co_await listener.accept({.no_delay = true});
  co_await http::serve_connection(std::move(stream), echo, std::move(options));
}

static Task<void> round_trip(http::ClientOptions options, Version expected)
{
  auto client = co_await http::Client::create(std::move(options));
  http::Request invalid;
  invalid.headers.push_back({"X-Test", "bad\r\nInjected: true"});
  auto rejected = co_await as_result(client.request(std::move(invalid)));
  CHECK(!rejected);
  if (!rejected) {
    CHECK(rejected.error() == std::errc::invalid_argument);
  }

  auto first = co_await client.get("/a%2Fb?q=42");
  CHECK(first.version == expected);
  CHECK(first.body == "/a%2Fb?q=42");
  CHECK(http::header(first.headers, "CONTENT-Type") == "text/plain; charset=utf-8");
  std::string field = "a+b &c#";
  auto deferred = client.get("/items?x=1", http::query("a b", std::string_view(field), "k", -12, "k", true));
  field.clear();
  auto encoded = co_await std::move(deferred);
  CHECK(encoded.body == "/items?x=1&a%20b=a%2Bb%20%26c%23&k=-12&k=true");
  auto nul = co_await as_result(client.get("/", http::query("k", std::string("a\0b", 3))));
  CHECK_FALSE(nul);
  if (!nul) {
    CHECK(nul.error() == std::errc::invalid_argument);
  }

  std::vector<http::Request> requests(4);
  requests[0].target = "/missing";
  requests[1].method = "POST";
  requests[1].body.assign(155000, '\0');
  requests[2].method = "POST";
  requests[2].body.assign(175000, 'b');
  requests[3].method = "HEAD";

  auto replies = co_await client.batch(std::move(requests));
  REQUIRE(replies.size() == 4);
  if (replies.size() != 4) {
    co_await fail(std::errc::invalid_argument);
  }
  CHECK(replies[0].status == 404);
  CHECK(replies[1].body == std::string(155000, '\0'));
  CHECK(replies[2].body == std::string(175000, 'b'));
  CHECK(replies[3].body.empty());

  // Cross the HTTP/2 credit boundaries and fill the default buffered body budget.
  for (std::size_t size : {65535, 65536, 262145, 1048593, 4 * 1024 * 1024}) {
    std::string payload(size, '\0');
    for (std::size_t i = 0; i < size; ++i) {
      payload[i] = static_cast<char>((i ^ (i >> 11)) & 255);
    }
    http::Request request;
    request.method = "POST";
    request.body = payload;
    auto response = co_await client.request(std::move(request));
    CHECK(response.body.size() == size);
    if (response.body != payload) {
      co_await fail(std::errc::protocol_error);
    }
  }

  // Exercise short chunks on both sides of each hexadecimal width change,
  // then fill the producer buffer repeatedly. The echo has a known length.
  http::Request upload;
  upload.method = "POST";
  std::string sent;
  upload.source = [&, i = std::size_t{}](std::span<std::byte> buffer) mutable -> Task<std::size_t> {
    constexpr std::size_t sizes[] = {1, 15, 16, 255, 256, 4095, 4096};
    if (i == std::size(sizes) + 5) {
      co_return std::size_t{};
    }
    auto n = i < std::size(sizes) ? sizes[i] : buffer.size();
    if (n > buffer.size()) {
      co_await fail(std::errc::message_size);
    }
    auto value = static_cast<unsigned char>(i++);
    std::fill_n(buffer.begin(), n, static_cast<std::byte>(value));
    sent.append(n, static_cast<char>(value));
    co_return n;
  };
  std::size_t consumed = 0;
  upload.sink = [&](std::span<const std::byte> bytes) -> Task<void> {
    if (!consumed) {
      co_await sleep_for(1ms);
    }
    std::string_view data(reinterpret_cast<const char *>(bytes.data()), bytes.size());
    if (data != std::string_view(sent).substr(consumed, bytes.size())) {
      co_await fail(std::errc::protocol_error);
    }
    consumed += bytes.size();
  };
  auto streamed = co_await client.request(std::move(upload));
  CHECK(streamed.body.empty());
  CHECK(consumed == sent.size());
  CHECK(consumed > 65536);

  auto last = co_await client.get("/last");
  CHECK(last.body == "/last");
  co_await client.close();
  auto after = co_await as_result(client.get("/closed"));
  CHECK(!after);
  if (!after) {
    CHECK(after.error() == std::errc::not_connected);
  }
}

static std::string origin(TcpListener &listener, bool secure = false)
{
  return std::string(secure ? "https://" : "http://") + "127.0.0.1:" + std::to_string(listener.local_port());
}

TEST_CASE("HTTP/1.1 and HTTP/2 reuse a connection, transfer binary bodies and negotiate TLS")
{
  auto ctx = Context::create();
  REQUIRE(bool(ctx));
  if (!ctx) {
    return;
  }

  fixture::Certificates files;
  constexpr Version versions[] = {Version::http1, Version::http2};
  constexpr bool transports[] = {false, true};
  for (auto expected : versions) {
    for (bool secure : transports) {
      INFO("version=" << static_cast<int>(expected) << " tls=" << secure);
      auto listener = tcp::listen(*ctx, "127.0.0.1", 0);
      REQUIRE(bool(listener));
      if (!listener) {
        return;
      }
      http::ServerOptions server;
      http::ClientOptions client;
      client.base_url = origin(*listener, secure);
      if (secure) {
        TlsServerOptions cert;
        cert.certificate_file = files.leaf;
        cert.private_key_file = files.private_key;
        cert.alpn.push_back(expected == Version::http2 ? "h2" : "http/1.1");
        auto identity = TlsContext::server(std::move(cert));
        auto trust = TlsContext::client({.ca_file = files.ca, .alpn = {"h2", "http/1.1"}});
        REQUIRE(bool(identity && trust));
        if (!identity || !trust) {
          return;
        }
        server.tls = *identity;
        client.tls = *trust;
      } else if (expected == Version::http2) {
        server.version = expected;
        client.version = expected;
      }
      auto pair = when_all(accept_one(*listener, server), round_trip(client, expected));
      auto result = ctx->run(timeout(5s, std::move(pair)));
      if (!result) {
        FAIL_CHECK(result.error().message());
      }
    }
  }
}

static Task<void> expire_unused(TcpListener &listener, http::ServerOptions options, bool &finished)
{
  auto stream = co_await listener.accept();
  auto served = co_await as_result(http::serve_connection(std::move(stream), echo, std::move(options)));
  finished = true;
  if (!served) {
    FAIL_CHECK(served.error().message());
  }
}

static Task<void> leave_unused(http::ClientOptions options, const bool &finished)
{
  auto client = co_await http::Client::create(std::move(options));
  auto response = co_await client.get("/only");
  CHECK(response.body == "/only");
  while (!finished) {
    co_await sleep_for(5ms);
  }
}

TEST_CASE("An unused TLS connection expires without reporting its cancelled read")
{
  auto ctx = Context::create();
  REQUIRE(bool(ctx));
  if (!ctx) {
    return;
  }
  fixture::Certificates files;
  for (std::string protocol : {"http/1.1", "h2"}) {
    INFO("protocol=" << protocol);
    auto listener = tcp::listen(*ctx, "127.0.0.1", 0);
    auto identity = TlsContext::server(
      {.certificate_file = files.leaf, .private_key_file = files.private_key, .alpn = {protocol}});
    auto trust = TlsContext::client({.ca_file = files.ca, .alpn = {protocol}});
    REQUIRE(bool(listener && identity && trust));
    if (!listener || !identity || !trust) {
      return;
    }
    http::ServerOptions server{.tls = *identity, .idle_timeout = 60ms};
    http::ClientOptions client{.base_url = origin(*listener, true), .tls = *trust};
    bool finished = false;
    auto pair = when_all(expire_unused(*listener, server, finished), leave_unused(client, finished));
    auto result = ctx->run(timeout(5s, std::move(pair)));
    if (!result) {
      FAIL_CHECK(result.error().message());
    }
  }
}

static Task<void> mixed_bodies(http::ClientOptions options)
{
  auto client = co_await http::Client::create(std::move(options));
  // More than one writer pass on HTTP/2. HTTP/1.1 alternates combined
  // messages and separate writes with binary bodies on the same transport.
  std::vector<http::Request> requests(24);
  constexpr std::size_t sizes[] = {0, 1, 16300, 16384, 16385, 257};
  std::vector<std::string> expected;
  for (std::size_t i = 0; i < requests.size(); ++i) {
    auto &request = requests[i];
    request.method = "POST";
    request.body.assign(sizes[i % std::size(sizes)], static_cast<char>(i));
    if (!request.body.empty()) {
      request.body[0] = '\0';
    }
    expected.push_back(request.body);
  }
  auto responses = co_await client.batch(std::move(requests));
  if (responses.size() != expected.size()) {
    co_await fail(std::errc::protocol_error);
  }
  for (std::size_t i = 0; i < responses.size(); ++i) {
    CHECK(responses[i].body == expected[i]);
  }
  auto last = co_await client.get("/last");
  CHECK(last.body == "/last");
  co_await client.close();
}

TEST_CASE("HTTP writes preserve binary messages across grouping limits and connection reuse")
{
  auto ctx = Context::create();
  REQUIRE(bool(ctx));
  if (!ctx) {
    return;
  }
  for (auto version : {Version::http1, Version::http2}) {
    auto listener = tcp::listen(*ctx, "127.0.0.1", 0);
    REQUIRE(bool(listener));
    if (!listener) {
      return;
    }
    http::ServerOptions server;
    http::ClientOptions client;
    client.base_url = origin(*listener);
    client.version = server.version = version;
    client.limits.streams = server.limits.streams = 24;
    auto pair = when_all(accept_one(*listener, server), mixed_bodies(std::move(client)));
    auto result = ctx->run(timeout(5s, std::move(pair)));
    if (!result) {
      FAIL_CHECK(result.error().message());
    }
  }
}

static Task<void> pipeline(u16 port)
{
  auto stream = co_await tcp::connect("127.0.0.1", port);
  constexpr std::string_view wire = "GET /first HTTP/1.1\r\nHost: localhost\r\n\r\n"
                                    "GET /second HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
  co_await stream.write_all(std::as_bytes(std::span(wire)));

  std::string output;
  std::array<std::byte, 512> buffer;
  while (auto size = co_await stream.read(buffer)) {
    if (output.size() > 4096) {
      co_await fail(std::errc::message_size);
    }
    output.append(reinterpret_cast<const char *>(buffer.data()), size);
  }
  CHECK(output.find("/first") < output.find("/second"));
  CHECK(output.ends_with("/second"));
}

TEST_CASE("HTTP/1.1 preserves unread input and responds in order before Connection: close")
{
  auto ctx = Context::create();
  REQUIRE(bool(ctx));
  if (!ctx) {
    return;
  }
  auto listener = tcp::listen(*ctx, "127.0.0.1", 0);
  REQUIRE(bool(listener));
  if (!listener) {
    return;
  }
  auto pair = when_all(accept_one(*listener, {}), pipeline(listener->local_port()));
  CHECK(bool(ctx->run(timeout(3s, std::move(pair)))));
}

static Task<void> negotiate_http1(TcpListener &listener, TlsContext credentials)
{
  auto socket = co_await listener.accept();
  auto tls_stream = co_await tls::server(std::move(socket), std::move(credentials));
  CHECK(tls_stream.negotiated_protocol() == "http/1.1");
  std::array<std::byte, 1> byte;
  auto read = co_await as_result(tls_stream.read(byte));
  if (read) {
    CHECK(*read == 0);
  }
}

static Task<void> require_http2(http::ClientOptions options)
{
  auto client = co_await as_result(http::Client::create(std::move(options)));
  CHECK(!client);
  if (!client) {
    CHECK(client.error() == std::errc::protocol_not_supported);
  }
}

TEST_CASE("Required HTTP/2 rejects an otherwise verified TLS connection negotiating HTTP/1.1")
{
  fixture::Certificates files;
  auto identity = TlsContext::server(
    {.certificate_file = files.leaf, .private_key_file = files.private_key, .alpn = {"http/1.1"}});
  auto trust = TlsContext::client({.ca_file = files.ca, .alpn = {"h2", "http/1.1"}});
  auto ctx = Context::create();
  REQUIRE(bool(ctx && identity && trust));
  if (!ctx || !identity || !trust) {
    return;
  }
  auto listener = tcp::listen(*ctx, "127.0.0.1", 0);
  REQUIRE(bool(listener));
  if (!listener) {
    return;
  }

  http::ClientOptions options;
  options.base_url = origin(*listener, true);
  options.version = Version::http2;
  options.tls = *trust;
  auto pair = when_all(negotiate_http1(*listener, *identity), require_http2(options));
  CHECK(bool(ctx->run(timeout(3s, std::move(pair)))));
}

static Task<void> reply(TcpListener &listener, std::string wire)
{
  auto stream = co_await listener.accept({.no_delay = true});
  std::array<std::byte, 2048> bytes;
  if (!(co_await stream.read(bytes))) {
    co_await fail(std::errc::connection_reset);
  }
  auto data = std::as_bytes(std::span(wire));
  co_await stream.write_all(data.first(9));
  co_await stream.write_all(data.subspan(9));
  auto sent = stream.shutdown_send();
  if (!sent) {
    co_await fail(sent.error());
  }
}

static Task<void> check_reply(std::string url, bool valid)
{
  auto response = co_await as_result(http::get(std::move(url)));
  CHECK(bool(response) == valid);
  if (response) {
    CHECK(response->body == "hello");
    CHECK(response->status == 200);
    CHECK_FALSE(http::header(response->headers, "X-Interim").has_value());
    CHECK_FALSE(http::header(response->headers, "X-Trailer").has_value());
  } else {
    CHECK(response.error() == std::errc::protocol_error);
  }
}

TEST_CASE("HTTP/1.1 chunking, informational replies, truncated bodies and ambiguous framing")
{
  auto ctx = Context::create();
  REQUIRE(bool(ctx));
  if (!ctx) {
    return;
  }

  struct Case {
    const char *wire;
    bool valid;
  };

  constexpr Case cases[] = {
    {"HTTP/1.1 103 Early Hints\r\nX-Interim: yes\r\n\r\nHTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n"
     "2\r\nhe\r\n3\r\nllo\r\n0\r\nX-Trailer: yes\r\n\r\n",
      true},
    {"HTTP/1.1 200 OK\r\nConnection: close\r\n\r\nhello", true},
    {"HTTP/1.1 200 OK\r\nContent-Length: 10\r\n\r\nshort", false},
    {"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nContent-Length: 5\r\n\r\n0\r\n\r\n", false}};
  for (auto [wire, valid] : cases) {
    auto listener = tcp::listen(*ctx, "127.0.0.1", 0);
    REQUIRE(bool(listener));
    if (!listener) {
      return;
    }
    auto pair = when_all(reply(*listener, wire), check_reply(origin(*listener) + "/path?key=1", valid));
    CHECK(bool(ctx->run(timeout(3s, std::move(pair)))));
  }
}

static Task<void> bounded(std::string url)
{
  http::ClientOptions options;
  options.base_url = std::move(url);
  options.limits.body_bytes = 4;
  auto client = co_await http::Client::create(options);
  auto oversized = co_await as_result(client.get("/large"));
  CHECK(!oversized);
  if (!oversized) {
    CHECK(oversized.error() == std::errc::message_size);
  }
  auto again = co_await client.get("/");
  CHECK(again.body == "new");
}

static Task<void> two_replies(TcpListener &listener)
{
  co_await reply(listener, "HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nhello");
  co_await reply(listener, "HTTP/1.1 200 OK\r\nContent-Length: 3\r\n\r\nnew");
}

TEST_CASE("An over-budget reply retires the connection before another request")
{
  auto ctx = Context::create();
  REQUIRE(bool(ctx));
  if (!ctx) {
    return;
  }
  auto listener = tcp::listen(*ctx, "127.0.0.1", 0);
  REQUIRE(bool(listener));
  if (!listener) {
    return;
  }
  auto pair = when_all(two_replies(*listener), bounded(origin(*listener)));
  CHECK(bool(ctx->run(timeout(3s, std::move(pair)))));
}

TEST_CASE("Invalid URLs fail before DNS and cancellation drains pending server reads")
{
  auto ctx = Context::create();
  REQUIRE(bool(ctx));
  if (!ctx) {
    return;
  }
  constexpr const char *invalid[] = {
    "http://name@127.0.0.1/",
    "ftp://host",
    "https://host:0",
    "http://x/%zz",
    "http://host/path#fragment",
    "http://host/\r\n"};
  for (auto url : invalid) {
    auto result = ctx->run(http::get(url));
    CHECK(!result);
    if (!result) {
      CHECK(result.error() == std::errc::invalid_argument);
    }
  }

  constexpr Version versions[] = {Version::http1, Version::http2};
  for (auto version : versions) {
    auto listener = tcp::listen(*ctx, "127.0.0.1", 0);
    REQUIRE(bool(listener));
    if (!listener) {
      return;
    }
    auto stream = ctx->run(tcp::connect("127.0.0.1", listener->local_port()));
    REQUIRE(bool(stream));
    if (!stream) {
      return;
    }
    auto result = ctx->run(timeout(50ms, accept_one(*listener, {.version = version})));
    CHECK(!result);
    if (!result) {
      CHECK(result.error() == std::errc::timed_out);
    }
  }
}
