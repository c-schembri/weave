#pragma once

#include <weave/postgres/pool.hpp>
#include <concepts>
#include <type_traits>

namespace weave::pg {

/// Isolation requested when a transaction starts. session_default keeps the connection's own setting.
enum class Isolation {
  session_default,
  read_committed,
  repeatable_read,
  serializable
};

/// Settings applied when transaction() starts one.
struct TransactionOptions {
  Isolation isolation = Isolation::session_default;
  bool read_only = false;
};

namespace detail {

struct TransactionAccess {
  static Task<void> begin(Connection &connection, TransactionOptions options);
  static Task<void> commit(Connection &connection);
  static Task<void> rollback(Connection &connection);

private:
  static Task<void> start(Connection &connection, TransactionOptions options, Connection::Borrow borrow);
  static Failure failure(const Connection &connection);
  static void restore(Connection &connection, Failure failure);
};

template <class F>
concept TransactionBody = std::is_nothrow_move_constructible_v<F> && requires(F &body, Connection &connection) {
  typename std::invoke_result_t<F &, Connection &>::value_type;
  requires std::same_as<
    std::invoke_result_t<F &, Connection &>,
    Task<typename std::invoke_result_t<F &, Connection &>::value_type>>;
};

// The BEGIN Task owns the session lease until it runs. The frame owns the body through cleanup.
template <class T, class F>
Task<T> run_transaction(Connection &connection, Task<void> begin, F body)
{
  co_await std::move(begin);
  auto result = co_await as_result(weave::detail::invoke(body, connection));
  if (result) {
    auto committed = co_await as_result(TransactionAccess::commit(connection));
    if (!committed) {
      result = std::unexpected(committed.error());
    }
  }

  if (!result) {
    auto rollback = TransactionAccess::rollback(connection);
    weave::detail::TaskAccess::bind(rollback, {});
    co_await std::move(rollback);
    co_await fail(result.error());
  }
  if constexpr (!std::is_void_v<T>) {
    co_return std::move(*result);
  }
}

} // namespace detail

/// Run body inside a transaction: commit when it succeeds, roll back when it fails, and return its value.
/// body takes a Connection & and returns a Task. It is owned until the transaction ends, so a coroutine
/// lambda is safe; anything it captures by reference must still outlive the call.
/// The body's failure is returned unchanged and last_error() keeps its server message. Cancellation also
/// rolls back. If the rollback itself fails, the connection is closed, which ends the transaction too.
/// The transaction is not retried. If COMMIT is cancelled or the connection is lost while it runs, the
/// result is unknown.
/// Fails with Error::transaction_state when one is already open (this doesn't nest) or when the body ended
/// it. A body that ignores an SQL error still rolls back, with in_failed_sql_transaction (25P02).
template <class F>
  requires detail::TransactionBody<std::decay_t<F>>
auto transaction(Connection &connection, F &&body, TransactionOptions options = {})
{
  using Body = std::decay_t<F>;
  using Value = typename std::invoke_result_t<Body &, Connection &>::value_type;
  return detail::run_transaction<Value, Body>(
    connection,
    detail::TransactionAccess::begin(connection, options),
    std::forward<F>(body));
}

namespace detail {

template <class T, class F>
Task<T> run_pooled_transaction(Task<PooledConnection> acquiring, F body, TransactionOptions options)
{
  auto connection = co_await std::move(acquiring);
  co_return co_await transaction(*connection, std::move(body), options);
}

} // namespace detail

/// Run body inside a transaction on a connection borrowed from the pool until it ends. Otherwise like
/// transaction(connection, body). Acquire a connection yourself if you need last_error() after a failure.
template <class F>
  requires detail::TransactionBody<std::decay_t<F>>
auto transaction(Pool &pool, F &&body, TransactionOptions options = {})
{
  using Body = std::decay_t<F>;
  using Value = typename std::invoke_result_t<Body &, Connection &>::value_type;
  return detail::run_pooled_transaction<Value, Body>(pool.acquire(), std::forward<F>(body), options);
}

} // namespace weave::pg
