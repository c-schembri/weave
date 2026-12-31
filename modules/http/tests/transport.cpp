#include <weave/http.hpp>
#include <weave/sync.hpp>
#include <weave/timer.hpp>
#include <doctest/doctest.h>
#include <algorithm>
#include <chrono>
#include <cstring>
#include <random>

using namespace weave;
using namespace std::chrono_literals;

namespace {

constexpr http::Version versions[] = {http::Version::http1, http::Version::http2};
constexpr std::size_t pattern_size = 1024 * 1024 + 37;
constexpr std::size_t credit_prefix = 128 * 1024;

std::byte pattern_byte(std::size_t offset)
{
  return static_cast<std::byte>((offset ^ (offset >> 13)) & 255);
}

struct Test {
  CancelSource stop;
  Channel<int> entered{1};
  Channel<int> release{1};
  http::ClientOptions client;
  http::ServerOptions server;
  std::size_t uploaded = 0;

  Task<http::Response> handle(http::Request &request)
  {
    if (request.target == "/drain") {
      stop.cancel();
      co_await sleep_for(2ms);
    }
    if (request.target == "/slow") {
      co_await entered.send(1);
      co_await release.receive();
    }
    if (request.target == "/cancel") {
      co_await sleep_for(10s);
    }
    if (request.target == "/upload") {
      if (!request.source) {
        co_await fail(std::errc::invalid_argument);
      }
      std::array<std::byte, 1703> buffer;
      while (auto count = co_await request.source(buffer)) {
        if (buffer[0] != std::byte{42}) {
          co_await fail(std::errc::invalid_argument);
        }
        uploaded += count;
      }
    }
    if (request.target == "/pause") {
      http::Response response;
      response.source = [](std::span<std::byte>) -> Task<std::size_t> {
        co_await sleep_for(250ms);
        co_return std::size_t{};
      };
      co_return response;
    }
    if (request.target == "/multipart") {
      auto parts = co_await http::read_multipart(request);
      if (parts.size() != 2 || parts[0].name != "id" || parts[1].filename != "file" ||
        parts[1].data != std::string(130000, 'x')) {
        co_await fail(std::errc::invalid_argument);
      }
      co_return http::text(parts[0].data);
    }
    if (request.target == "/login") {
      http::Response response;
      response.status = 302;
      response.headers = {
        {"location", "/jar/echo"},
        {"Set-Cookie", "a=1; Path=/"},
        {"set-cookie", "b=2; Path=/jar; Max-Age=3600; Expires=Thu, 01 Jan 1970 00:00:00 GMT"},
        {"set-cookie", "old=3; Expires=Thu, 01 Jan 1970 00:00:00 GMT"},
        {"set-cookie", "bad=4; Domain=example.invalid"},
        {"set-cookie", "secure=5; Secure"},
        {"set-cookie", "future=6; Expires=Wed, 21 Oct 2099 07:28:00 GMT"}};
      co_return response;
    }
    if (request.target == "/logout") {
      auto response = http::text("");
      response.headers.push_back({"Set-Cookie", "b=gone; Path=/jar; Max-Age=0"});
      co_return response;
    }
    if (request.target.starts_with("/jar")) {
      co_return http::text(std::string(http::header(request.headers, "cookie").value_or("")));
    }
    if (request.target == "/limit") {
      co_return http::text(std::string(256 * 1024 + 1, 'x'));
    }
    if (request.target == "/credit") {
      http::Response response;
      response.source = [this, sent = std::size_t{}](std::span<std::byte> data) mutable -> Task<std::size_t> {
        // Force a callback boundary, independent of TCP fragmentation.
        if (sent == credit_prefix) {
          co_await release.receive();
        }
        auto end = sent < credit_prefix ? credit_prefix : pattern_size;
        auto count = std::min(data.size(), end - sent);
        std::memset(data.data(), 42, count);
        if (sent < 512 * 1024 && sent + count >= 512 * 1024) {
          co_await entered.send(1);
        }
        sent += count;
        co_return count;
      };
      co_return response;
    }
    if (request.target == "/pattern") {
      http::Response response;
      response.source = [offset = std::size_t{}](std::span<std::byte> data) mutable -> Task<std::size_t> {
        auto count = std::min(data.size(), pattern_size - offset);
        for (std::size_t i = 0; i < count; ++i) {
          data[i] = pattern_byte(offset++);
        }
        co_return count;
      };
      co_return response;
    }
    if (request.target == "/download") {
      http::Response response;
      response.source = producer();
      co_return response;
    }
    if (request.target == "/events") {
      co_return http::events([n = 0]() mutable -> Task<std::optional<http::Event>> {
        if (n++) {
          co_return std::optional<http::Event>{};
        }
        co_return std::optional<http::Event>{{"one\r\ntwo", "tick", "1"}};
      });
    }
    if (request.target == "/old/here") {
      http::Response response;
      response.status = 302;
      response.headers.push_back({"location", "../new?test=1"});
      co_return response;
    }
    if (request.target == "/wrong") {
      http::Response response;
      response.status = 307;
      response.headers.push_back({"location", "//unrelated.invalid/secret"});
      co_return response;
    }
    if (request.target == "/new?test=1") {
      http::Response response;
      response.headers.push_back({"content-encoding", "deflate"});
      response.body = std::string("\x78\x9c\x4b\x49\x4d\xce\x4f\x49\x4d\x01\x00\x0b\x26\x02\xc9", 15);
      co_return response;
    }
    co_return http::text(request.target);
  }

