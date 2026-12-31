#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "commands_fixture.hpp"
#include <future>
#include <thread>
#include <limits>
#include <cmath>

using weave::redis::ClientError;
using weave::redis::Protocol;

static weave::Task<void> session(Protocol protocol)
{
  auto listener = co_await weave::tcp::listen("127.0.0.1", 0);

  auto server = [&]() -> weave::Task<void> {
    auto socket = co_await listener.accept();
    co_await serve(socket, protocol);
  };

  auto client = [&]() -> weave::Task<void> {
    auto db = co_await weave::redis::connect({.port = listener.local_port(), .plaintext = true, .protocol = protocol});
    co_await exercise(db, protocol);
  };

  co_await weave::when_all(server(), client());
}

TEST_CASE("Redis typed command families and Streams own data and preserve native RESP2/RESP3 semantics")
{
  run(session(Protocol::resp2));
  run(session(Protocol::resp3));
}

template <class T>
static T checked(weave::Result<T> result)
{
  CHECK(result);
  if (!result) {
    return {};
  }
  return std::move(*result);
}

static void blocking(Protocol protocol)
{
  const std::array<std::string_view, 14> selected{
    "SET",
    "DEL",
    "MGET",
    "HGETALL",
    "ZSCORE",
    "SCAN",
    "XADD",
    "XRANGE",
    "XREAD",
    "XREADGROUP",
    "XPENDING",
    "XAUTOCLAIM",
    "PING",
    "SPUBLISH"};
  std::promise<weave::u16> ready;
  auto port = ready.get_future();
  std::optional<weave::Error> error;
  std::jthread server([&] {
    auto ctx = weave::Context::create();
    if (!ctx) {
      ready.set_value(0);
      return;
    }
    auto listener = weave::tcp::listen(*ctx, "127.0.0.1", 0);
    if (!listener) {
      ready.set_value(0);
      return;
    }
    ready.set_value(listener->local_port());

    auto body = [&]() -> weave::Task<void> {
      auto socket = co_await listener->accept();
      co_await serve(socket, protocol, selected);
    };

    auto result = ctx->run(weave::timeout(5s, body()));
    if (!result) {
      error = result.error();
    }
  });
  const auto selected_port = port.get();
  REQUIRE(selected_port != 0);
  if (!selected_port) {
    return;
  }
  auto db = weave::redis::BlockingConnection::connect({.port = selected_port, .plaintext = true, .protocol = protocol});
  REQUIRE(db);
  if (!db) {
    return;
  }
  CHECK_FALSE(checked(db->set("key", "value", {.condition = weave::redis::SetCondition::absent, .expiry = 1000ms})));
  CHECK(checked(db->set("key", "value", {.condition = weave::redis::SetCondition::present, .keep_ttl = true})));
  CHECK(checked(db->del({"a", "b"})) == 2);
  auto values = checked(db->mget({"empty", "absent", "binary"}));
  CHECK(values.size() == 3);
  auto hash = checked(db->hgetall("hash"));
  CHECK(hash.size() == 2);
  CHECK(checked(db->zscore("sorted", "precise")) == 1.2345678901234567);
  auto maximum = checked(db->zscore("sorted", "maximum"));
  CHECK((maximum && std::isinf(*maximum)));
  CHECK_FALSE(checked(db->zscore("sorted", "absent")));
  CHECK(checked(db->scan("18446744073709551615", {.match = "x:*", .count = 200})).cursor == "0");
  const std::string binary{"a\0b", 3};
  CHECK(checked(db->spublish("events", binary)) == 1);
  CHECK(checked(db->xadd("events", {{"f", binary}}, {.max_length = 100})) == "1-0");
  CHECK(checked(db->xrange("events", "-", "+", 2)).size() == 2);
  CHECK(checked(db->xread({{"events", "0-0"}, {"other", "$"}}, {.count = 2, .block = 1ms})).size() == 1);
  CHECK(checked(db->xread({{"events", "1-0"}})).empty());
  CHECK(
    checked(db->xreadgroup("group", "consumer", {{"events", ">"}}, {.count = 1, .block = 0ms, .no_ack = true}))
      .size() == 1);
  auto deleted = checked(db->xreadgroup("group", "consumer", {{"events", "0"}}));
  REQUIRE(deleted.size() == 1);
  if (deleted.size() == 1) {
    REQUIRE(deleted[0].entries.size() == 1);
    if (deleted[0].entries.size() == 1) {
      CHECK(deleted[0].entries[0].deleted);
    }
  }
  CHECK(checked(db->xpending("events", "group")).count == 2);
  CHECK(checked(db->xpending("events", "empty")).count == 0);
  CHECK(checked(db->xautoclaim("events", "group", "consumer", 25ms, "0-0", 10)).entries.size() == 1);
  auto reported_empty = checked(db->xautoclaim("events", "group", "consumer", 0ms));
  CHECK((reported_empty.deleted_ids && reported_empty.deleted_ids->empty()));
  CHECK(db->ping());
  CHECK(db->disconnect());
  server.join();
  CHECK_FALSE(error);
}

