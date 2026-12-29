#pragma once

#include <weave/redis/connection.hpp>
#include <weave/redis/server.hpp>
#include <tuple>

namespace weave::redis {

/// Sentinel endpoints, named service and separate immutable Sentinel/data connection policies.
/// host/port in both policies are discovery placeholders, replaced by the selected endpoint.
struct SentinelOptions {
  std::vector<Server> sentinels{{"127.0.0.1", 26379}};
  std::string service;
  Options sentinel{.connect_timeout = std::chrono::milliseconds{500}};
  Options connection{.connect_timeout = std::chrono::milliseconds{2000}};
  /// One positive budget for all attempts, ROLE checks and stale-primary waits.
  std::chrono::milliseconds discovery_timeout{10000};
  /// Positive cooperative delay between rounds that found stale or unavailable data servers.
  std::chrono::milliseconds retry_interval{100};
  std::size_t max_sentinels = 32;
  /// Opt-in SENTINEL SENTINELS discovery; requires permission and validates the entire list before merging it.
  bool discover_sentinels = false;
};

/// Serialized primary client on its creating Context/work-stealing domain. No background lookup or application retry.
/// All command families use the ordinary Connection engine; lazy Tasks own inputs and borrow this client immediately.
/// Discovery verifies ROLE before exposing a new connection. After a transport/READONLY failure, only a later explicit
/// call rediscovers the service. Deferred calls use the primary current when they execute, not when constructed.
class Sentinel {
  struct Impl;
  std::unique_ptr<Impl> impl_;
  explicit Sentinel(std::unique_ptr<Impl> impl) noexcept;

  struct Borrow {
    Impl *impl;
    explicit Borrow(Sentinel &client) noexcept;
    Borrow(Borrow &&other) noexcept;
    Borrow(const Borrow &) = delete;
    ~Borrow();
  };

  static Task<Sentinel> establish(SentinelOptions options);
  template <class T, class... Args>
  static Task<T> call_impl(
    Borrow borrow,
    Task<T> (Connection::*method)(Args...),
    std::tuple<Args...> arguments,
    Result<void> preflight = {});
  static Task<void> refresh_impl(Borrow borrow);
  static Task<void> disconnect_impl(Borrow borrow);

public:
  /// Own all configuration before suspension; discover and authenticate a primary under one discovery_timeout.
  /// Sentinel/data TLS and credentials are separate. Authentication rejection, TLS verification and protocol errors
  /// are terminal; unavailable endpoints and ROLE-confirmed stale primaries may try another configured Sentinel.
  static Task<Sentinel> connect(SentinelOptions options);
  /// Transfer an idle client only; outstanding deferred/active Tasks make movement a contract violation.
  Sentinel(Sentinel &&) noexcept;
  Sentinel(const Sentinel &) = delete;
  /// Close locally. Borrowed Tasks must already be drained.
  ~Sentinel();
  /// Own raw arguments now; session controls are rejected. Never replay after transport loss.
  Task<Value> execute(Command arguments);
  /// Own a bounded duplex batch; keep ordered server errors as Values. No implicit retry.
  Task<std::vector<Value>> pipeline(std::vector<Command> commands);
  /// Run one explicit MULTI/EXEC operation on one verified connection; no automatic retry or ACK.
  Task<Value> transaction(std::vector<Command> commands);
  /// PING the verified primary and require PONG.
  Task<void> ping();
  /// GET an owning binary value; nullopt means absent.
  Task<std::optional<std::string>> get(std::string key);
  /// Own key/value now and perform unconditional SET.
  Task<void> set(std::string key, std::string value);
  /// Conditional/expiring SET; false means the NX/XX condition was not met.
  Task<bool> set(std::string key, std::string value, SetOptions options);

  /// DEL one or more owned keys.
  Task<i64> del(std::vector<std::string> keys);
  /// EXISTS count, preserving repeated-key semantics.
  Task<i64> exists(std::vector<std::string> keys);
  /// INCRBY an exact signed amount.
  Task<i64> increment(std::string key, i64 amount = 1);
  /// EXPIRE in seconds; nonpositive durations request deletion.
  Task<bool> expire(std::string key, std::chrono::seconds lifetime);
  /// TTL seconds, including native -1/-2 sentinels.
  Task<i64> ttl(std::string key);
  /// MGET in input order; nullopt differs from a present empty string.
  Task<std::vector<std::optional<std::string>>> mget(std::vector<std::string> keys);
  /// MSET one or more owning key/value pairs.
  Task<void> mset(Fields values);

  /// HGET an owning field value, or nullopt.
  Task<std::optional<std::string>> hget(std::string key, std::string field);
  /// HSET fields and return the addition count.
  Task<i64> hset(std::string key, Fields fields);
  /// HGETALL owning ordered pairs from RESP2/RESP3.
  Task<Fields> hgetall(std::string key);
  /// HDEL fields and return the removal count.
  Task<i64> hdel(std::string key, std::vector<std::string> fields);

  /// LPUSH values with native insertion order.
  Task<i64> lpush(std::string key, std::vector<std::string> values);
  /// RPUSH values and return the resulting length.
  Task<i64> rpush(std::string key, std::vector<std::string> values);
  /// LRANGE with inclusive signed indexes.
  Task<std::vector<std::string>> lrange(std::string key, i64 first, i64 last);

  /// SADD members and return the addition count.
  Task<i64> sadd(std::string key, std::vector<std::string> members);
  /// SREM members and return the removal count.
  Task<i64> srem(std::string key, std::vector<std::string> members);
  /// SMEMBERS with server-defined ordering.
  Task<std::vector<std::string>> smembers(std::string key);