  static http::BodySource producer()
  {
    return [remaining = std::size_t{307203}](std::span<std::byte> buffer) mutable -> Task<std::size_t> {
      auto count = std::min(remaining, buffer.size());
      std::memset(buffer.data(), 42, count);
      remaining -= count;
      co_return count;
    };
  }

  Task<void> slow(http::Client &connection)
  {
    auto first = co_await connection.get("/slow");
    CHECK(first.body == "/slow");
  }

  Task<void> fast(http::Client &connection)
  {
    co_await entered.receive();
    if (client.version == http::Version::http2) {
      auto cancelled = co_await as_result(timeout(50ms, connection.get("/cancel")));
      CHECK(!cancelled);
      if (!cancelled) {
        CHECK(cancelled.error() == std::errc::timed_out);
      }
    }
    auto second = co_await connection.get("/fast");
    CHECK(second.body == "/fast");
    co_await release.send(1);
  }

  Task<void> overlap()
  {
    auto connection = co_await http::Client::create(client);
    co_await when_all(slow(connection), fast(connection));
    auto last = co_await connection.get("/last");
    CHECK(last.body == "/last");
    co_await connection.close();
    stop.cancel();
  }

  Task<void> refill()
  {
    auto connection = co_await http::Client::create(client);
    for (int round = 0; round < 64; ++round) {
      std::vector<http::Request> wave(client.limits.streams);
      auto responses = co_await connection.batch(std::move(wave));
      CHECK(responses.size() == client.limits.streams);
      for (const auto &response : responses) {
        if (response.status != 200 || response.body != "/") {
          co_await fail(std::errc::protocol_error);
        }
      }
    }
    co_await connection.close();
    stop.cancel();
  }

  Task<void> drain()
  {
    auto connection = co_await http::Client::create(client);
    auto last = co_await connection.get("/drain");
    CHECK(last.body == "/drain");
  }

  Task<void> streaming()
  {
    auto connection = co_await http::Client::create(client);
    http::Request upload;
    upload.target = "/upload";
    upload.method = "POST";
    upload.source = producer();
    auto sent = co_await connection.request(std::move(upload));
    CHECK(sent.status == 200);
    CHECK(uploaded == 307203);
    std::size_t bytes = 0;
    auto received = co_await connection.stream("/download", [&](std::span<const std::byte> data) -> Task<void> {
      CHECK(data.front() == std::byte{42});
      bytes += data.size();
      if (bytes == data.size()) {
        co_await sleep_for(2ms);
      }
    });
    CHECK(received.status == 200);
    CHECK(received.body.empty());
    CHECK(bytes == 307203);
    auto events = co_await connection.get("/events");
    CHECK(events.body == "event: tick\nid: 1\ndata: one\ndata: two\n\n");
    co_await connection.close();
    stop.cancel();
  }

  Task<http::ResponseStream> independent_reader()
  {
    auto connection = co_await http::Client::create(client);
    co_return co_await connection.open("/download");
  }

  Task<void> pull()
  {
    auto connection = co_await http::Client::create(client);
    auto stream = co_await connection.open("/download");
    CHECK(stream.response().version == client.version);
    CHECK(stream.response().status == 200);
    CHECK(stream.response().body.empty());
    auto busy = co_await as_result(connection.close());
    CHECK(!busy);
    if (!busy) {
      CHECK(busy.error() == std::errc::operation_in_progress);
    }
    std::array<std::byte, 1237> buffer;
    std::size_t bytes = 0;
    while (auto count = co_await stream.read(buffer)) {
      CHECK(buffer[count - 1] == std::byte{42});
      bytes += count;
    }
    CHECK(bytes == 307203);
    auto eof = co_await stream.read(buffer);
    CHECK(eof == 0);
    {
      auto abandoned = co_await connection.open("/download");
      auto count = co_await abandoned.read(buffer);
      CHECK(count > 0);
    }
    auto paused = co_await connection.open("/pause");
    auto cancelled = co_await as_result(timeout(25ms, paused.read(buffer)));
    CHECK(!cancelled);
    if (!cancelled) {
      CHECK(cancelled.error() == std::errc::timed_out);
    }
    auto last = co_await connection.get("/last");
    CHECK(last.body == "/last");
    co_await connection.close();

    auto retained = co_await independent_reader();
    bytes = 0;
    while (auto count = co_await retained.read(buffer)) {
      bytes += count;
    }
    CHECK(bytes == 307203);
    CHECK(retained.response().status == 200);
    stop.cancel();
  }

