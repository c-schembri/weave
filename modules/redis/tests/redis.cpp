#include <weave/redis.hpp>
#include <weave/tls.hpp>
#include <weave/scope.hpp>
#include <weave/channel.hpp>
#include "scenarios.hpp"
#include "tls_certificates.hpp"
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>
#include <chrono>
#include <limits>
#include <future>
#include <thread>
#include "peer.hpp"

using namespace std::chrono_literals;
using weave::redis::ClientError;
using weave::redis::ValueKind;

static weave::Task<void> commands()
{
  auto listener = co_await weave::tcp::listen("127.0.0.1", 0);
  const std::string binary{"a\0\r\nb", 5};
  std::string large_value(20000, 'x');
  large_value[8191] = '\0';
  large_value[16383] = '\r';

  auto server = [&]() -> weave::Task<void> {
    auto stream = co_await listener.accept();
    Peer peer{stream};
    co_await peer.expect({"SET", binary, binary});
    co_await peer.send("+OK\r\n", true);

    co_await peer.expect({"GET", binary});
    co_await peer.send(std::string{"$5\r\n"} + binary + "\r\n", true);

    co_await peer.expect({"GET", "absent"});
    co_await peer.send("$-1\r\n");

    co_await peer.expect({"GET", "empty"});
    co_await peer.send("$0\r\n\r\n");

    co_await peer.expect({"GET", "large"});
    co_await peer.send("$20000\r\n" + large_value + "\r\n");

    co_await peer.expect({"INCR", "counter"});
    co_await peer.send(":+9223372036854775807\r\n");

    co_await peer.expect({"DECR", "counter"});
    co_await peer.send(":-9223372036854775808\r\n");

    co_await peer.expect({"EXEC"});
    co_await peer.send("*5\r\n+OK\r\n*2\r\n:42\r\n-WRONGTYPE nested\r\n*-1\r\n*0\r\n$-1\r\n");

    co_await peer.expect({"GET", "wrongtype"});
    co_await peer.send("-WRONGTYPE expected string\r\n");

    co_await peer.expect({"PING"});
    co_await peer.send("+PONG\r\n");
    co_await peer.eof();
  };

  auto client = [&]() -> weave::Task<void> {
    auto db = co_await weave::redis::connect(
      {.port = listener.local_port(), .plaintext = true, .max_request_bytes = 128, .max_arguments = 4});
    CHECK(db.open());
    std::string key = binary;
    std::string value = binary;
    auto deferred = db.set(key, value);
    key = "changed";
    value = "changed";
    co_await std::move(deferred);
    auto retained = co_await db.get(binary);
    CHECK(retained == binary);
    CHECK_FALSE(co_await db.get("absent"));

    auto empty = co_await db.get("empty");
    CHECK((empty && empty->empty()));
    CHECK(co_await db.get("large") == large_value);

    auto maximum = co_await db.execute({"INCR", "counter"});
    CHECK(maximum.kind == ValueKind::integer);
    CHECK(maximum.integer == (std::numeric_limits<weave::i64>::max)());

    auto minimum = co_await db.execute({"DECR", "counter"});
    CHECK(minimum.integer == (std::numeric_limits<weave::i64>::min)());

    auto array = co_await db.execute({"EXEC"});
    REQUIRE(array.elements.size() == 5);
    if (array.elements.size() != 5) {
      co_return;
    }
    CHECK(array.elements[0].text == "OK");
    REQUIRE(array.elements[1].elements.size() == 2);
    if (array.elements[1].elements.size() != 2) {
      co_return;
    }
    CHECK(array.elements[1].elements[0].integer == 42);
    CHECK(array.elements[1].elements[1].kind == ValueKind::error);
    CHECK(array.elements[1].elements[1].text == "WRONGTYPE nested");
    CHECK(array.elements[2].kind == ValueKind::null_array);
    CHECK(array.elements[3].kind == ValueKind::array);
    CHECK(array.elements[3].elements.empty());
    CHECK(array.elements[4].kind == ValueKind::null_bulk);

    auto failed = co_await weave::as_result(db.get("wrongtype"));
    CHECK_FALSE(failed);
    if (!failed) {
      CHECK(failed.error() == ClientError::server_error);
    }
    CHECK(db.open());
    auto diagnostic = db.last_failure();
    REQUIRE((diagnostic && *diagnostic));
    if (diagnostic && *diagnostic) {
      CHECK((**diagnostic).code == "WRONGTYPE");
      CHECK((**diagnostic).message == "WRONGTYPE expected string");
    }

    const std::array blocked{
      "auth",
      "hElLo",
      "CLIENT",
      "SUBSCRIBE",
      "PSUBSCRIBE",
      "SSUBSCRIBE",
      "UNSUBSCRIBE",
      "PUNSUBSCRIBE",
      "SUNSUBSCRIBE",
      "MONITOR",
      "SYNC",
      "PSYNC",
      "REPLCONF",
      "SHUTDOWN",
      "QUIT"};
    for (auto name : blocked) {
      auto rejected = co_await weave::as_result(db.execute({name}));
      CHECK_FALSE(rejected);
      if (!rejected) {
        CHECK(rejected.error() == ClientError::unsupported);
      }
      CHECK(db.open());
    }

    auto invalid = co_await weave::as_result(db.execute({}));
    CHECK_FALSE(invalid);
    if (!invalid) {
      CHECK(invalid.error() == ClientError::invalid_command);
    }

    auto large = co_await weave::as_result(db.set("key", std::string(129, 'x')));
    CHECK_FALSE(large);
    if (!large) {
      CHECK(large.error() == ClientError::resource_limit);
    }

    auto many = co_await weave::as_result(db.execute({"MGET", "a", "b", "c", "d"}));
    CHECK_FALSE(many);
    if (!many) {
      CHECK(many.error() == ClientError::resource_limit);
    }
    CHECK(db.open());

    co_await db.ping();
    auto cleared = db.last_failure();
    CHECK((cleared && !*cleared));
    co_await db.disconnect();
    co_await db.disconnect();
    CHECK_FALSE(db.open());
    CHECK(retained == binary);

    auto closed = co_await weave::as_result(db.ping());
    CHECK_FALSE(closed);
    if (!closed) {
      CHECK(closed.error() == ClientError::closed);
    }
  };

  co_await weave::when_all(server(), client());
}

