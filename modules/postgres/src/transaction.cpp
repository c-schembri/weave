#include <weave/postgres/transaction.hpp>
#include <weave/timer.hpp>

namespace weave::pg {

namespace {

constexpr std::chrono::seconds rollback_timeout{5};

Result<std::string> begin_statement(TransactionOptions options)
{
  std::string sql = "BEGIN";
  switch (options.isolation) {
  case Isolation::session_default:
    break;
  case Isolation::read_committed:
    sql += " ISOLATION LEVEL READ COMMITTED";
    break;
  case Isolation::repeatable_read:
    sql += " ISOLATION LEVEL REPEATABLE READ";
    break;
  case Isolation::serializable:
    sql += " ISOLATION LEVEL SERIALIZABLE";
    break;
  default:
    return std::unexpected(std::make_error_code(std::errc::invalid_argument));
  }
  if (options.read_only) {
    sql += " READ ONLY";
  }
  return sql;
}

} // namespace

Task<void> detail::TransactionAccess::begin(Connection &connection, TransactionOptions options)
{
  return start(connection, options, Connection::Borrow{connection});
}

Task<void> detail::TransactionAccess::start(
  Connection &connection,
  TransactionOptions options,
  [[maybe_unused]] Connection::Borrow borrow)
{
  auto sql = co_await unwrap(begin_statement(options));
  if (!connection.open()) {
    co_await fail(Error::closed);
  }
  if (connection.transaction() == Transaction::in_progress) {
    co_await fail(Error::busy);
  }
  if (connection.transaction() != Transaction::idle) {
    co_await fail(Error::transaction_state);
  }
  co_await connection.execute(std::move(sql));
}

Task<void> detail::TransactionAccess::commit(Connection &connection)
{
  if (!connection.open()) {
    co_await fail(Error::closed);
  }
  if (connection.transaction() == Transaction::failed) {
    co_await fail(sql_error("25P02"));
  }
  if (connection.transaction() != Transaction::active) {
    co_await fail(Error::transaction_state);
  }

  auto result = co_await connection.execute("COMMIT");
  if (std::string_view{result.command} != "COMMIT") {
    co_await fail(sql_error("25P02"));
  }
}

Task<void> detail::TransactionAccess::rollback(Connection &connection)
{
  if (!connection.open() || connection.transaction() == Transaction::idle) {
    co_return;
  }

  // Keep the body's server message available to the caller after ROLLBACK succeeds.
  auto saved = failure(connection);
  bool completed = false;
  if (connection.transaction() != Transaction::in_progress) {
    auto result = co_await as_result(timeout(rollback_timeout, connection.execute("ROLLBACK")));
    completed = result && connection.transaction() == Transaction::idle;
  }
  if (!completed) {
    static_cast<void>(connection.close());
  }
  restore(connection, std::move(saved));
}

} // namespace weave::pg