  Task<void> oversized_stream()
  {
    auto connection = co_await http::Client::create(client);
    auto oversized = co_await as_result(connection.get("/limit"));
    CHECK(!oversized);
    if (!oversized) {
      CHECK(oversized.error() == std::errc::message_size);
    }
    auto last = co_await connection.get("/last");
    CHECK(last.body == "/last");
    co_await connection.close();
    stop.cancel();
  }

  Task<void> partial_reads()
  {
    auto connection = co_await http::Client::create(client);
    auto stream = co_await connection.open("/pattern");
    std::array<std::byte, 509> buffer;
    std::size_t offset = 0;
    while (auto count = co_await stream.read(buffer)) {
      for (std::size_t i = 0; i < count; ++i) {
        if (buffer[i] != pattern_byte(offset + i)) {
          co_await fail(std::errc::protocol_error);
        }
      }
      if (!offset && client.version == http::Version::http2) {
        // Leave the stream partially consumed while a sibling uses the same connection.
        co_await sleep_for(5ms);
        auto sibling = co_await connection.get("/fast");
        CHECK(sibling.body == "/fast");
      }
      offset += count;
    }
    CHECK(offset == pattern_size);
    offset = 0;
    auto response = co_await connection.stream("/pattern", [&](std::span<const std::byte> bytes) -> Task<void> {
      // Neither the preceding pull nor this sink should trigger bulk reads.
      if (client.version == http::Version::http1) {
        CHECK(bytes.size() <= 16 * 1024);
      }
      if (!offset) {
        co_await sleep_for(2ms);
      }
      for (auto byte : bytes) {
        if (byte != pattern_byte(offset++)) {
          co_await fail(std::errc::protocol_error);
        }
      }
    });
    CHECK(response.body.empty());
    CHECK(offset == pattern_size);
    if (client.version == http::Version::http1) {
      // Buffered reads can still grow the connection's storage. Switch back
      // to a sink on that same connection and check the whole payload.
      auto buffered = co_await connection.get("/limit");
      CHECK(buffered.body == std::string(256 * 1024 + 1, 'x'));
      std::size_t count = 0;
      auto streamed = co_await connection.stream("/limit", [&](std::span<const std::byte> bytes) -> Task<void> {
        std::string_view data(reinterpret_cast<const char *>(bytes.data()), bytes.size());
        if (data != std::string_view(buffered.body).substr(count, data.size())) {
          co_await fail(std::errc::protocol_error);
        }
        count += bytes.size();
      });
      CHECK(streamed.body.empty());
      CHECK(count == buffered.body.size());
    }
    auto last = co_await connection.get("/last");
    CHECK(last.body == "/last");
    co_await connection.close();
    stop.cancel();
  }

  Task<void> sink_credit()
  {
    auto connection = co_await http::Client::create(client);
    for (bool reject : {true, false}) {
      std::size_t consumed = 0;
      auto result = co_await as_result(connection.stream("/credit", [&](std::span<const std::byte> data) -> Task<void> {
        if (consumed == credit_prefix) {
          // The initial window plus the consumed prefix and one staged
          // producer chunk cannot reach 512 KiB without extra credit.
          co_await entered.receive();
          auto sibling = co_await connection.get("/fast");
          CHECK(sibling.body == "/fast");
          if (reject) {
            co_await fail(std::errc::io_error);
          }
        }
        for (auto byte : data) {
          if (byte != std::byte{42}) {
            co_await fail(std::errc::protocol_error);
          }
        }
        consumed += data.size();
        if (consumed == credit_prefix) {
          co_await release.send(1);
        }
      }));
      if (reject) {
        CHECK((!result && result.error() == std::errc::io_error));
      } else {
        CHECK(bool(result));
        CHECK(consumed == pattern_size);
      }
    }
    co_await connection.close();
    stop.cancel();
  }

  Task<void> nested_sinks()
  {
    auto connection = co_await http::Client::create(client);
    std::size_t offset = 0;
    auto outer = co_await connection.stream("/pattern", [&](std::span<const std::byte> held) -> Task<void> {
      if (!offset) {
        // Keep the first span borrowed across multiple window updates and
        // reuse of the sibling's storage on the same HTTP/2 connection.
        for (int i = 0; i < 8; ++i) {
          std::size_t received = 0;
          auto sibling = co_await connection.stream("/download", [&](std::span<const std::byte> bytes) -> Task<void> {
            for (auto byte : bytes) {
              if (byte != std::byte{42}) {
                co_await fail(std::errc::protocol_error);
              }
            }
            received += bytes.size();
          });
          CHECK(sibling.status == 200);
          CHECK(received == 307203);
        }
      }
      for (auto byte : held) {
        if (byte != pattern_byte(offset++)) {
          co_await fail(std::errc::protocol_error);
        }
      }
    });
    CHECK(outer.status == 200);
    CHECK(offset == pattern_size);

    auto rejected = co_await as_result(connection.stream("/pattern", [](std::span<const std::byte>) -> Task<void> {
      co_await fail(std::errc::io_error);
    }));
    CHECK(!rejected);
    if (!rejected) {
      CHECK(rejected.error() == std::errc::io_error);
    }
    auto last = co_await connection.get("/last");
    CHECK(last.body == "/last");
    co_await connection.close();
    stop.cancel();
  }