TEST_CASE("Redis binary-safe owning commands, RESP2 values, errors and reuse")
{
  run(commands());
}

static weave::Task<void> failed_reply(std::string reply, std::error_code expected, bool typed = false)
{
  auto listener = co_await weave::tcp::listen("127.0.0.1", 0);

  auto server = [&]() -> weave::Task<void> {
    auto stream = co_await listener.accept();
    Peer peer{stream};
    co_await peer.expect({"PING"});
    co_await peer.send(reply);
  };

  auto client = [&]() -> weave::Task<void> {
    auto db = co_await weave::redis::connect(
      {.port = listener.local_port(),
        .plaintext = true,
        .max_response_bytes = 64,
        .max_values = 8,
        .max_depth = 3,
        .max_line_bytes = 32});
    if (typed) {
      auto result = co_await weave::as_result(db.ping());
      CHECK_FALSE(result);
      if (!result) {
        CHECK(result.error() == expected);
      }
    } else {
      auto result = co_await weave::as_result(db.execute({"PING"}));
      CHECK_FALSE(result);
      if (!result) {
        CHECK(result.error() == expected);
      }
    }
    CHECK_FALSE(db.open());
    co_await db.disconnect();
  };

  co_await weave::when_all(server(), client());
}

TEST_CASE("Redis rejects malformed, truncated, oversized and over-nested responses")
{
  const std::array malformed{
    "\r\n",
    "+OK\n",
    "+OK\rx",
    ":9223372036854775808\r\n",
    ":-9223372036854775809\r\n",
    ":+-1\r\n",
    ":\r\n",
    "$-2\r\n",
    "*-3\r\n",
    "$+3\r\n",
    "*+1\r\n",
    "$3\r\nabcxx",
    "_\r\n",
    "+OK\r\n+unsolicited\r\n"};
  for (auto reply : malformed) {
    CAPTURE(reply);
    run(failed_reply(reply, weave::redis::make_error_code(ClientError::protocol)));
  }
  const std::array bounded{
    "$1000000\r\n",
    "*1000000\r\n",
    "*1\r\n*1\r\n*1\r\n*1\r\n:0\r\n",
    "*4\r\n*2\r\n:1\r\n:2\r\n*2\r\n:3\r\n:4\r\n:5\r\n:6\r\n",
    "+123456789012345678901234567890123\r\n",
    "$60\r\n"};
  for (auto reply : bounded) {
    CAPTURE(reply);
    run(failed_reply(reply, weave::redis::make_error_code(ClientError::resource_limit)));
  }
  const std::array truncated{"", "+OK\r", "$3\r\nab", "*2\r\n:1\r\n"};
  for (auto reply : truncated) {
    CAPTURE(reply);
    run(failed_reply(reply, std::make_error_code(std::errc::connection_reset)));
  }
  run(failed_reply("$4\r\nPONG\r\n", weave::redis::make_error_code(ClientError::protocol), true));
}

static weave::Task<void> cancelled(weave::Context &ctx, bool before_start)
{
  auto listener = co_await weave::tcp::listen("127.0.0.1", 0);
  weave::Channel<int> ready{1};

  auto server = [&]() -> weave::Task<void> {
    auto stream = co_await listener.accept();
    Peer peer{stream};
    co_await peer.expect({"PING"});
    if (before_start) {
      co_await peer.send("+PONG\r\n");
    } else {
      co_await ready.send(1);
    }
    co_await peer.eof();
  };

  auto client = [&]() -> weave::Task<void> {
    auto db = co_await weave::redis::connect({.port = listener.local_port(), .plaintext = true});
    auto deferred = db.ping();
    const auto submitted = ctx.metrics().submitted;

    auto body = [&](weave::TaskScope &children) -> weave::Task<void> {
      if (before_start) {
        children.cancel();
      }
      auto job = children.spawn(std::move(deferred));
      REQUIRE(job);
      if (!job) {
        co_return;
      }
      if (!before_start) {
        co_await ready.receive();
        auto busy = co_await weave::as_result(db.ping());
        CHECK_FALSE(busy);
        if (!busy) {
          CHECK(busy.error() == ClientError::busy);
        }
        auto close = db.close();
        CHECK_FALSE(close);
        if (!close) {
          CHECK(close.error() == ClientError::busy);
        }
        auto diagnostic = db.last_failure();
        CHECK_FALSE(diagnostic);
        auto push = db.take_push();
        CHECK_FALSE(push);
        if (!push) {
          CHECK(push.error() == ClientError::busy);
        }
        children.cancel();
      }
      static_cast<void>(co_await weave::as_result(children.join()));
    };

    auto result = co_await weave::as_result(weave::scope(body));
    CHECK_FALSE(result);
    if (!result) {
      CHECK(result.error() == std::errc::operation_canceled);
    }
    if (before_start) {
      CHECK(ctx.metrics().submitted == submitted);
      CHECK(db.open());
      co_await db.ping();
    } else {
      CHECK_FALSE(db.open());
    }
    co_await db.disconnect();
  };

  co_await weave::when_all(server(), client());
}