TEST_CASE("Redis blocking typed APIs preserve the same owning reply shapes and Stream semantics")
{
  blocking(Protocol::resp3);
}

template <class T>
static weave::Task<void> rejected(weave::Task<T> task, ClientError expected = ClientError::invalid_command)
{
  auto result = co_await weave::as_result(std::move(task));
  CHECK_FALSE(result);
  if (!result) {
    CHECK(result.error() == expected);
  }
}

static weave::Task<void> invalid_arguments()
{
  auto listener = co_await weave::tcp::listen("127.0.0.1", 0);

  auto server = [&]() -> weave::Task<void> {
    auto stream = co_await listener.accept();
    Peer peer{stream};
    co_await peer.expect({"PING"});
    co_await peer.send("+PONG\r\n");
    co_await peer.eof();
  };

  auto client = [&]() -> weave::Task<void> {
    auto db = co_await weave::redis::connect({.port = listener.local_port(), .plaintext = true, .max_arguments = 4});
    co_await rejected(db.set("key", "v", {.expiry = 0ms}));
    co_await rejected(db.set("key", "v", {.expiry = 1ms, .keep_ttl = true}));
    co_await rejected(db.del({}));
    co_await rejected(db.exists({}));
    co_await rejected(db.mget({}));
    co_await rejected(db.mset({}));
    co_await rejected(db.hset("hash", {}));
    co_await rejected(db.hdel("hash", {}));
    co_await rejected(db.lpush("list", {}));
    co_await rejected(db.rpush("list", {}));
    co_await rejected(db.sadd("set", {}));
    co_await rejected(db.srem("set", {}));
    co_await rejected(db.zadd("sorted", {}));
    co_await rejected(db.zadd("sorted", {{std::numeric_limits<weave::f64>::quiet_NaN(), "bad"}}));
    co_await rejected(db.scan("-1"));
    co_await rejected(db.scan("0", {.count = 0}));
    co_await rejected(db.xadd("events", {}));
    co_await rejected(db.xread({}));
    auto negative_block = db.xread({{"events", "0"}}, {.block = -1ms});
    co_await rejected(std::move(negative_block));
    auto no_ack = db.xread({{"events", "0"}}, {.no_ack = true});
    co_await rejected(std::move(no_ack));
    co_await rejected(db.xreadgroup("group", "consumer", {}));
    co_await rejected(db.xack("events", "group", {}));
    co_await rejected(db.xdel("events", {}));
    co_await rejected(db.xautoclaim("events", "group", "consumer", -1ms));
    co_await rejected(db.xautoclaim("events", "group", "consumer", 0ms, "0-0", 0));
    co_await rejected(db.mget({"a", "b", "c", "d"}), ClientError::resource_limit);
    CHECK(db.open());
    co_await db.ping();
    co_await db.disconnect();
  };

  co_await weave::when_all(server(), client());
}

TEST_CASE("Redis typed commands reject invalid arguments before network I/O and preserve reuse")
{
  run(invalid_arguments());
}

enum class Codec {
  status,
  condition,
  integer,
  boolean,
  optional_text,
  optional_strings,
  strings,
  fields,
  score,
  page,
  id,
  entries,
  reads,
  pending,
  claim
};

