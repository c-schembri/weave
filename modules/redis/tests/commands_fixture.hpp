#pragma once

#include "peer.hpp"
#include <algorithm>
#include <limits>
#include <cmath>

using weave::redis::ClientError;
using weave::redis::Protocol;

struct Exchange {
  weave::redis::Command command;
  std::string reply;
};

static std::string bulk(std::string_view text)
{
  return "$" + std::to_string(text.size()) + "\r\n" + std::string{text} + "\r\n";
}

static std::string array(std::initializer_list<std::string> values)
{
  std::string wire = "*" + std::to_string(values.size()) + "\r\n";
  for (const auto &value : values) {
    wire += value;
  }
  return wire;
}

static std::vector<Exchange> exchanges(Protocol protocol)
{
  const bool resp3 = protocol == Protocol::resp3;
  const std::string binary{"a\0b", 3};
  const auto nil = resp3 ? "_\r\n" : "$-1\r\n";
  const auto first_entry = array({bulk("1-0"), array({bulk("f"), bulk(binary)})});
  const auto second_entry = array({bulk("2-0"), array({bulk("f"), bulk("two")})});
  const auto stream_entries = array({first_entry, second_entry});
  const auto deleted_entry = array({bulk("3-0"), nil});
  const auto read = resp3 ? "%1\r\n" + bulk("events") + stream_entries
                          : array({array({bulk("events"), stream_entries})});
  const auto group_read = resp3 ? "%1\r\n" + bulk("events") + array({first_entry})
                                : array({array({bulk("events"), array({first_entry})})});
  const auto deleted = resp3 ? "%1\r\n" + bulk("events") + array({deleted_entry})
                             : array({array({bulk("events"), array({deleted_entry})})});
  const auto hash = resp3 ? "%2\r\n" + bulk("f") + bulk("v2") + bulk("") + bulk("")
                          : array({bulk("f"), bulk("v2"), bulk(""), bulk("")});
  return {
    {{"SET", "key", "value", "NX", "PX", "1000"}, nil},
    {{"SET", "key", "value", "XX", "KEEPTTL"}, "+OK\r\n"},
    {{"DEL", "a", "b"}, ":2\r\n"},
    {{"EXISTS", "a", "a", "b"}, ":2\r\n"},
    {{"INCRBY", "key", "-9223372036854775808"}, ":-9223372036854775808\r\n"},
    {{"EXPIRE", "key", "-1"}, ":1\r\n"},
    {{"TTL", "key"}, ":-2\r\n"},
    {{"MGET", "empty", "absent", "binary"}, array({bulk(""), nil, bulk(binary)})},
    {{"MSET", "a", "1", "b", ""}, "+OK\r\n"},
    {{"HSET", "hash", "f", "v", "f", "v2"}, ":1\r\n"},
    {{"HGET", "hash", "f"}, bulk("v2")},
    {{"HGETALL", "hash"}, hash},
    {{"HDEL", "hash", "f"}, ":1\r\n"},
    {{"LPUSH", "list", "first", "second"}, ":2\r\n"},
    {{"RPUSH", "list", "last"}, ":3\r\n"},
    {{"LRANGE", "list", "0", "-1"}, array({bulk("second"), bulk("first"), bulk("last")})},
    {{"SADD", "set", "one", "two"}, ":2\r\n"},
    {{"SREM", "set", "one"}, ":1\r\n"},
    {{"SMEMBERS", "set"}, resp3 ? "~1\r\n" + bulk("two") : array({bulk("two")})},
    {{"ZADD", "sorted", "1.2345678901234567", "precise", "+inf", "maximum", "-inf", "minimum"}, ":3\r\n"},
    {{"ZRANGE", "sorted", "0", "-1"}, array({bulk("minimum"), bulk("precise"), bulk("maximum")})},
    {{"ZSCORE", "sorted", "precise"}, resp3 ? ",1.2345678901234567\r\n" : bulk("1.2345678901234567")},
    {{"ZSCORE", "sorted", "maximum"}, resp3 ? ",inf\r\n" : bulk("inf")},
    {{"ZSCORE", "sorted", "absent"}, nil},
    {{"SCAN", "18446744073709551615", "MATCH", "x:*", "COUNT", "200"},
      array({bulk("0"), array({bulk("x:one"), bulk("x:two")})})},
    {{"PUBLISH", "events", binary}, ":1\r\n"},
    {{"SPUBLISH", "events", binary}, ":1\r\n"},
    {{"XADD", "events", "MAXLEN", "~", "100", "*", "f", binary}, bulk("1-0")},
    {{"XRANGE", "events", "-", "+", "COUNT", "2"}, stream_entries},
    {{"XGROUP", "CREATE", "events", "group", "0", "MKSTREAM"}, "+OK\r\n"},
    {{"XREAD", "COUNT", "2", "BLOCK", "1", "STREAMS", "events", "other", "0-0", "$"}, read},
    {{"XREAD", "STREAMS", "events", "1-0"}, resp3 ? "_\r\n" : "*-1\r\n"},
    {{"XREADGROUP", "GROUP", "group", "consumer", "COUNT", "1", "BLOCK", "0", "NOACK", "STREAMS", "events", ">"},
      group_read},
    {{"XREADGROUP", "GROUP", "group", "consumer", "STREAMS", "events", "0"}, deleted},
    {{"XACK", "events", "group", "1-0"}, ":1\r\n"},
    {{"XDEL", "events", "1-0"}, ":1\r\n"},
    {{"XLEN", "events"}, ":2\r\n"},
    {{"XPENDING", "events", "group"},
      array({":2\r\n", bulk("1-0"), bulk("3-0"), array({array({bulk("consumer"), bulk("2")})})})},
    {{"XPENDING", "events", "empty"}, array({":0\r\n", nil, nil, resp3 ? "_\r\n" : "*-1\r\n"})},
    {{"XAUTOCLAIM", "events", "group", "consumer", "25", "0-0", "COUNT", "10"},
      resp3 ? array({bulk("0-0"), array({first_entry}), array({bulk("2-0")})})
            : array({bulk("0-0"), array({first_entry})})},
    {{"XAUTOCLAIM", "events", "group", "consumer", "0", "0-0", "COUNT", "100"},
      array({bulk("0-0"), array({}), array({})})},
    {{"HSET", "wrongtype", "f", "v"}, "-WRONGTYPE fixture\r\n"},
    {{"PING"}, "+PONG\r\n"}};
}