  Task<void> forms()
  {
    auto connection = co_await http::Client::create(client);
    std::vector<http::Part> fields{{"id", "42"}, {"data", std::string(130000, 'x'), "file"}};
    auto request = http::multipart("/multipart", fields);
    if (!request) {
      co_await fail(request.error());
    }
    auto response = co_await connection.request(std::move(*request));
    CHECK(response.body == "42");
    co_await connection.close();
    stop.cancel();
  }

  Task<void> cookie_jar()
  {
    auto connection = co_await http::Client::create(client);
    auto redirected = co_await connection.get("/login");
    CHECK(redirected.body == "b=2; a=1; future=6");
    auto sibling = co_await connection.get("/jars");
    CHECK(sibling.body == "a=1; future=6");
    http::Headers explicit_fields{{"Cookie", "manual=yes"}};
    auto manual = co_await connection.get("/jar", std::move(explicit_fields));
    CHECK(manual.body == "manual=yes");
    auto logout = co_await connection.open("/logout");
    std::array<std::byte, 2> bytes;
    auto end = co_await logout.read(bytes);
    CHECK(end == 0);
    auto deleted = co_await connection.get("/jar?test");
    CHECK(deleted.body == "a=1; future=6");
    co_await connection.close();

    client.max_cookies = 0;
    auto isolated = co_await http::Client::create(client);
    auto disabled = co_await isolated.get("/login");
    CHECK(disabled.body.empty());
    co_await isolated.close();
    stop.cancel();
  }

  Task<void> redirects()
  {
    auto connection = co_await http::Client::create(client);
    auto response = co_await connection.get("/old/here");
    CHECK(response.body == "decoded");
    CHECK(!http::header(response.headers, "content-encoding"));
    auto blocked = co_await as_result(connection.get("/wrong"));
    CHECK(!blocked);
    if (!blocked) {
      CHECK(blocked.error() == std::errc::permission_denied);
    }
    co_await connection.close();
    stop.cancel();
  }

  void run(http::Version version, Task<void> (Test::*scenario)())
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
    client.version = version;
    client.base_url = "http://127.0.0.1:" + std::to_string(listener->local_port());
    server.version = version;
    server.drain = stop.token();
    auto service = http::serve(
      *listener,
      [&](http::Request &request) {
        return handle(request);
      },
      server);
    auto pair = when_all(std::move(service), (this->*scenario)());
    auto result = ctx->run(timeout(4s, std::move(pair)));
    if (!result) {
      FAIL_CHECK(result.error().message());
    }
  }
};

TEST_CASE("Independent requests overlap on pooled HTTP/1 and multiplexed HTTP/2")
{
  for (auto version : versions) {
    INFO("version=" << static_cast<int>(version));
    Test test;
    test.client.max_connections = version == http::Version::http1 ? 2 : 1;
    test.server.max_connections = test.client.max_connections;
    test.run(version, &Test::overlap);
  }
}

TEST_CASE("Streaming transfers beyond buffered limits preserve backpressure and SSE lines")
{
  for (auto version : versions) {
    INFO("version=" << static_cast<int>(version));
    Test test;
    test.client.limits.body_bytes = 1024;
    test.server.limits.body_bytes = 1024;
    test.server.stream_requests = true;
    test.run(version, &Test::streaming);
  }
}

TEST_CASE("Pull response streams release their slot on EOF, drop and pending cancellation")
{
  for (auto version : versions) {
    INFO("version=" << static_cast<int>(version));
    Test test;
    test.client.limits.body_bytes = 1024;
    test.client.limits.streams = 1;
    test.run(version, &Test::pull);
  }
}

TEST_CASE("HTTP/2 rejects a buffered body one byte over the receive budget without losing the session")
{
  Test test;
  test.client.limits.body_bytes = 256 * 1024;
  test.run(http::Version::http2, &Test::oversized_stream);
}

TEST_CASE("Small pulls across multiple receive windows preserve binary data and sibling progress")
{
  for (auto version : versions) {
    INFO("version=" << static_cast<int>(version));
    Test test;
    test.client.max_connections = test.server.max_connections = 1;
    test.run(version, &Test::partial_reads);
  }
}

TEST_CASE("HTTP/2 returns bulk credit to the next sink after callback failure")
{
  Test test;
  test.client.max_connections = test.server.max_connections = 1;
  test.client.limits.streams = test.server.limits.streams = 2;
  test.client.limits.body_bytes = 512 * 1024;
  test.run(http::Version::http2, &Test::sink_credit);
}