static weave::Task<void> attempt(weave::redis::Connection &db, Codec codec)
{
  switch (codec) {
  case Codec::status:
    co_await db.mset({{"a", "1"}});
    break;
  case Codec::condition:
    static_cast<void>(co_await db.set("key", "NX", {}));
    break;
  case Codec::integer:
    static_cast<void>(co_await db.increment("key"));
    break;
  case Codec::boolean:
    static_cast<void>(co_await db.expire("key", 1s));
    break;
  case Codec::optional_text:
    static_cast<void>(co_await db.hget("hash", "f"));
    break;
  case Codec::optional_strings:
    static_cast<void>(co_await db.mget({"a", "b"}));
    break;
  case Codec::strings:
    static_cast<void>(co_await db.smembers("set"));
    break;
  case Codec::fields:
    static_cast<void>(co_await db.hgetall("hash"));
    break;
  case Codec::score:
    static_cast<void>(co_await db.zscore("sorted", "member"));
    break;
  case Codec::page:
    static_cast<void>(co_await db.scan());
    break;
  case Codec::id:
    static_cast<void>(co_await db.xadd("events", {{"f", "v"}}));
    break;
  case Codec::entries:
    static_cast<void>(co_await db.xrange("events"));
    break;
  case Codec::reads: {
    auto read = db.xread({{"events", "0"}});
    static_cast<void>(co_await std::move(read));
    break;
  }
  case Codec::pending:
    static_cast<void>(co_await db.xpending("events", "group"));
    break;
  case Codec::claim:
    static_cast<void>(co_await db.xautoclaim("events", "group", "consumer", 0ms));
    break;
  }
}

static weave::Task<void> malformed_reply(Codec codec, weave::redis::Command expected, std::string response)
{
  auto listener = co_await weave::tcp::listen("127.0.0.1", 0);

  auto server = [&]() -> weave::Task<void> {
    auto stream = co_await listener.accept();
    Peer peer{stream};
    co_await peer.expect(expected);
    co_await peer.send(response);
    co_await peer.eof();
  };

  auto client = [&]() -> weave::Task<void> {
    auto db = co_await weave::redis::connect({.port = listener.local_port(), .plaintext = true});
    co_await rejected(attempt(db, codec), ClientError::protocol);
    CHECK_FALSE(db.open());
  };

  co_await weave::when_all(server(), client());
}

TEST_CASE("Redis typed decoders retire sessions on malformed successful response shapes")
{
  run(malformed_reply(Codec::status, {"MSET", "a", "1"}, "+NO\r\n"));
  run(malformed_reply(Codec::condition, {"SET", "key", "NX"}, "$-1\r\n"));
  run(malformed_reply(Codec::integer, {"INCRBY", "key", "1"}, "+1\r\n"));
  run(malformed_reply(Codec::boolean, {"EXPIRE", "key", "1"}, ":2\r\n"));
  run(malformed_reply(Codec::optional_text, {"HGET", "hash", "f"}, "+OK\r\n"));
  run(malformed_reply(Codec::optional_strings, {"MGET", "a", "b"}, array({bulk("one")})));
  run(malformed_reply(Codec::strings, {"SMEMBERS", "set"}, array({":1\r\n"})));
  run(malformed_reply(Codec::fields, {"HGETALL", "hash"}, array({bulk("odd")})));
  run(malformed_reply(Codec::score, {"ZSCORE", "sorted", "member"}, bulk("nan")));
  run(malformed_reply(Codec::page, {"SCAN", "0", "COUNT", "10"}, array({bulk("-1"), array({})})));
  run(malformed_reply(Codec::id, {"XADD", "events", "*", "f", "v"}, bulk("not-an-id")));
  run(malformed_reply(
    Codec::entries,
    {"XRANGE", "events", "-", "+"},
    array({array({bulk("1-0"), array({bulk("odd")})})})));
  run(malformed_reply(Codec::reads, {"XREAD", "STREAMS", "events", "0"}, array({array({":1\r\n", array({})})})));
  run(malformed_reply(
    Codec::pending,
    {"XPENDING", "events", "group"},
    array({":-1\r\n", "$-1\r\n", "$-1\r\n", array({})})));
  run(malformed_reply(
    Codec::claim,
    {"XAUTOCLAIM", "events", "group", "consumer", "0", "0-0", "COUNT", "100"},
    array({bulk("0-0"), array({}), array({bulk("bad-id")})})));
}