TEST_CASE("Redis cancellation preserves an unstarted session or retires and drains admitted work")
{
  const std::array cases{false, true};
  for (bool before_start : cases) {
    auto ctx = weave::Context::create();
    REQUIRE(ctx);
    if (!ctx) {
      return;
    }
    CHECK(ctx->run(weave::timeout(10s, cancelled(*ctx, before_start))));
    CHECK(ctx->metrics().submitted == ctx->metrics().completed);
  }
}

static weave::Task<void> closed_deferred()
{
  auto listener = co_await weave::tcp::listen("127.0.0.1", 0);

  auto server = [&]() -> weave::Task<void> {
    auto stream = co_await listener.accept();
    Peer peer{stream};
    co_await peer.eof();
  };

  auto client = [&]() -> weave::Task<void> {
    auto db = co_await weave::redis::connect({.port = listener.local_port(), .plaintext = true});
    {
      auto dropped = db.set("not sent", "not sent");
    }
    auto deferred = db.get("not sent");
    CHECK(db.close());

    auto result = co_await weave::as_result(std::move(deferred));
    CHECK_FALSE(result);
    if (!result) {
      CHECK(result.error() == ClientError::closed);
    }
    CHECK(db.close());
  };

  co_await weave::when_all(server(), client());
}

TEST_CASE("Redis dropped and closed deferred commands retain safe session ownership")
{
  run(closed_deferred());
}

static weave::Task<void> pending_write(weave::Context &ctx)
{
  auto listener = co_await weave::tcp::listen("127.0.0.1", 0);
  weave::Channel<int> ready{1};
  weave::Channel<int> release{1};

  auto server = [&]() -> weave::Task<void> {
    auto stream = co_await listener.accept();
    co_await ready.send(1);
    co_await release.receive();
    std::array<std::byte, 16384> discard{};
    for (;;) {
      auto read = co_await weave::as_result(stream.read(discard));
      if (!read || *read == 0) {
        break;
      }
    }
  };

  auto client = [&]() -> weave::Task<void> {
    auto db = co_await weave::redis::connect({.port = listener.local_port(), .plaintext = true});
    co_await ready.receive();
    bool pending = false;

    auto body = [&](weave::TaskScope &children) -> weave::Task<void> {
      auto job = children.spawn(db.set("large", std::string(8 * 1024 * 1024, 'x')));
      REQUIRE(job);
      if (!job) {
        co_return;
      }
      for (std::size_t turn = 0; turn < 10000 && !job->ready(); ++turn) {
        const auto metrics = ctx.metrics();
        if (metrics.submitted == metrics.completed + 2) {
          pending = true;
          break;
        }
        co_await ctx.yield();
      }
      CHECK(pending);
      children.cancel();
      auto joined = co_await weave::as_result(children.join());
      CHECK_FALSE(joined);
      if (!joined) {
        CHECK(joined.error() == std::errc::operation_canceled);
      }
      CHECK_FALSE(db.open());
      CHECK(ctx.metrics().submitted == ctx.metrics().completed);
    };

    auto result = co_await weave::as_result(weave::scope(body));
    CHECK_FALSE(result);
    co_await release.send(1);
  };

  co_await weave::when_all(server(), client());
}

TEST_CASE("Redis cancellation drains a pending native write before releasing encoded command storage")
{
  auto ctx = weave::Context::create();
  REQUIRE(ctx);
  if (!ctx) {
    return;
  }
  CHECK(ctx->run(weave::timeout(10s, pending_write(*ctx))));
  CHECK(ctx->metrics().submitted == ctx->metrics().completed);
}

static weave::Task<void> setup_timeout()
{
  auto listener = co_await weave::tcp::listen("127.0.0.1", 0);

  auto server = [&]() -> weave::Task<void> {
    auto stream = co_await listener.accept();
    std::array<std::byte, 4096> discard{};
    for (;;) {
      auto read = co_await weave::as_result(stream.read(discard));
      if (!read || *read == 0) {
        break;
      }
    }
  };

  auto client = [&]() -> weave::Task<void> {
    auto result = co_await weave::as_result(
      weave::redis::connect({.port = listener.local_port(), .connect_timeout = 50ms}));
    CHECK_FALSE(result);
    if (!result) {
      CHECK(result.error() == std::errc::timed_out);
    }
  };

  co_await weave::when_all(server(), client());
}