TEST_CASE("HTTP/2 preserves a suspended sink's bytes while a sibling reuses buffers and returns credit")
{
  Test test;
  test.client.max_connections = test.server.max_connections = 1;
  test.client.limits.streams = test.server.limits.streams = 2;
  test.run(http::Version::http2, &Test::nested_sinks);
}

TEST_CASE("Single-origin cookies honor redirects, path boundaries, expiry and explicit overrides")
{
  for (auto version : versions) {
    INFO("version=" << static_cast<int>(version));
    Test test;
    test.client.max_cookies = 3;
    test.client.redirects = 2;
    test.run(version, &Test::cookie_jar);
  }
}

TEST_CASE("Multipart streaming uploads exceed the buffering budget")
{
  for (auto version : versions) {
    INFO("version=" << static_cast<int>(version));
    Test test;
    test.server.stream_requests = true;
    test.server.limits.body_bytes = 1024;
    test.run(version, &Test::forms);
  }
}

TEST_CASE("HTTP/2 can immediately refill the entire advertised stream window")
{
  Test test;
  test.client.limits.streams = test.server.limits.streams = 16;
  test.run(http::Version::http2, &Test::refill);
}

TEST_CASE("Listener drain lets an admitted handler finish its response")
{
  for (auto version : versions) {
    INFO("version=" << static_cast<int>(version));
    Test test;
    test.run(version, &Test::drain);
  }
}

TEST_CASE("Form and query codecs round trip deterministic generated data")
{
  std::mt19937 random(107);
  for (int i = 0; i < 128; ++i) {
    std::string input;
    auto size = random() % 256;
    for (std::size_t j = 0; j < size; ++j) {
      input += static_cast<char>(1 + random() % 255);
    }
    auto encoded = http::form("/", {{"key", input}});
    REQUIRE(bool(encoded));
    if (!encoded) {
      return;
    }
    http::Request decoded;
    decoded.target = "/?" + encoded->body;
    CHECK(decoded.query("key") == input);
  }
}

static Task<void> incomplete_header(TcpListener &listener, http::Version version)
{
  auto stream = co_await listener.accept();
  http::ServerOptions options;
  options.version = version;
  options.header_timeout = 50ms;
  auto serving = http::serve_connection(
    std::move(stream),
    [](http::Request &) -> Task<http::Response> {
      co_return http::text("unexpected");
    },
    options);
  auto result = co_await as_result(std::move(serving));
  CHECK(!result);
  if (!result) {
    CHECK(result.error() == std::errc::timed_out);
  }
}

TEST_CASE("A stalled peer cannot hold a header read indefinitely")
{
  auto ctx = Context::create();
  REQUIRE(bool(ctx));
  if (!ctx) {
    return;
  }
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
    CHECK(bool(ctx->run(timeout(2s, incomplete_header(*listener, version)))));
  }
}

// One accepted connection, with the handler and limits under test, against a scripted peer.
struct Limited {
  http::ServerOptions options{.idle_timeout = 0ms, .header_timeout = 0ms, .body_timeout = 0ms};
  Result<void> served;
  bool finished = false;

  static Task<http::Response> handle(http::Request &request)
  {
    if (request.source) {
      std::array<std::byte, 64> buffer;
      while (co_await request.source(buffer)) {
        continue;
      }
    }
    if (request.target == "/slow") {
      co_await sleep_for(300ms);
    }
    if (request.target == "/quiet") {
      http::Response response;
      response.source = [sent = false](std::span<std::byte> buffer) mutable -> Task<std::size_t> {
        co_await sleep_for(300ms);
        if (std::exchange(sent, true)) {
          co_return std::size_t{};
        }
        buffer[0] = std::byte{'x'};
        co_return std::size_t{1};
      };
      co_return response;
    }
    if (request.target == "/endless") {
      http::Response response;
      response.source = [](std::span<std::byte> buffer) -> Task<std::size_t> {
        std::ranges::fill(buffer, std::byte{'x'});
        co_return buffer.size();
      };
      co_return response;
    }
    co_return http::text(request.target);
  }

  Task<void> serve(TcpListener &listener, std::chrono::milliseconds limit)
  {
    auto stream = co_await listener.accept();
    served = co_await as_result(timeout(limit, http::serve_connection(std::move(stream), handle, options)));
    finished = true;
  }

  // Lets a peer keep its connection open for as long as the server does.
  Task<void> drained() const
  {
    while (!finished) {
      co_await sleep_for(5ms);
    }
  }