static weave::Task<void> cancelled_stream()
{
  auto listener = co_await weave::tcp::listen("127.0.0.1", 0);
  weave::Channel<int> ready{1};

  auto server = [&]() -> weave::Task<void> {
    auto socket = co_await listener.accept();
    Peer peer{socket};
    co_await peer.expect({"XREADGROUP", "GROUP", "g", "c", "BLOCK", "0", "STREAMS", "events", ">"});
    co_await ready.send(1);
    co_await peer.eof();
  };

  auto client = [&]() -> weave::Task<void> {
    auto db = co_await weave::redis::connect({.port = listener.local_port(), .plaintext = true});
    auto deferred = db.xreadgroup("g", "c", {{"events", ">"}}, {.block = 0ms});

    auto unstarted = [&](weave::TaskScope &children) -> weave::Task<void> {
      children.cancel();
      auto job = children.spawn(std::move(deferred));
      REQUIRE(job);
      if (!job) {
        co_return;
      }
      static_cast<void>(co_await weave::as_result(children.join()));
    };

    auto cancelled = co_await weave::as_result(weave::scope(unstarted));
    CHECK_FALSE(cancelled);
    if (!cancelled) {
      CHECK(cancelled.error() == std::errc::operation_canceled);
    }
    CHECK(db.open());

    auto pending = [&](weave::TaskScope &children) -> weave::Task<void> {
      auto job = children.spawn(db.xreadgroup("g", "c", {{"events", ">"}}, {.block = 0ms}));
      REQUIRE(job);
      if (!job) {
        co_return;
      }
      co_await ready.receive();
      children.cancel();
      static_cast<void>(co_await weave::as_result(children.join()));
    };

    auto stopped = co_await weave::as_result(weave::scope(pending));
    CHECK_FALSE(stopped);
    if (!stopped) {
      CHECK(stopped.error() == std::errc::operation_canceled);
    }
    CHECK_FALSE(db.open());
  };

  co_await weave::when_all(server(), client());
}

TEST_CASE("Redis stream reads retain deferred leases and cancel without replay or implicit acknowledgement")
{
  run(cancelled_stream());
}

static weave::Task<void> command_timeouts()
{
  auto listener = co_await weave::tcp::listen("127.0.0.1", 0);

  auto server = [&]() -> weave::Task<void> {
    auto stream = co_await listener.accept();
    Peer peer{stream};
    co_await peer.expect({"XREAD", "BLOCK", "0", "STREAMS", "events", "$"});
    co_await weave::sleep_for(400ms);
    co_await peer.send("*-1\r\n");
    co_await peer.expect({"INCRBY", "counter", "1"});
    co_await peer.eof();

    auto second = co_await listener.accept();
    Peer pipelined{second};
    co_await pipelined.expect({"PING"});
    co_await pipelined.eof();
  };

  auto client = [&]() -> weave::Task<void> {
    weave::redis::Options options{.port = listener.local_port(), .plaintext = true, .command_timeout = 150ms};
    auto db = co_await weave::redis::connect(options);
    // Named arguments avoid GCC's crash on nested braces inside co_await.
    std::vector<weave::redis::StreamOffset> offsets{{"events", "$"}};
    weave::redis::StreamReadOptions blocking{.block = 0ms};
    auto blocked = co_await db.xread(offsets, blocking);
    CHECK(blocked.empty());
    auto slow = co_await weave::as_result(db.increment("counter", 1));
    CHECK((!slow && slow.error() == std::errc::timed_out));
    CHECK_FALSE(db.open());

    auto other = co_await weave::redis::connect(options);
    std::vector<weave::redis::Command> ping{{"PING"}};
    auto pipeline = co_await weave::as_result(other.pipeline(ping));
    CHECK((!pipeline && pipeline.error() == std::errc::timed_out));
    CHECK_FALSE(other.open());

    options.command_timeout = -1ms;
    auto invalid = co_await weave::as_result(weave::redis::connect(options));
    CHECK_FALSE(invalid);
  };

  co_await weave::when_all(server(), client());
}

TEST_CASE("Redis command timeouts close the session but leave blocking stream reads alone")
{
  run(command_timeouts());
}