TEST_CASE("Redis setup deadline cancels and drains a stalled TLS handshake without plaintext fallback")
{
  run(setup_timeout());
}

static weave::Task<void> authenticated(
  const weave::TlsContext &server_tls,
  const weave::TlsContext &client_tls,
  std::string user,
  std::string password,
  bool reject = false)
{
  auto listener = co_await weave::tcp::listen("127.0.0.1", 0);

  auto server = [&]() -> weave::Task<void> {
    auto socket = co_await listener.accept();
    auto stream = co_await weave::tls::server(std::move(socket), server_tls);
    Peer peer{stream};
    if (user.empty()) {
      co_await peer.expect({"AUTH", password});
    } else {
      co_await peer.expect({"AUTH", user, password});
    }
    if (reject) {
      co_await peer.send("-WRONGPASS invalid credentials\r\n");
      co_await peer.eof();
      co_return;
    }
    co_await peer.send("+OK\r\n", true);

    co_await peer.expect({"SELECT", "2"});
    co_await peer.send("+OK\r\n");

    co_await peer.expect({"PING"});
    co_await peer.send("+PONG\r\n", true);
    co_await peer.eof();
  };

  auto client = [&]() -> weave::Task<void> {
    auto task = weave::redis::connect(
      {.port = listener.local_port(),
        .user = user,
        .password = weave::redis::Password{password},
        .database = 2,
        .tls = client_tls});
    auto result = co_await weave::as_result(std::move(task));
    if (reject) {
      CHECK_FALSE(result);
      if (!result) {
        CHECK(result.error() == ClientError::server_error);
      }
      co_return;
    }
    REQUIRE(result);
    if (!result) {
      co_return;
    }
    co_await result->ping();
    co_await result->disconnect();
    CHECK_FALSE(result->open());
  };

  co_await weave::when_all(server(), client());
}

static weave::Task<void> untrusted(const weave::TlsContext &server_tls, const weave::TlsContext &client_tls)
{
  auto listener = co_await weave::tcp::listen("127.0.0.1", 0);

  auto server = [&]() -> weave::Task<void> {
    auto socket = co_await listener.accept();
    auto stream = co_await weave::as_result(weave::tls::server(std::move(socket), server_tls));
    if (stream) {
      std::byte byte{};
      auto read = co_await weave::as_result(stream->read(std::span{&byte, 1}));
      CHECK((!read || *read == 0));
    }
  };

  auto client = [&]() -> weave::Task<void> {
    auto result = co_await weave::as_result(
      weave::redis::connect({.port = listener.local_port(), .password = "must-not-send", .tls = client_tls}));
    CHECK_FALSE(result);
    if (!result) {
      CHECK(result.error() == weave::TlsError::certificate_verification);
    }
  };

  co_await weave::when_all(server(), client());
}

TEST_CASE("Redis verified TLS, binary-safe AUTH, ACL users, SELECT and authentication failure")
{
  fixture::Certificates certificates;
  auto server = weave::TlsContext::server(
    {.certificate_file = certificates.leaf, .private_key_file = certificates.private_key});
  auto client = weave::TlsContext::client({.ca_file = certificates.ca});
  auto other = weave::TlsContext::client({.ca_file = certificates.untrusted});
  REQUIRE((server && client && other));
  if (!server || !client || !other) {
    return;
  }
  run(authenticated(*server, *client, "", "password"));
  run(authenticated(*server, *client, "app", std::string{"p\0ass", 5}));
  run(authenticated(*server, *client, "app", ""));
  run(authenticated(*server, *client, "app", "wrong", true));
  run(untrusted(*server, *other));
}

TEST_CASE("Redis connection URLs choose TLS by scheme and reject anything unclear")
{
  using weave::redis::Options;
  auto secure = Options::parse("rediss://app:p%40ss@cache.example:6380/5?protocol=3");
  REQUIRE(secure);
  if (secure) {
    CHECK(secure->host == "cache.example");
    CHECK(secure->port == 6380);
    CHECK(secure->user == "app");
    CHECK(secure->database == 5);
    CHECK(secure->protocol == weave::redis::Protocol::resp3);
    CHECK_FALSE(secure->plaintext);
  }
  auto local = Options::parse("redis://localhost");
  REQUIRE(local);
  if (local) {
    CHECK(local->port == 6379);
    CHECK(local->database == 0);
    CHECK(local->plaintext);
  }

  const char *invalid[] = {
    "",
    "localhost",
    "http://localhost",
    "redis://",
    "redis://localhost/x",
    "redis://localhost/-1",
    "redis://localhost/4294967296",
    "redis://localhost?protocol=4",
    "redis://localhost?db=1"};
  for (const auto *text : invalid) {
    CAPTURE(text);
    auto parsed = Options::parse(text);
    CHECK((!parsed && parsed.error() == ClientError::invalid_options));
  }

  auto ctx = weave::Context::create();
  REQUIRE(ctx);
  if (!ctx) {
    return;
  }
  const char *missing = nullptr;
  auto unset = ctx->run(weave::redis::connect(missing));
  CHECK((!unset && unset.error() == ClientError::invalid_options));
  auto exposed = ctx->run(weave::redis::connect("redis://:secret@localhost"));
  CHECK((!exposed && exposed.error() == ClientError::tls_required));
  CHECK_FALSE(weave::redis::BlockingConnection::connect(missing));
}

