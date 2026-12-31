#pragma once

#include <weave/redis/connection.hpp>
#include <weave/database/pool.hpp>

namespace weave::redis {

using PoolOptions = db::PoolOptions;
using PoolStats = db::PoolStats;
class PooledConnection;

/// Exclusive session inventory bound to its creating Context/work-stealing domain.
/// Return marks a session dirty; its next borrower waits for RESET, AUTH, HELLO and SELECT as configured.
/// Reuse requires Redis 6.2+ with RESET permission. No application command retries or background health reader.
class Pool {
  struct Impl;
  std::shared_ptr<Impl> impl_;
  friend class PooledConnection;
  explicit Pool(std::shared_ptr<Impl> impl) noexcept;
  static Task<Pool> create_impl(Options options, PoolOptions limits);
  static Task<PooledConnection> acquire_impl(std::shared_ptr<Impl> impl);
  static Task<PooledConnection> acquire_timed(std::shared_ptr<Impl> impl);
  template <class T, class F>
  static Task<T> run(Task<PooledConnection> acquiring, F command, bool dirty);

public:
  /// Own configuration before suspension (copy lvalues, transfer rvalues); retain credentials for reset/replacement.
  /// Validate even when min_connections is zero. Prewarming uses each connection's connect_timeout.
  static Task<Pool> create(Options options, PoolOptions limits = {});
  /// Create a pool from a URL, with the same rules as redis::connect(url).
  static Task<Pool> create(db::ConnectionUrl url, PoolOptions limits = {});
  Pool(Pool &&) noexcept;
  Pool(const Pool &) = delete;
  ~Pool();
  /// Wait, connect/reset and publish under one acquire_timeout; retain state even if this handle is destroyed.
  /// Failure/cancellation retires a selected transport before refunding capacity; no implicit acquisition retry.
  Task<PooledConnection> acquire();

  /// Run one command on a connection borrowed just for it. The pool's commands match Connection's and own their
  /// inputs and results. For consumer groups, blocking reads, last_failure() or several commands that must share a
  /// connection, use acquire().
  Task<Value> execute(std::vector<std::string> arguments);
  Task<std::vector<Value>> pipeline(std::vector<Command> commands);
  Task<Value> transaction(std::vector<Command> commands);

  Task<std::optional<std::string>> get(std::string key);
  Task<void> set(std::string key, std::string value);
  Task<bool> set(std::string key, std::string value, SetOptions options);
  Task<i64> del(std::vector<std::string> keys);
  Task<i64> exists(std::vector<std::string> keys);
  Task<i64> increment(std::string key, i64 amount = 1);
  Task<bool> expire(std::string key, std::chrono::seconds lifetime);
  Task<i64> ttl(std::string key);
  Task<std::vector<std::optional<std::string>>> mget(std::vector<std::string> keys);
  Task<void> mset(Fields values);
  Task<ScanPage> scan(std::string cursor = "0", ScanOptions options = {});

  Task<std::optional<std::string>> hget(std::string key, std::string field);
  Task<i64> hset(std::string key, Fields fields);
  Task<Fields> hgetall(std::string key);
  Task<i64> hdel(std::string key, std::vector<std::string> fields);

  Task<i64> lpush(std::string key, std::vector<std::string> values);
  Task<i64> rpush(std::string key, std::vector<std::string> values);
  Task<std::vector<std::string>> lrange(std::string key, i64 first, i64 last);

  Task<i64> sadd(std::string key, std::vector<std::string> members);
  Task<i64> srem(std::string key, std::vector<std::string> members);
  Task<std::vector<std::string>> smembers(std::string key);

  Task<i64> zadd(std::string key, std::vector<ScoredMember> members);
  Task<std::vector<std::string>> zrange(std::string key, i64 first, i64 last);
  Task<std::optional<f64>> zscore(std::string key, std::string member);

  Task<i64> publish(std::string channel, std::string payload);
  Task<std::string> xadd(std::string key, Fields fields, StreamAddOptions options = {});

  /// Reject/wake acquisitions and retire idle sessions. Borrowers drain independently; this does not join.
  void close() noexcept;
  /// Thread-safe occupancy/turnover snapshot, not an admission guarantee.
  PoolStats stats() const noexcept;
};

/// Move-only exclusive checkout. Destroy/release on compatible execution after all deferred/active method Tasks
/// are gone; violating that lifetime contract is fatal. The underlying Connection cannot be moved out.
class [[nodiscard]] PooledConnection {
  struct Entry;
  std::unique_ptr<Entry> entry_;
  std::shared_ptr<Pool::Impl> pool_;
  friend class Pool;
  PooledConnection(std::unique_ptr<Entry> entry, std::shared_ptr<Pool::Impl> pool) noexcept;
  void return_connection(bool discard, bool dirty = true) noexcept;

public:
  PooledConnection(PooledConnection &&) noexcept;
  PooledConnection &operator=(PooledConnection &&) noexcept;
  PooledConnection(const PooledConnection &) = delete;
  ~PooledConnection();
  /// Borrow the session only for this checkout; neither member transfers ownership.
  Connection &operator*() const noexcept;
  Connection *operator->() const noexcept;
  /// Return for RESET, reauthentication and protocol/database restoration before reuse; empties the lease.
  void release() noexcept;
  /// Retire instead of reusing; empties the lease.
  void discard() noexcept;
};

} // namespace weave::redis