  template <class Peer>
  void run(Peer peer, std::chrono::milliseconds limit = 10s)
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
    auto result = ctx->run(timeout(3s, when_all(serve(*listener, limit), peer(listener->local_port()))));
    if (!result) {
      FAIL_CHECK(result.error().message());
    }
  }

  void timed_out() const
  {
    CHECK(!served);
    if (!served) {
      CHECK(served.error() == std::errc::timed_out);
    }
  }

  static Task<http::Client> connect(u16 port, http::Version version)
  {
    http::ClientOptions client;
    client.base_url = "http://127.0.0.1:" + std::to_string(port);
    client.version = version;
    return http::Client::create(std::move(client));
  }

  static Task<void> write(TcpStream &stream, std::string_view text)
  {
    co_await stream.write_all(std::as_bytes(std::span(text)));
  }

  static Task<void> closed(TcpStream &stream)
  {
    std::array<std::byte, 1024> buffer;
    for (;;) {
      auto count = co_await as_result(stream.read(buffer));
      if (!count || !*count) {
        co_return;
      }
    }
  }
};

TEST_CASE("Server connections are bounded by default and clients retire idle connections first")
{
  http::ServerOptions server;
  CHECK(server.idle_timeout > 0ms);
  CHECK(server.header_timeout > 0ms);
  CHECK(server.body_timeout > 0ms);
  http::ClientOptions client;
  CHECK(client.idle_timeout > 0ms);
  CHECK(client.idle_timeout < server.idle_timeout);
}

TEST_CASE("A handler that fails because its upload broke or it was cancelled sends no response")
{
  Limited limited;
  limited.options.stream_requests = true;
  int reported = 0;
  limited.options.on_error = [&](std::error_code) {
    ++reported;
  };

  limited.run([&](u16 port) -> Task<void> {
    auto stream = co_await tcp::connect("127.0.0.1", port);
    co_await Limited::write(stream, "POST / HTTP/1.1\r\nHost: test\r\nContent-Length: 10\r\n\r\nabc");
    co_await unwrap(stream.shutdown_send());
    std::array<std::byte, 64> buffer;
    auto count = co_await as_result(stream.read(buffer));
    CHECK((!count || *count == 0));
  });
  CHECK(!limited.served);
  CHECK(reported == 0);

  Limited stopped;
  stopped.options.on_error = limited.options.on_error;
  stopped.run(
    [&](u16 port) -> Task<void> {
      auto stream = co_await tcp::connect("127.0.0.1", port);
      co_await Limited::write(stream, "GET /slow HTTP/1.1\r\nHost: test\r\n\r\n");
      co_await Limited::closed(stream);
    },
    50ms);
  CHECK(!stopped.served);
  CHECK(reported == 0);
}

TEST_CASE("Idle time excludes slow handlers and quiet response streams")
{
  for (auto version : versions) {
    INFO("version=" << static_cast<int>(version));
    Limited server;
    server.options.version = version;
    server.options.idle_timeout = 100ms;
    server.run([&](u16 port) -> Task<void> {
      auto client = co_await Limited::connect(port, version);
      auto slow = co_await client.get("/slow");
      CHECK(slow.body == "/slow");
      auto quiet = co_await client.get("/quiet");
      CHECK(quiet.body == "x");
      co_await client.close();
    });
    CHECK(bool(server.served));
  }
}

TEST_CASE("An unused keep-alive connection expires without an error")
{
  for (auto version : versions) {
    INFO("version=" << static_cast<int>(version));
    Limited server;
    server.options.version = version;
    server.options.idle_timeout = 60ms;
    server.options.header_timeout = 2s;
    server.run([&](u16 port) -> Task<void> {
      auto client = co_await Limited::connect(port, version);
      auto response = co_await client.get("/first");
      CHECK(response.body == "/first");
      co_await server.drained();
    });
    CHECK(bool(server.served));
  }
}

TEST_CASE("Later headers are timed from their first byte, not from the previous response")
{
  Limited server;
  server.options.header_timeout = 100ms;
  server.run([](u16 port) -> Task<void> {
    auto stream = co_await tcp::connect("127.0.0.1", port);
    std::array<std::byte, 1024> buffer;
    for (int message = 0; message < 2; ++message) {
      co_await Limited::write(stream, "GET / HTTP/1.1\r\nHost: test\r\n\r\n");
      auto count = co_await stream.read(buffer);
      CHECK(count > 0);
      co_await sleep_for(250ms);
    }
    co_await Limited::write(stream, "GET");
    co_await Limited::closed(stream);
  });
  server.timed_out();
}

TEST_CASE("A stalled or trickled upload cannot hold a connection")
{
  for (bool streaming : {false, true}) {
    for (bool idle : {false, true}) {
      INFO("streaming=" << streaming << " idle=" << idle);
      Limited server;
      server.options.stream_requests = streaming;
      if (idle) {
        server.options.idle_timeout = 100ms;
      } else {
        server.options.body_timeout = 100ms;
      }
      server.run([&](u16 port) -> Task<void> {
        auto stream = co_await tcp::connect("127.0.0.1", port);
        co_await Limited::write(stream, "POST / HTTP/1.1\r\nHost: test\r\nContent-Length: 100\r\n\r\n");
        // Progress resets the idle limit but never the body limit.
        for (int part = 0; !idle && part < 20; ++part) {
          if (!co_await as_result(Limited::write(stream, "x"))) {
            break;
          }
          co_await sleep_for(20ms);
        }
        co_await Limited::closed(stream);
      });
      server.timed_out();
    }
  }
}