TEST_CASE("Redis rejects invalid options and plaintext credentials before opening a transport")
{
  auto ctx = weave::Context::create();
  REQUIRE(ctx);
  if (!ctx) {
    return;
  }
  std::vector<weave::redis::Options> invalid;
  invalid.push_back({.host = ""});
  invalid.push_back({.port = 0});
  invalid.push_back({.user = "without-password"});
  invalid.push_back({.connect_timeout = 0ms});
  invalid.push_back({.max_request_bytes = 0});
  invalid.push_back({.max_response_bytes = 0});
  invalid.push_back({.max_arguments = 0});
  invalid.push_back({.max_values = 0});
  invalid.push_back({.max_depth = 129});
  invalid.push_back({.max_line_bytes = 0});
  for (auto &options : invalid) {
    auto result = ctx->run(weave::redis::connect(std::move(options)));
    CHECK_FALSE(result);
    if (!result) {
      CHECK(result.error() == ClientError::invalid_options);
    }
  }
  auto plaintext = ctx->run(weave::redis::connect({.password = "secret", .plaintext = true}));
  CHECK_FALSE(plaintext);
  if (!plaintext) {
    CHECK(plaintext.error() == ClientError::tls_required);
  }
  auto weak_tls = weave::TlsContext::client({.verification = weave::TlsVerification::none});
  REQUIRE(weak_tls);
  if (weak_tls) {
    auto result = ctx->run(weave::redis::connect({.tls = *weak_tls}));
    CHECK_FALSE(result);
    if (!result) {
      CHECK(result.error() == ClientError::tls_required);
    }
  }
  CHECK(ctx->metrics().submitted == 0);
}

static weave::Task<void> resp3_session()
{
  auto listener = co_await weave::tcp::listen("127.0.0.1", 0);
  weave::Channel<int> ready{1};

  auto server = [&]() -> weave::Task<void> {
    auto stream = co_await listener.accept();
    Peer peer{stream};
    co_await peer.expect({"HELLO", "3"});
    co_await peer.send("%1\r\n+proto\r\n:3\r\n", true);

    co_await peer.expect({"ECHO", "fixture"});
    co_await peer.send(">2\r\n+notice\r\n:1\r\n|1\r\n+ttl\r\n:9\r\n+OK\r\n|0\r\n>2\r\n+notice\r\n:2\r\n");
    co_await ready.receive();
    co_await peer.send(">2\r\n+notice\r\n:3\r\n", true);

    co_await peer.expect({"GET", "absent"});
    co_await peer.send("_\r\n");

    co_await peer.expect({"GET", "wrongtype"});
    co_await peer.send("!13\r\nWRONGTYPE bad\r\n");

    co_await peer.expect({"PING"});
    co_await peer.send("+PONG\r\n");
    co_await peer.eof();
  };

  auto client = [&]() -> weave::Task<void> {
    auto db = co_await weave::redis::connect(
      {.port = listener.local_port(),
        .plaintext = true,
        .protocol = weave::redis::Protocol::resp3,
        .max_pending_pushes = 2,
        .max_pending_push_bytes = 1024});
    auto reply = co_await db.execute({"ECHO", "fixture"});
    CHECK(reply.text == "OK");
    REQUIRE(reply.attributes.size() == 2);
    if (reply.attributes.size() == 2) {
      CHECK(reply.attributes[1].integer == 9);
    }
    auto first = db.take_push();
    REQUIRE((first && *first));
    if (first && *first) {
      REQUIRE((**first).elements.size() == 2);
      if ((**first).elements.size() == 2) {
        CHECK((**first).elements[1].integer == 1);
      }
    }

    auto second = co_await db.next_push();
    REQUIRE(second.elements.size() == 2);
    if (second.elements.size() == 2) {
      CHECK(second.elements[1].integer == 2);
    }
    auto empty = db.take_push();
    CHECK((empty && !*empty));
    co_await ready.send(1);
    auto third = co_await db.next_push();
    REQUIRE(third.elements.size() == 2);
    if (third.elements.size() == 2) {
      CHECK(third.elements[1].integer == 3);
    }
    CHECK_FALSE(co_await db.get("absent"));

    auto failed = co_await weave::as_result(db.get("wrongtype"));
    CHECK_FALSE(failed);
    if (!failed) {
      CHECK(failed.error() == ClientError::server_error);
    }
    auto failure = db.last_failure();
    REQUIRE((failure && *failure));
    if (failure && *failure) {
      CHECK((**failure).code == "WRONGTYPE");
    }
    CHECK(db.open());
    co_await db.ping();
    co_await db.disconnect();
  };

  co_await weave::when_all(server(), client());
}

TEST_CASE("Redis HELLO 3 negotiates RESP3 and separates bounded pushes from attributed replies")
{
  run(resp3_session());
}

