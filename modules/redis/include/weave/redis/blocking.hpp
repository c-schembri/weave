#pragma once

#include <weave/redis/connection.hpp>

namespace weave::redis {

/// Caller-thread facade over the same protocol engine, with a private Context and no helper thread.
/// Call outside a running Context, on one coordinated thread. Results own their data; no Task escapes this facade.
class BlockingConnection {
  struct Driver;
  std::shared_ptr<Driver> driver_;
  explicit BlockingConnection(std::shared_ptr<Driver> driver) noexcept;

public:
  /// Copy/move configuration and complete TCP/TLS/authentication/protocol negotiation before returning.
  static Result<BlockingConnection> connect(Options options = {});
  /// Connect with a URL, with the same rules as redis::connect(url).
  static Result<BlockingConnection> connect(db::ConnectionUrl url);
  BlockingConnection(BlockingConnection &&) noexcept;
  BlockingConnection(const BlockingConnection &) = delete;
  /// Close locally; does not send network shutdown records.
  ~BlockingConnection();
  /// Copy/move arguments and wait for one owned reply; top-level server errors fail with diagnostic detail.
  Result<Value> execute(Command arguments);
  /// Send/read one bounded window and own every ordered reply, including server errors as Values.
  Result<std::vector<Value>> pipeline(std::vector<Command> commands);
  /// Run MULTI/EXEC without implicit retry; nested execution errors remain Values.
  Result<Value> transaction(std::vector<Command> commands);
  /// Send PING and require PONG.
  Result<void> ping();
  /// Return an owning binary string, or nullopt for an absent key.
  Result<std::optional<std::string>> get(std::string key);
  /// Perform unconditional SET, copying/moving the owned key and value.
  Result<void> set(std::string key, std::string value);
  /// Conditional/expiring SET; false means the NX/XX condition was not met.
  Result<bool> set(std::string key, std::string value, SetOptions options);

  /// DEL one or more owned keys.
  Result<i64> del(std::vector<std::string> keys);
  /// EXISTS count, preserving repeated-key semantics.
  Result<i64> exists(std::vector<std::string> keys);
  /// INCRBY an exact signed amount.
  Result<i64> increment(std::string key, i64 amount = 1);
  /// EXPIRE in seconds; nonpositive durations request deletion.
  Result<bool> expire(std::string key, std::chrono::seconds lifetime);
  /// TTL seconds, including native -1/-2 sentinels.
  Result<i64> ttl(std::string key);
  /// MGET in input order; nullopt differs from a present empty string.
  Result<std::vector<std::optional<std::string>>> mget(std::vector<std::string> keys);
  /// MSET one or more owning key/value pairs.
  Result<void> mset(Fields values);

  /// HGET an owning field value, or nullopt.
  Result<std::optional<std::string>> hget(std::string key, std::string field);
  /// HSET fields and return the addition count.
  Result<i64> hset(std::string key, Fields fields);
  /// HGETALL owning ordered pairs from RESP2/RESP3.
  Result<Fields> hgetall(std::string key);
  /// HDEL fields and return the removal count.
  Result<i64> hdel(std::string key, std::vector<std::string> fields);

  /// LPUSH values with native insertion order.
  Result<i64> lpush(std::string key, std::vector<std::string> values);
  /// RPUSH values and return the resulting length.
  Result<i64> rpush(std::string key, std::vector<std::string> values);
  /// LRANGE with inclusive signed indexes.
  Result<std::vector<std::string>> lrange(std::string key, i64 first, i64 last);

  /// SADD members and return the addition count.
  Result<i64> sadd(std::string key, std::vector<std::string> members);
  /// SREM members and return the removal count.
  Result<i64> srem(std::string key, std::vector<std::string> members);
  /// SMEMBERS with server-defined ordering.
  Result<std::vector<std::string>> smembers(std::string key);

  /// ZADD round-trip double scores; NaN is rejected locally.
  Result<i64> zadd(std::string key, std::vector<ScoredMember> members);
  /// ZRANGE by inclusive signed ranks.
  Result<std::vector<std::string>> zrange(std::string key, i64 first, i64 last);
  /// ZSCORE with exact null/NaN distinction and preserved infinities.
  Result<std::optional<f64>> zscore(std::string key, std::string member);

  /// SCAN one owning page; continue until cursor is zero.
  Result<ScanPage> scan(std::string cursor = "0", ScanOptions options = {});

  /// PUBLISH a binary-safe payload; the count is not processing acknowledgement.
  Result<i64> publish(std::string channel, std::string payload);
  /// SPUBLISH on Redis 7+, without automatic routing.
  Result<i64> spublish(std::string channel, std::string payload);

  /// XADD fields and return the exact generated ID.
  Result<std::string> xadd(std::string key, Fields fields, StreamAddOptions options = {});
  /// XRANGE owned entries; count zero omits COUNT.
  Result<std::vector<StreamEntry>> xrange(
    std::string key,
    std::string first = "-",
    std::string last = "+",
    u64 count = 0);
  /// XREAD owned results; BLOCK zero may wait indefinitely.
  Result<std::vector<StreamRead>> xread(std::vector<StreamOffset> streams, StreamReadOptions options = {});
  /// XGROUP CREATE, optionally creating the stream.
  Result<void> xgroup_create(std::string key, std::string group, std::string id = "$", bool make_stream = false);
  /// XREADGROUP with explicit pending/NOACK semantics; no implicit acknowledgement.
  Result<std::vector<StreamRead>> xreadgroup(
    std::string group,
    std::string consumer,
    std::vector<StreamOffset> streams,
    StreamReadOptions options = {});
  /// XACK explicitly supplied pending IDs.
  Result<i64> xack(std::string key, std::string group, std::vector<std::string> ids);
  /// XDEL supplied stream IDs.
  Result<i64> xdel(std::string key, std::vector<std::string> ids);
  /// XLEN of one stream.
  Result<i64> xlen(std::string key);
  /// XPENDING owning summary without changing delivery ownership.
  Result<PendingSummary> xpending(std::string key, std::string group);
  /// XAUTOCLAIM on Redis 6.2+; transfers ownership without acknowledgement.
  Result<AutoClaim> xautoclaim(
    std::string key,
    std::string group,
    std::string consumer,
    std::chrono::milliseconds minimum_idle,
    std::string start = "0-0",
    u64 count = 100);

  /// Await a RESP3 push. Exclusive; may wait indefinitely if the peer sends nothing.
  Result<Value> next_push();
  /// Take a queued push without I/O; an empty queue returns nullopt.
  Result<std::optional<Value>> take_push();

  /// Send TLS close_notify when encrypted, then close locally. No Redis QUIT or retry.
  Result<void> disconnect();

  /// Close immediately without a protocol exchange.
  Result<void> close() noexcept;
  /// Local state only, not a network liveness probe.
  bool open() const noexcept;

  /// Own the last server diagnostic, or nullopt; no network I/O.
  Result<std::optional<Failure>> last_failure() const;
};

} // namespace weave::redis
