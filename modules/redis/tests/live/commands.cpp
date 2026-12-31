#include "client.hpp"
#include <algorithm>
#include <cmath>

namespace live {

weave::Task<void> commands(redis::Options options)
{
  auto db = co_await redis::connect(options);
  redis::Command flush{"FLUSHDB"}; // The runner owns this disposable datastore, never a user service.
  co_await db.execute(std::move(flush));
  co_await db.ping();

  const std::string binary{"a\0b", 3};
  const std::string key{"weave:live:binary\0key", 21};
  co_await db.set(key, binary);
  verify(co_await db.get(key) == binary, "binary key/value round trip");
  verify(!co_await db.get("weave:live:absent"), "absent is not empty");
  co_await db.set("weave:live:empty", "");
  verify(co_await db.get("weave:live:empty") == "", "empty value remains present");
  verify(!co_await db.set(key, "not-written", {.condition = redis::SetCondition::absent}), "NX reports false");
  verify(co_await db.set(key, binary, {.condition = redis::SetCondition::present, .expiry = 10000ms}), "XX with PX");
  verify(co_await db.ttl(key) >= 1, "TTL after PX");
  verify(co_await db.expire(key, 20s), "EXPIRE");
  verify(co_await db.ttl(key) >= 1, "TTL after EXPIRE");
  verify(co_await db.set(key, binary, {.keep_ttl = true}), "SET KEEPTTL");

  std::vector<std::string> repeated{key, key, "weave:live:absent"};
  verify(co_await db.exists(repeated) == 2, "EXISTS repeated keys");

  redis::Fields values{{"weave:live:m1", "one"}, {"weave:live:m2", ""}};
  co_await db.mset(values);
  std::vector<std::string> keys{"weave:live:m1", "weave:live:m2", "weave:live:absent"};
  auto multi = co_await db.mget(keys);
  verify(multi.size() == 3 && multi[0] == "one" && multi[1] == "" && !multi[2], "MGET ordering and absence");

  co_await db.set("weave:live:number", "0");
  verify(co_await db.increment("weave:live:number", 42) == 42, "INCRBY");

  redis::Fields fields{{"first", binary}, {"second", ""}};
  verify(co_await db.hset("weave:live:hash", fields) == 2, "HSET");
  verify(co_await db.hget("weave:live:hash", "first") == binary, "HGET");
  auto hash = co_await db.hgetall("weave:live:hash");
  verify(hash.size() == 2 && std::find(hash.begin(), hash.end(), fields[0]) != hash.end(), "HGETALL RESP2/RESP3");
  std::vector<std::string> removed_fields{"second"};
  verify(co_await db.hdel("weave:live:hash", removed_fields) == 1, "HDEL");

  std::vector<std::string> head{"one", "two"};
  std::vector<std::string> tail{"three"};
  verify(co_await db.lpush("weave:live:list", head) == 2, "LPUSH");
  verify(co_await db.rpush("weave:live:list", tail) == 3, "RPUSH");
  const std::vector<std::string> expected_list{"two", "one", "three"};
  verify(co_await db.lrange("weave:live:list", 0, -1) == expected_list, "LRANGE");

  std::vector<std::string> members{"one", "two"};
  verify(co_await db.sadd("weave:live:set", members) == 2, "SADD");
  verify((co_await db.smembers("weave:live:set")).size() == 2, "SMEMBERS RESP2/RESP3");
  verify(co_await db.srem("weave:live:set", tail) == 0, "SREM absent member");

  std::vector<redis::ScoredMember> scores{{1.2345678901234567, "precise"}, {2, "last"}};
  verify(co_await db.zadd("weave:live:sorted", scores) == 2, "ZADD");
  const std::vector<std::string> sorted{"precise", "last"};
  verify(co_await db.zrange("weave:live:sorted", 0, -1) == sorted, "ZRANGE");
  verify(co_await db.zscore("weave:live:sorted", "precise") == scores[0].score, "ZSCORE exact double");
  verify(!co_await db.zscore("weave:live:sorted", "absent"), "ZSCORE absence");

  std::string cursor = "0";
  std::vector<std::string> scanned;
  for (std::size_t page = 0; page < 100; ++page) {
    auto result = co_await db.scan(cursor, {.match = "weave:live:*", .count = 100});
    cursor = std::move(result.cursor);
    scanned.insert(scanned.end(), result.keys.begin(), result.keys.end());
    if (cursor == "0") {
      break;
    }
  }
  verify(cursor == "0", "bounded SCAN traversal");
  const std::array<std::string, 9> expected_keys{
    key,
    "weave:live:empty",
    "weave:live:m1",
    "weave:live:m2",
    "weave:live:number",
    "weave:live:hash",
    "weave:live:list",
    "weave:live:set",
    "weave:live:sorted"};
  for (const auto &expected : expected_keys) {
    verify(std::find(scanned.begin(), scanned.end(), expected) != scanned.end(), "SCAN found each known key");
  }

  verify(co_await db.publish("weave:live:unused", binary) == 0, "PUBLISH without receivers");
  verify(co_await db.spublish("weave:live:unused-shard", binary) == 0, "SPUBLISH without receivers");

  std::vector<redis::Command> batch{
    {"SET", "weave:live:batch", "10"},
    {"INCR", "weave:live:batch"},
    {"GET", "weave:live:hash"}};
  auto outcomes = co_await db.pipeline(std::move(batch));
  verify(
    outcomes.size() == 3 && outcomes[1].integer == 11 && outcomes[2].kind == redis::ValueKind::error,
    "ordered pipeline outcomes including server errors");

  std::vector<redis::Command> transaction{{"SET", "weave:live:tx", "0"}, {"INCR", "weave:live:tx"}};
  auto committed = co_await db.transaction(std::move(transaction));
  verify(
    committed.kind == redis::ValueKind::array && committed.elements.size() == 2 && committed.elements[1].integer == 1,
    "explicit MULTI/EXEC");

  std::vector<redis::Command> invalid{{"INCR"}};
  auto aborted = co_await weave::as_result(db.transaction(std::move(invalid)));
  verify(!aborted && aborted.error() == redis::ClientError::server_error && db.open(), "EXECABORT drained");
  co_await db.ping();

  std::vector<redis::Command> partial{{"SET", "weave:live:tx", "plain"}, {"HGET", "weave:live:tx", "field"}};
  auto executed = co_await db.transaction(std::move(partial));
  verify(
    executed.elements.size() == 2 && executed.elements[1].kind == redis::ValueKind::error,
    "execution error stays an owning nested Value");
  verify(co_await db.get("weave:live:tx") == "plain", "transactions do not imply rollback on command error");

  redis::Fields event{{"field", binary}};
  auto first = co_await db.xadd("weave:live:stream", event);
  auto second = co_await db.xadd("weave:live:stream", event);
  auto entries = co_await db.xrange("weave:live:stream");
  verify(entries.size() == 2 && entries[0].id == first && entries[0].fields == event, "XRANGE owning entries");
  std::vector<redis::StreamOffset> offsets{{"weave:live:stream", "0-0"}};
  auto read_task = db.xread(offsets, {.count = 10});
  auto reads = co_await std::move(read_task);
  verify(reads.size() == 1 && reads[0].entries.size() == 2, "XREAD RESP2/RESP3");
  co_await db.xgroup_create("weave:live:stream", "group", "0-0");
  offsets[0].id = ">";
  auto group_task = db.xreadgroup("group", "first", offsets, {.count = 10});
  auto delivered = co_await std::move(group_task);
  verify(delivered.size() == 1 && delivered[0].entries.size() == 2, "XREADGROUP delivery");

  auto pending = co_await db.xpending("weave:live:stream", "group");
  verify(pending.count == 2 && pending.first_id == first && pending.last_id == second, "XPENDING summary");
  auto claim = co_await db.xautoclaim("weave:live:stream", "group", "second", 0ms);
  verify(claim.entries.size() == 2 && claim.deleted_ids && claim.deleted_ids->empty(), "XAUTOCLAIM owning response");
  std::vector<std::string> ids{first, second};
  verify(co_await db.xack("weave:live:stream", "group", ids) == 2, "explicit XACK");
  verify((co_await db.xpending("weave:live:stream", "group")).count == 0, "ACK removes pending ownership");

  auto third = co_await db.xadd("weave:live:stream", event);
  auto pending_task = db.xreadgroup("group", "third", offsets);
  auto new_entries = co_await std::move(pending_task);
  verify(
    new_entries.size() == 1 && new_entries[0].entries.size() == 1 && new_entries[0].entries[0].id == third,
    "new group entry");

  std::vector<std::string> deleted{third};
  verify(co_await db.xdel("weave:live:stream", deleted) == 1, "XDEL");
  offsets[0].id = "0-0";
  auto deleted_task = db.xreadgroup("group", "third", offsets);
  auto missing = co_await std::move(deleted_task);
  verify(
    missing.size() == 1 && missing[0].entries.size() == 1 && missing[0].entries[0].deleted,
    "deleted pending payload stays distinct from an empty field list");
  auto cleaned = co_await db.xautoclaim("weave:live:stream", "group", "fourth", 0ms);
  verify(cleaned.entries.empty() && cleaned.deleted_ids && *cleaned.deleted_ids == deleted, "deleted-ID claim cleanup");
  verify(co_await db.xlen("weave:live:stream") == 2, "XLEN");

  co_await db.set("weave:live:large", std::string(1024, 'x'));
  auto limited_options = options;
  limited_options.protocol = redis::Protocol::resp2;
  limited_options.max_response_bytes = 128;
  auto limited = co_await redis::connect(limited_options);
  auto exceeded = co_await weave::as_result(limited.get("weave:live:large"));
  verify(!exceeded && exceeded.error() == redis::ClientError::resource_limit && !limited.open(), "reply bound retires");

  auto waiting = co_await redis::connect(options);
  std::vector<redis::StreamOffset> empty{{"weave:live:never-created", "0-0"}};
  auto wait = waiting.xread(empty, {.block = 0ms});
  auto cancelled = co_await weave::as_result(weave::timeout(40ms, std::move(wait)));
  verify(!cancelled && cancelled.error() == std::errc::timed_out && !waiting.open(), "blocked read cancels and drains");

  std::vector<std::string> remove{key};
  verify(co_await db.del(remove) == 1, "DEL");
  co_await db.disconnect();
  verify(!db.open(), "disconnect");
}

} // namespace live