static weave::Task<void> hello_failure(std::string response, ClientError expected)
{
  auto listener = co_await weave::tcp::listen("127.0.0.1", 0);

  auto server = [&]() -> weave::Task<void> {
    auto stream = co_await listener.accept();
    Peer peer{stream};
    co_await peer.expect({"HELLO", "3"});
    co_await peer.send(response);
    co_await peer.eof();
  };

  auto client = [&]() -> weave::Task<void> {
    auto result = co_await weave::as_result(
      weave::redis::connect(
        {.port = listener.local_port(), .plaintext = true, .protocol = weave::redis::Protocol::resp3}));
    CHECK_FALSE(result);
    if (!result) {
      CHECK(result.error() == expected);
    }
  };

  co_await weave::when_all(server(), client());
}

TEST_CASE("Redis RESP3 never falls back after HELLO failure or malformed negotiation")
{
  const std::array malformed{"+OK\r\n", "%0\r\n", "%1\r\n+proto\r\n:2\r\n", "%2\r\n+proto\r\n:3\r\n+proto\r\n:3\r\n"};
  for (auto response : malformed) {
    run(hello_failure(response, ClientError::protocol));
  }
  run(hello_failure("-NOPROTO unavailable\r\n", ClientError::server_error));
}

static weave::Task<void> push_limit(bool bytes)
{
  auto listener = co_await weave::tcp::listen("127.0.0.1", 0);

  auto server = [&]() -> weave::Task<void> {
    auto stream = co_await listener.accept();
    Peer peer{stream};
    co_await peer.expect({"HELLO", "3"});
    co_await peer.send("%1\r\n+proto\r\n:3\r\n");

    co_await peer.expect({"PING"});
    co_await peer.send(">1\r\n+notice\r\n+PONG\r\n");
    if (!bytes) {
      co_await peer.expect({"PING"});
      co_await peer.send(">1\r\n+notice\r\n+PONG\r\n");
    }
    co_await peer.eof();
  };

  auto client = [&]() -> weave::Task<void> {
    auto db = co_await weave::redis::connect(
      {.port = listener.local_port(),
        .plaintext = true,
        .protocol = weave::redis::Protocol::resp3,
        .max_pending_pushes = 1,
        .max_pending_push_bytes = bytes ? std::size_t{1} : std::size_t{1024}});
    if (!bytes) {
      co_await db.ping();
    }
    auto result = co_await weave::as_result(db.ping());
    CHECK_FALSE(result);
    if (!result) {
      CHECK(result.error() == ClientError::resource_limit);
    }
    CHECK_FALSE(db.open());
  };

  co_await weave::when_all(server(), client());
}

TEST_CASE("Redis push queues enforce retained count and byte limits across exchanges")
{
  run(push_limit(false));
  run(push_limit(true));
}

static weave::Task<void> pipeline_session()
{
  auto listener = co_await weave::tcp::listen("127.0.0.1", 0);

  auto server = [&]() -> weave::Task<void> {
    auto stream = co_await listener.accept();
    Peer peer{stream};
    // Withhold every reply until the full request window arrives.
    co_await peer.expect({"SET", "key", "value"});
    co_await peer.expect({"GET", "wrongtype"});
    co_await peer.expect({"INCR", "counter"});
    co_await peer.send("+OK\r\n-WRONGTYPE fixture\r\n:2\r\n");

    co_await peer.expect({"PING"});
    co_await peer.send("+PONG\r\n");
    co_await peer.eof();
  };

  auto client = [&]() -> weave::Task<void> {
    auto db = co_await weave::redis::connect(
      {.port = listener.local_port(), .plaintext = true, .max_request_bytes = 128, .max_batch_commands = 3});
    auto empty = co_await db.pipeline({});
    CHECK(empty.empty());
    std::vector<weave::redis::Command> commands{{"SET", "key", "value"}, {"GET", "wrongtype"}, {"INCR", "counter"}};
    auto results = co_await db.pipeline(std::move(commands));
    REQUIRE(results.size() == 3);
    if (results.size() != 3) {
      co_return;
    }
    CHECK(results[0].text == "OK");
    CHECK(results[1].kind == ValueKind::error);
    CHECK(results[2].integer == 2);
    std::vector<weave::redis::Command> invalid_commands{{"PING"}, {"SUBSCRIBE", "bad"}};
    auto invalid = co_await weave::as_result(db.pipeline(std::move(invalid_commands)));
    CHECK_FALSE(invalid);
    if (!invalid) {
      CHECK(invalid.error() == ClientError::unsupported);
    }
    std::vector<weave::redis::Command> excess_commands{{"PING"}, {"PING"}, {"PING"}, {"PING"}};
    auto too_many = co_await weave::as_result(db.pipeline(std::move(excess_commands)));
    CHECK_FALSE(too_many);
    std::vector<weave::redis::Command> oversized_commands{
      {"ECHO", std::string(100, 'x')},
      {"ECHO", std::string(100, 'y')}};
    auto too_large = co_await weave::as_result(db.pipeline(std::move(oversized_commands)));
    CHECK_FALSE(too_large);
    CHECK(db.open());
    co_await db.ping();
    co_await db.disconnect();
    CHECK(results[2].integer == 2);
  };

  co_await weave::when_all(server(), client());
}