  /// ZADD round-trip double scores; NaN is rejected locally.
  Task<i64> zadd(std::string key, std::vector<ScoredMember> members);
  /// ZRANGE by inclusive signed ranks.
  Task<std::vector<std::string>> zrange(std::string key, i64 first, i64 last);
  /// ZSCORE with exact null/NaN distinction and preserved infinities.
  Task<std::optional<f64>> zscore(std::string key, std::string member);

  /// SCAN one owning page; continue until cursor is zero.
  Task<ScanPage> scan(std::string cursor = "0", ScanOptions options = {});

  /// PUBLISH a binary-safe payload; the count is not processing acknowledgement.
  Task<i64> publish(std::string channel, std::string payload);
  /// SPUBLISH on Redis 7+, without automatic routing.
  Task<i64> spublish(std::string channel, std::string payload);

  /// XADD fields and return the exact generated ID.
  Task<std::string> xadd(std::string key, Fields fields, StreamAddOptions options = {});
  /// XRANGE owned entries; count zero omits COUNT.
  Task<std::vector<StreamEntry>> xrange(
    std::string key,
    std::string first = "-",
    std::string last = "+",
    u64 count = 0);
  /// XREAD owned results; BLOCK zero may wait indefinitely.
  Task<std::vector<StreamRead>> xread(std::vector<StreamOffset> streams, StreamReadOptions options = {});
  /// XGROUP CREATE, optionally creating the stream.
  Task<void> xgroup_create(std::string key, std::string group, std::string id = "$", bool make_stream = false);
  /// XREADGROUP with explicit pending/NOACK semantics; no implicit acknowledgement.
  Task<std::vector<StreamRead>> xreadgroup(
    std::string group,
    std::string consumer,
    std::vector<StreamOffset> streams,
    StreamReadOptions options = {});
  /// XACK explicitly supplied pending IDs.
  Task<i64> xack(std::string key, std::string group, std::vector<std::string> ids);
  /// XDEL supplied stream IDs.
  Task<i64> xdel(std::string key, std::vector<std::string> ids);
  /// XLEN of one stream.
  Task<i64> xlen(std::string key);
  /// XPENDING owning summary without changing delivery ownership.
  Task<PendingSummary> xpending(std::string key, std::string group);
  /// XAUTOCLAIM on Redis 6.2+; transfers ownership without acknowledgement.
  Task<AutoClaim> xautoclaim(
    std::string key,
    std::string group,
    std::string consumer,
    std::chrono::milliseconds minimum_idle,
    std::string start = "0-0",
    u64 count = 100);
  /// Wait for an owning RESP3 push; exclusive, with no background reader.
  Task<Value> next_push();
  /// Force fresh discovery. Retire the old transport before starting; failure leaves discovery required.
  /// Never replays user commands. Uses discovery_timeout, with no background subscription or polling.
  Task<void> refresh();

  /// Own the last verified primary address, or nullopt. This is history, not proof it remains primary.
  Result<std::optional<Server>> primary() const;
  /// Own the bounded configured/discovered Sentinel list in current preference order.
  Result<std::vector<Server>> sentinels() const;
  /// Synchronously take a queued push from the current data connection, without I/O or rediscovery.
  Result<std::optional<Value>> take_push();

  /// Send TLS close_notify on the data connection, then permanently close this client.
  Task<void> disconnect();
  /// Permanently close locally when idle; deferred Tasks later observe closed.
  Result<void> close() noexcept;
  /// Local client admission state, not the health or role of its last primary.
  bool open() const noexcept;

  /// Own the last server diagnostic observed by a failed operation; busy during protocol work.
  Result<std::optional<Failure>> last_failure() const;
};

/// Caller-thread facade over the same Sentinel engine, with a private Context and no helper thread.
/// Call outside a running Context on one coordinated thread; results own their data.
class BlockingSentinel {
  struct Driver;
  std::unique_ptr<Driver> driver_;
  explicit BlockingSentinel(std::unique_ptr<Driver> driver) noexcept;

public:
  /// Discover and authenticate a primary before returning, copying/moving the owned configuration.
  static Result<BlockingSentinel> connect(SentinelOptions options);
  BlockingSentinel(BlockingSentinel &&) noexcept;
  BlockingSentinel(const BlockingSentinel &) = delete;
  /// Close locally; no network exchange.
  ~BlockingSentinel();
  /// Own raw arguments now; session controls are rejected. Never replay after transport loss.
  Result<Value> execute(Command arguments);
  /// Own a bounded duplex batch; keep ordered server errors as Values. No implicit retry.
  Result<std::vector<Value>> pipeline(std::vector<Command> commands);
  /// Run one explicit MULTI/EXEC operation on one verified connection; no automatic retry or ACK.
  Result<Value> transaction(std::vector<Command> commands);
  /// PING the verified primary and require PONG.
  Result<void> ping();
  /// GET an owning binary value; nullopt means absent.
  Result<std::optional<std::string>> get(std::string key);
  /// Own key/value now and perform unconditional SET.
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
  /// Wait for an owning RESP3 push; exclusive, with no background reader.
  Result<Value> next_push();

  /// Explicitly rediscover and verify a primary without replaying application commands.
  Result<void> refresh();

  /// Own the last verified address, not a liveness or leadership guarantee.
  Result<std::optional<Server>> primary() const;
  /// Own the current bounded Sentinel preference list.
  Result<std::vector<Server>> sentinels() const;
  /// Take a queued push without network I/O or discovery.
  Result<std::optional<Value>> take_push();

  /// Send TLS close_notify and permanently close the client.
  Result<void> disconnect();
  /// Permanently close locally when idle.
  Result<void> close() noexcept;
  /// Local admission state only.
  bool open() const noexcept;

  /// Own the last server diagnostic.
  Result<std::optional<Failure>> last_failure() const;
};

} // namespace weave::redis
