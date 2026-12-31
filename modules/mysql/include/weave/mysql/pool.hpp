#pragma once

#include <weave/mysql/connection.hpp>
#include <weave/mysql/record.hpp>
#include <weave/database/pool.hpp>

namespace weave::mysql {

using PoolOptions = db::PoolOptions;
using PoolStats = db::PoolStats;
class PooledConnection;

/// Exclusive session inventory bound to its creating Context/work-stealing domain.
/// Return marks a session dirty; its next borrower waits for reset/validation before reuse.
class Pool {
  struct Impl;
  std::shared_ptr<Impl> impl_;
  friend class PooledConnection;
  explicit Pool(std::shared_ptr<Impl> impl) noexcept;
  static Task<Pool> create_impl(Options options, PoolOptions limits);
  static Task<PooledConnection> acquire_impl(std::shared_ptr<Impl> impl);
  static Task<PooledConnection> acquire_timed(std::shared_ptr<Impl> impl);
  static Task<ResultSet> execute_impl(
    Task<PooledConnection> acquiring,
    std::string sql,
    std::vector<Parameter> parameters);
  static Task<ResultSet> execute_impl(Task<PooledConnection> acquiring, std::string sql);

public:
  /// Own configuration before suspension (copy lvalues, transfer rvalues); retain it for replacement sessions.
  static Task<Pool> create(Options options, PoolOptions limits = {});
  /// Create a pool from a URL, with the same rules as mysql::connect(url).
  static Task<Pool> create(db::ConnectionUrl url, PoolOptions limits = {});
  Pool(Pool &&) noexcept;
  Pool(const Pool &) = delete;
  ~Pool();
  /// Wait for capacity, retaining pool state even if the handle is destroyed before this Task starts.
  Task<PooledConnection> acquire();

  /// Run one statement on a connection borrowed just for it. The pool's queries match Connection's and own their
  /// inputs and results, but each may use a different connection: to keep session state, stream rows or read
  /// last_failure(), acquire() one, and use transaction(pool, body) for a transaction.
  Task<ResultSet> execute(std::string sql);
  /// Run one statement with parameters built by params().
  Task<ResultSet> execute(std::string sql, std::vector<Parameter> parameters);

  /// Execute with values in order for each ?.
  template <class... Args>
    requires(sizeof...(Args) > 0 && (detail::Bindable<Args> && ...))
  Task<ResultSet> execute(std::string sql, Args &&...args)
  {
    return execute(std::move(sql), params(std::forward<Args>(args)...));
  }

  /// Decode exactly one row into an owning record.
  template <class T, class... Args>
  Task<T> query_one(std::string sql, Args &&...args)
  {
    static_assert(!detail::decodable<T>, "Use scalar<T> for a single column");
    return detail::decode_single<T, false>(execute(std::move(sql), params(std::forward<Args>(args)...)));
  }

  /// Like query_one, but no rows returns nullopt.
  template <class T, class... Args>
  Task<std::optional<T>> query_optional(std::string sql, Args &&...args)
  {
    return detail::decode_single<T, true>(execute(std::move(sql), params(std::forward<Args>(args)...)));
  }

  /// Decode every row into a vector, which may be empty.
  template <class T, class... Args>
  Task<std::vector<T>> query_all(std::string sql, Args &&...args)
  {
    return detail::decode_all<T>(execute(std::move(sql), params(std::forward<Args>(args)...)));
  }

  /// Decode exactly one row with exactly one column.
  template <class T, class... Args>
  Task<T> scalar(std::string sql, Args &&...args)
  {
    static_assert(detail::owning_column<T>, "A scalar must be an owning value");
    return detail::decode_single<T, false>(execute(std::move(sql), params(std::forward<Args>(args)...)));
  }

  /// Reject/wake acquisitions and retire idle sessions. Borrowers drain independently; this does not join.
  void close() noexcept;
  /// Thread-safe occupancy/turnover snapshot, not an admission guarantee.
  PoolStats stats() const noexcept;
};

/// Move-only exclusive checkout. Destroy/release on compatible execution after all method Tasks,
/// Statement handles and unfinished RowStreams are gone; violating that lifetime contract is fatal.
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
  /// Return for pool-managed reset; empties the lease. Destruction does the same.
  void release() noexcept;
  /// Retire instead of reusing; empties the lease.
  void discard() noexcept;
};

} // namespace weave::mysql