TEST_CASE("Redis pipelines own and correlate every reply, retain server errors and preflight the complete window")
{
  run(pipeline_session());
}

static weave::Task<void> transaction_session(int mode)
{
  auto listener = co_await weave::tcp::listen("127.0.0.1", 0);

  auto server = [&]() -> weave::Task<void> {
    auto stream = co_await listener.accept();
    Peer peer{stream};
    co_await peer.expect({"MULTI"});
    co_await peer.send(mode == 2 ? "-ERR already in MULTI\r\n" : "+OK\r\n");
    if (mode != 2) {
      co_await peer.expect({"INCR", "counter"});
      co_await peer.expect({"GET", "key"});
      co_await peer.expect({"EXEC"});
      if (mode == 1) {
        co_await peer.send("-ERR queue failure\r\n+QUEUED\r\n-EXECABORT discarded\r\n");
      } else {
        co_await peer.send("+QUEUED\r\n+QUEUED\r\n*2\r\n:42\r\n-WRONGTYPE execution failure\r\n");
      }
    }
    co_await peer.expect({"PING"});
    co_await peer.send("+PONG\r\n");
    co_await peer.eof();
  };

  auto client = [&]() -> weave::Task<void> {
    auto db = co_await weave::redis::connect({.port = listener.local_port(), .plaintext = true});
    std::vector<weave::redis::Command> invalid_commands{{"PING"}, {"MULTI"}};
    auto invalid = co_await weave::as_result(db.transaction(std::move(invalid_commands)));
    CHECK_FALSE(invalid);
    if (!invalid) {
      CHECK(invalid.error() == ClientError::invalid_command);
    }
    std::vector<weave::redis::Command> commands{{"INCR", "counter"}, {"GET", "key"}};
    auto result = co_await weave::as_result(db.transaction(std::move(commands)));
    if (mode != 0) {
      CHECK_FALSE(result);
      if (!result) {
        CHECK(result.error() == ClientError::server_error);
      }
    } else {
      REQUIRE(result);
      if (!result) {
        co_return;
      }
      REQUIRE(result->elements.size() == 2);
      if (result->elements.size() == 2) {
        CHECK(result->elements[0].integer == 42);
        CHECK(result->elements[1].kind == ValueKind::error);
      }
    }
    CHECK(db.open());
    co_await db.ping();
    co_await db.disconnect();
  };

  co_await weave::when_all(server(), client());
}

TEST_CASE(
  "Redis MULTI EXEC handles nested execution errors, drains queue aborts and never sends a body after failed MULTI")
{
  const std::array modes{0, 1, 2};
  for (auto mode : modes) {
    run(transaction_session(mode));
  }
}

static weave::Task<void> duplex_pipeline()
{
  auto listener = co_await weave::tcp::listen("127.0.0.1", 0);
  const std::string payload(6 * 1024 * 1024, 'x');

  auto server = [&]() -> weave::Task<void> {
    auto stream = co_await listener.accept();
    Peer peer{stream};
    for (int index = 0; index < 2; ++index) {
      co_await peer.expect({"ECHO", payload});
      co_await peer.send("$" + std::to_string(payload.size()) + "\r\n");
      co_await peer.send(payload);
      co_await peer.send("\r\n");
    }
    co_await peer.eof();
  };

  auto client = [&]() -> weave::Task<void> {
    auto db = co_await weave::redis::connect({.port = listener.local_port(), .plaintext = true});
    std::vector<weave::redis::Command> commands{{"ECHO", payload}, {"ECHO", payload}};
    auto results = co_await db.pipeline(std::move(commands));
    REQUIRE(results.size() == 2);
    if (results.size() == 2) {
      CHECK(results[0].text == payload);
      CHECK(results[1].text == payload);
    }
    co_await db.disconnect();
  };

  co_await weave::when_all(server(), client());
}

TEST_CASE("Redis pipelines progress both transport directions under request and reply backpressure")
{
  run(duplex_pipeline());
}

static weave::Task<void> cancelled_window(bool transaction)
{
  auto listener = co_await weave::tcp::listen("127.0.0.1", 0);
  weave::Channel<int> ready{1};

  auto server = [&]() -> weave::Task<void> {
    auto stream = co_await listener.accept();
    Peer peer{stream};
    if (transaction) {
      co_await peer.expect({"MULTI"});
      co_await peer.send("+OK\r\n");
    }
    co_await peer.expect({"GET", "one"});
    co_await peer.expect({"GET", "two"});
    if (transaction) {
      co_await peer.expect({"EXEC"});
    }
    co_await ready.send(1);
    co_await peer.eof();
  };

  auto client = [&]() -> weave::Task<void> {
    auto db = co_await weave::redis::connect({.port = listener.local_port(), .plaintext = true});

    auto body = [&](weave::TaskScope &children) -> weave::Task<void> {
      auto execute = [&]() -> weave::Task<void> {
        std::vector<weave::redis::Command> commands{{"GET", "one"}, {"GET", "two"}};
        if (transaction) {
          static_cast<void>(co_await db.transaction(std::move(commands)));
        } else {
          static_cast<void>(co_await db.pipeline(std::move(commands)));
        }
      };

      auto job = children.spawn(execute());
      REQUIRE(job);
      if (!job) {
        co_return;
      }
      co_await ready.receive();
      children.cancel();
      static_cast<void>(co_await weave::as_result(children.join()));
    };

    auto cancelled = co_await weave::as_result(weave::scope(body));
    CHECK_FALSE(cancelled);
    if (!cancelled) {
      CHECK(cancelled.error() == std::errc::operation_canceled);
    }
    CHECK_FALSE(db.open());
  };

  co_await weave::when_all(server(), client());
}