TEST_CASE("A peer that stops reading cannot hold a response")
{
  for (auto version : versions) {
    INFO("version=" << static_cast<int>(version));
    Limited server;
    server.options.version = version;
    server.options.idle_timeout = 100ms;
    server.run([&](u16 port) -> Task<void> {
      auto client = co_await Limited::connect(port, version);
      auto response = co_await client.open("/endless");
      co_await server.drained();
    });
    server.timed_out();
  }
}

TEST_CASE("Relative GET redirects keep the origin and decompress within bounds")
{
  for (auto version : versions) {
    INFO("version=" << static_cast<int>(version));
    Test test;
    test.client.redirects = 3;
    test.client.decompress = true;
    test.run(version, &Test::redirects);
  }
}

TEST_CASE("Multipart preserves repeated fields and binary bytes across fragmented reads")
{
  std::vector<http::Part> fields{
    {"field", ""},
    {"field", std::string("a\0b", 3), "a=b;c.bin", "application/octet-stream"}};
  auto request = http::multipart("/", fields);
  REQUIRE(bool(request));
  if (!request) {
    return;
  }
  auto &type = request->headers.front().value;
  type = "Multipart/Form-Data; boundary=\"" + type.substr(type.find('=') + 1) + "\"";
  auto check = [](auto &parts) {
    REQUIRE(bool(parts));
    if (!parts) {
      return;
    }
    REQUIRE(parts->size() == 2);
    if (parts->size() != 2) {
      return;
    }
    CHECK(parts->front().name == "field");
    CHECK(parts->front().data.empty());
    CHECK(parts->back().name == "field");
    CHECK(parts->back().data == std::string("a\0b", 3));
    CHECK(parts->back().filename == "a=b;c.bin");
    CHECK(parts->back().content_type == "application/octet-stream");
  };
  auto parsed = http::parse_multipart(*request, {.bytes = request->body.size(), .parts = 2});
  check(parsed);
  for (auto limits :
    {http::MultipartLimits{.bytes = request->body.size() - 1},
      http::MultipartLimits{.header_bytes = 16},
      http::MultipartLimits{.parts = 1}}) {
    auto rejected = http::parse_multipart(*request, limits);
    CHECK(!rejected);
    if (!rejected) {
      CHECK(rejected.error() == std::errc::message_size);
    }
  }
  auto bad = *request;
  bad.body.resize(bad.body.size() - 3);
  CHECK(!http::parse_multipart(bad));
  bad = *request;
  bad.headers.push_back(bad.headers.front());
  CHECK(!http::parse_multipart(bad));
  bad = *request;
  bad.body.insert(bad.body.find("\r\n\r\n"), "; name=\"dup\"");
  CHECK(!http::parse_multipart(bad));
  auto ctx = Context::create();
  REQUIRE(bool(ctx));
  if (!ctx) {
    return;
  }
  auto wire = std::exchange(request->body, {});
  request->source = [&](std::span<std::byte> buffer) -> Task<std::size_t> {
    if (wire.empty()) {
      co_return std::size_t{};
    }
    buffer[0] = static_cast<std::byte>(wire.front());
    wire.erase(0, 1);
    co_return std::size_t{1};
  };
  CHECK(!http::parse_multipart(*request));
  auto streamed = ctx->run(http::read_multipart(*request));
  check(streamed);
}

TEST_CASE("Content builders reject injection and preserve binary fields")
{
  auto form = http::form("/", {{"name", "first last"}, {"tag", "a+b"}});
  REQUIRE(bool(form));
  if (form) {
    CHECK(form->body == "name=first+last&tag=a%2Bb");
  }
  auto upload = http::multipart("/", {{"data", std::string("a\0b", 3), "blob", "application/octet-stream"}});
  REQUIRE(bool(upload));
  if (upload) {
    CHECK(upload->body.contains(std::string("a\0b", 3)));
  }
  CHECK(!http::multipart("/", {{"bad\r\n", ""}}));
  CHECK(!http::cookies({{"sid", "invalid;cookie"}}));
  auto cookie = http::set_cookie("sid", "test");
  REQUIRE(bool(cookie));
  if (cookie) {
    CHECK(cookie->value.contains("Secure"));
  }
  auto file = http::StaticFile::load(__FILE__, "text/plain");
  REQUIRE(bool(file));
  if (!file) {
    return;
  }
  http::Request request;
  request.headers.push_back({"range", "bytes=0-7"});
  auto partial = file->serve(request);
  CHECK(partial.status == 206);
  auto ctx = Context::create();
  REQUIRE(bool(ctx && partial.source));
  if (ctx && partial.source) {
    std::array<std::byte, 32> bytes;
    auto count = ctx->run(partial.source(bytes));
    CHECK(bool(count && *count == 8));
    CHECK(std::memcmp(bytes.data(), "#include", 8) == 0);
  }
  request.headers.front().value = "bytes=-0";
  CHECK(file->serve(request).status == 416);
}

} // namespace