template <class S>
static weave::Task<void> serve(
  S &stream,
  Protocol protocol,
  std::span<const std::string_view> selected = {},
  bool verify_role = false)
{
  Peer peer{stream};
  if (protocol == Protocol::resp3) {
    co_await peer.expect({"HELLO", "3"});
    co_await peer.send("%1\r\n+proto\r\n:3\r\n");
  }
  if (verify_role) {
    co_await peer.expect({"ROLE"});
    co_await peer.send("*3\r\n$6\r\nmaster\r\n:0\r\n*0\r\n");
  }
  const auto script = exchanges(protocol);
  for (const auto &exchange : script) {
    if (!selected.empty() && std::find(selected.begin(), selected.end(), exchange.command.front()) == selected.end()) {
      continue;
    }
    co_await peer.expect(exchange.command);
    co_await peer.send(exchange.reply, true);
  }
  co_await peer.eof();
}

template <class Client>
static weave::Task<void> exercise(Client &db, Protocol protocol)
{
  CHECK_FALSE(co_await db.set("key", "value", {.condition = weave::redis::SetCondition::absent, .expiry = 1000ms}));
  CHECK(co_await db.set("key", "value", {.condition = weave::redis::SetCondition::present, .keep_ttl = true}));
  CHECK(co_await db.del({"a", "b"}) == 2);
  CHECK(co_await db.exists({"a", "a", "b"}) == 2);
  CHECK(
    co_await db.increment("key", (std::numeric_limits<weave::i64>::min)()) == (std::numeric_limits<weave::i64>::min)());
  CHECK(co_await db.expire("key", -1s));
  CHECK(co_await db.ttl("key") == -2);

  auto values = co_await db.mget({"empty", "absent", "binary"});
  REQUIRE(values.size() == 3);
  if (values.size() == 3) {
    CHECK((values[0] && values[0]->empty()));
    CHECK_FALSE(values[1]);
    CHECK(values[2] == std::string("a\0b", 3));
  }
  co_await db.mset({{"a", "1"}, {"b", ""}});
  weave::redis::Fields input{{"f", "v"}, {"f", "v2"}};
  auto deferred = db.hset("hash", input);
  input[0].second = "changed after call";
  CHECK(co_await std::move(deferred) == 1);
  CHECK(co_await db.hget("hash", "f") == "v2");

  auto hash = co_await db.hgetall("hash");
  const weave::redis::Fields expected_hash{{"f", "v2"}, {"", ""}};
  CHECK(hash == expected_hash);
  CHECK(co_await db.hdel("hash", {"f"}) == 1);
  CHECK(co_await db.lpush("list", {"first", "second"}) == 2);
  CHECK(co_await db.rpush("list", {"last"}) == 3);
  const std::vector<std::string> expected_list{"second", "first", "last"};
  CHECK(co_await db.lrange("list", 0, -1) == expected_list);
  CHECK(co_await db.sadd("set", {"one", "two"}) == 2);
  CHECK(co_await db.srem("set", {"one"}) == 1);

  auto members = co_await db.smembers("set");
  REQUIRE(members.size() == 1);
  if (members.size() == 1) {
    CHECK(members[0] == "two");
  }
  const auto infinity = std::numeric_limits<weave::f64>::infinity();
  std::vector<weave::redis::ScoredMember> scores{
    {1.2345678901234567, "precise"},
    {infinity, "maximum"},
    {-infinity, "minimum"}};
  CHECK(co_await db.zadd("sorted", std::move(scores)) == 3);
  const std::vector<std::string> expected_sorted{"minimum", "precise", "maximum"};
  CHECK(co_await db.zrange("sorted", 0, -1) == expected_sorted);

  auto precise = co_await db.zscore("sorted", "precise");
  CHECK(precise == 1.2345678901234567);

  auto maximum = co_await db.zscore("sorted", "maximum");
  CHECK((maximum && std::isinf(*maximum) && *maximum > 0));
  CHECK_FALSE(co_await db.zscore("sorted", "absent"));

  auto page = co_await db.scan("18446744073709551615", {.match = "x:*", .count = 200});
  CHECK(page.cursor == "0");
  CHECK(page.keys.size() == 2);
  const std::string binary{"a\0b", 3};
  CHECK(co_await db.publish("events", binary) == 1);
  CHECK(co_await db.spublish("events", binary) == 1);
  CHECK(co_await db.xadd("events", {{"f", binary}}, {.max_length = 100}) == "1-0");

  auto entries = co_await db.xrange("events", "-", "+", 2);
  REQUIRE(entries.size() == 2);
  if (entries.size() == 2) {
    CHECK(entries[0].id == "1-0");
    REQUIRE(entries[0].fields.size() == 1);
    if (entries[0].fields.size() == 1) {
      CHECK(entries[0].fields[0].second == binary);
    }
  }
  co_await db.xgroup_create("events", "group", "0", true);
  std::vector<weave::redis::StreamOffset> streams{{"events", "0-0"}, {"other", "$"}};
  auto read = co_await db.xread(std::move(streams), {.count = 2, .block = 1ms});
  REQUIRE(read.size() == 1);
  if (read.size() == 1) {
    CHECK(read[0].key == "events");
    CHECK(read[0].entries.size() == 2);
  }
  auto no_data = db.xread({{"events", "1-0"}});
  CHECK((co_await std::move(no_data)).empty());
  auto group_read = db.xreadgroup("group", "consumer", {{"events", ">"}}, {.count = 1, .block = 0ms, .no_ack = true});
  auto group = co_await std::move(group_read);
  CHECK(group.size() == 1);
  auto pending_read = db.xreadgroup("group", "consumer", {{"events", "0"}});
  auto deleted = co_await std::move(pending_read);
  REQUIRE(deleted.size() == 1);
  if (deleted.size() == 1) {
    REQUIRE(deleted[0].entries.size() == 1);
    if (deleted[0].entries.size() == 1) {
      CHECK(deleted[0].entries[0].id == "3-0");
      CHECK(deleted[0].entries[0].deleted);
      CHECK(deleted[0].entries[0].fields.empty());
    }
  }
  CHECK(co_await db.xack("events", "group", {"1-0"}) == 1);
  CHECK(co_await db.xdel("events", {"1-0"}) == 1);
  CHECK(co_await db.xlen("events") == 2);

  auto pending = co_await db.xpending("events", "group");
  CHECK(pending.count == 2);
  CHECK(pending.first_id == "1-0");
  CHECK(pending.last_id == "3-0");
  REQUIRE(pending.consumers.size() == 1);
  if (pending.consumers.size() == 1) {
    CHECK(pending.consumers[0].count == 2);
  }

  auto none = co_await db.xpending("events", "empty");
  CHECK(none.count == 0);
  CHECK_FALSE(none.first_id);
  CHECK(none.consumers.empty());

  auto claimed = co_await db.xautoclaim("events", "group", "consumer", 25ms, "0-0", 10);
  CHECK(claimed.next_id == "0-0");
  CHECK(claimed.entries.size() == 1);
  CHECK(claimed.deleted_ids.has_value() == (protocol == Protocol::resp3));
  if (claimed.deleted_ids) {
    const std::vector<std::string> expected_deleted{"2-0"};
    CHECK(*claimed.deleted_ids == expected_deleted);
  }

  auto reported_empty = co_await db.xautoclaim("events", "group", "consumer", 0ms);
  CHECK((reported_empty.deleted_ids && reported_empty.deleted_ids->empty()));

  auto failed = co_await weave::as_result(db.hset("wrongtype", {{"f", "v"}}));
  CHECK_FALSE(failed);
  if (!failed) {
    CHECK(failed.error() == ClientError::server_error);
  }
  CHECK(db.open());
  co_await db.ping();
  co_await db.disconnect();
  CHECK(hash == expected_hash);
}