TEST_CASE("Redis cancelled pipelines and post-MULTI transactions drain and retire the session")
{
  run(cancelled_window(false));
  run(cancelled_window(true));
}

static weave::Task<void> window_budget(bool values)
{
  auto listener = co_await weave::tcp::listen("127.0.0.1", 0);

  auto server = [&]() -> weave::Task<void> {
    auto stream = co_await listener.accept();
    Peer peer{stream};
    co_await peer.expect({"PING"});
    co_await peer.expect({"PING"});
    co_await peer.send(values ? "+PONG\r\n+PONG\r\n" : "+PONG-PONG\r\n+PONG-PONG\r\n");
    co_await peer.eof();
  };

  auto client = [&]() -> weave::Task<void> {
    weave::redis::Options options{.port = listener.local_port(), .plaintext = true};
    if (values) {
      options.max_values = 1;
    } else {
      options.max_response_bytes = 16;
    }
    auto db = co_await weave::redis::connect(std::move(options));
    std::vector<weave::redis::Command> commands{{"PING"}, {"PING"}};
    auto result = co_await weave::as_result(db.pipeline(std::move(commands)));
    CHECK_FALSE(result);
    if (!result) {
      CHECK(result.error() == ClientError::resource_limit);
    }
    CHECK_FALSE(db.open());
  };

  co_await weave::when_all(server(), client());
}

TEST_CASE("Redis pipeline wire and value budgets cover the full window rather than resetting per reply")
{
  run(window_budget(true));
  run(window_budget(false));
}

TEST_CASE("Redis blocking facade drives the same RESP3, pipeline and transaction engine without a helper thread")
{
  std::promise<weave::u16> ready;
  auto port = ready.get_future();
  std::optional<weave::Error> server_error;
  std::jthread server([&] {
    auto ctx = weave::Context::create();
    if (!ctx) {
      server_error = ctx.error();
      ready.set_value(0);
      return;
    }
    auto listener = weave::tcp::listen(*ctx, "127.0.0.1", 0);
    if (!listener) {
      server_error = listener.error();
      ready.set_value(0);
      return;
    }
    ready.set_value(listener->local_port());

    auto session = [&]() -> weave::Task<void> {
      auto stream = co_await listener->accept();
      Peer peer{stream};
      co_await peer.expect({"HELLO", "3"});
      co_await peer.send("%1\r\n+proto\r\n:3\r\n");

      co_await peer.expect({"SET", "key", "value"});
      co_await peer.send("+OK\r\n");

      co_await peer.expect({"GET", "key"});
      co_await peer.send("$5\r\nvalue\r\n");

      co_await peer.expect({"PING"});
      co_await peer.expect({"INCR", "key"});
      co_await peer.send("+PONG\r\n:42\r\n");

      co_await peer.expect({"MULTI"});
      co_await peer.send("+OK\r\n");

      co_await peer.expect({"GET", "key"});
      co_await peer.expect({"EXEC"});
      co_await peer.send("+QUEUED\r\n*1\r\n$5\r\nvalue\r\n");
      co_await peer.eof();
    };

    auto result = ctx->run(weave::timeout(5s, session()));
    if (!result) {
      server_error = result.error();
    }
  });
  const auto selected = port.get();
  REQUIRE(selected != 0);
  if (selected == 0) {
    return;
  }
  auto db = weave::redis::BlockingConnection::connect(
    {.port = selected, .plaintext = true, .protocol = weave::redis::Protocol::resp3});
  REQUIRE(db);
  if (!db) {
    return;
  }
  CHECK(db->set("key", "value"));
  auto value = db->get("key");
  CHECK((value && *value == "value"));
  auto pipeline = db->pipeline({{"PING"}, {"INCR", "key"}});
  REQUIRE(pipeline);
  if (pipeline) {
    REQUIRE(pipeline->size() == 2);
    if (pipeline->size() == 2) {
      CHECK((*pipeline)[1].integer == 42);
    }
  }
  auto transaction = db->transaction({{"GET", "key"}});
  CHECK(transaction);
  CHECK(db->disconnect());
  CHECK_FALSE(db->open());
  server.join();
  CHECK_FALSE(server_error);
}

std::vector<weave::Task<void>> redis_test::connection_scenarios()
{
  std::vector<weave::Task<void>> tasks;
  tasks.reserve(5);
  tasks.push_back(commands());
  tasks.push_back(pipeline_session());
  tasks.push_back(transaction_session(1));
  tasks.push_back(resp3_session());
  tasks.push_back(duplex_pipeline());

  return tasks;
}