// Accepts one connection at a time, so a client that opens too many is left waiting.
struct Reconnecting {
  http::ServerOptions options{.idle_timeout = 0ms};
  int accepted = 0;
  int ended = 0;

  Task<void> serve(TcpListener &listener, int connections)
  {
    for (int i = 0; i < connections; ++i) {
      auto stream = co_await listener.accept();
      ++accepted;
      static_cast<void>(co_await as_result(http::serve_connection(std::move(stream), Limited::handle, options)));
      ++ended;
    }
  }

  Task<void> lost(int connections) const
  {
    while (ended < connections) {
      co_await sleep_for(5ms);
    }
  }

  template <class Peer>
  void run(http::Version version, int connections, Peer peer)
  {
    INFO("version=" << static_cast<int>(version));
    options.version = version;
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
    http::ClientOptions client;
    client.base_url = "http://127.0.0.1:" + std::to_string(listener->local_port());
    client.version = version;
    auto result = ctx->run(timeout(5s, when_all(serve(*listener, connections), peer(std::move(client)))));
    if (!result) {
      FAIL_CHECK(result.error().message());
    }
    CHECK(accepted == connections);
  }
};

TEST_CASE("A client opens a new connection for the request after a lost one")
{
  for (auto version : versions) {
    Reconnecting server;
    server.options.idle_timeout = 60ms;
    server.run(version, 2, [&](http::ClientOptions options) -> Task<void> {
      options.idle_timeout = 0ms;
      auto client = co_await http::Client::create(std::move(options));
      auto first = co_await client.get("/first");
      CHECK(first.body == "/first");
      co_await server.lost(1);

      // The loss is only noticed by a request. It must fail rather than being sent twice.
      auto failed = co_await as_result(client.get("/failed"));
      CHECK_FALSE(bool(failed));
      auto second = co_await client.get("/second");
      CHECK(second.body == "/second");
      auto third = co_await client.get("/third");
      CHECK(third.body == "/third");
      co_await client.close();
    });
  }
}

TEST_CASE("A request timeout covers the response and leaves the client usable")
{
  for (auto version : versions) {
    // HTTP/1.1 gives up the connection of a request that timed out; HTTP/2 only resets its stream.
    const bool replaced = version == http::Version::http1;
    Reconnecting server;
    server.run(version, replaced ? 3 : 1, [&](http::ClientOptions options) -> Task<void> {
      options.request_timeout = 150ms;
      auto client = co_await http::Client::create(std::move(options));
      auto slow = co_await as_result(client.get("/slow"));
      CHECK((!slow && slow.error() == std::errc::timed_out));
      co_await server.lost(replaced ? 1 : 0);
      auto quiet = co_await as_result(client.get("/quiet"));
      CHECK((!quiet && quiet.error() == std::errc::timed_out));

      co_await server.lost(replaced ? 2 : 0);

      // Only the headers of an opened response are timed.
      auto stream = co_await client.open("/quiet");
      std::array<std::byte, 64> buffer;
      while (co_await stream.read(buffer)) {
        continue;
      }
      auto fast = co_await client.get("/fast");
      CHECK(fast.status == 200);
      co_await client.close();
    });
  }
}

TEST_CASE("A client replaces an idle connection before the next request")
{
  for (auto version : versions) {
    Reconnecting server;
    server.run(version, 2, [&](http::ClientOptions options) -> Task<void> {
      options.idle_timeout = 40ms;
      auto client = co_await http::Client::create(std::move(options));
      auto first = co_await client.get("/first");
      CHECK(first.body == "/first");
      co_await sleep_for(60ms);
      CHECK(server.accepted == 1);
      auto second = co_await client.get("/second");
      CHECK(second.body == "/second");
      co_await client.close();
    });
  }
}

TEST_CASE("HTTP/2 calls share one replacement and leave an active stream alone")
{
  Reconnecting server;
  server.run(http::Version::http2, 2, [&](http::ClientOptions options) -> Task<void> {
    options.idle_timeout = 40ms;
    auto client = co_await http::Client::create(std::move(options));
    {
      // An open stream keeps its connection in use beyond the idle limit.
      auto quiet = co_await client.open("/quiet");
      co_await sleep_for(60ms);
      auto sibling = co_await client.get("/sibling");
      CHECK(sibling.body == "/sibling");
      std::array<std::byte, 8> buffer;
      auto count = co_await quiet.read(buffer);
      CHECK(count == 1);
      auto end = co_await quiet.read(buffer);
      CHECK(end == 0);
      CHECK(server.accepted == 1);
    }
    co_await sleep_for(60ms);

    std::vector<http::Request> requests(8);
    auto responses = co_await client.batch(std::move(requests));
    CHECK(responses.size() == 8);
    for (const auto &response : responses) {
      CHECK(response.status == 200);
    }
    co_await client.close();
  });
}
