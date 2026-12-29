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

public:
  /// Own configuration before suspension (copy lvalues, transfer rvalues); retain credentials for reset/replacement.
  /// Validate even when min_connections is zero. Prewarming uses each connection's connect_timeout.
  static Task<Pool> create(Options options, PoolOptions limits = {});
  Pool(Pool &&) noexcept;
  Pool(const Pool &) = delete;
  ~Pool();
  /// Wait, connect/reset and publish under one acquire_timeout; retain state even if this handle is destroyed.
  /// Failure/cancellation retires a selected transport before refunding capacity; no implicit acquisition retry.
  Task<PooledConnection> acquire();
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
  void return_connection(bool discard) noexcept;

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
