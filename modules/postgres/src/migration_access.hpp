#pragma once

#include <weave/postgres/connection.hpp>

namespace weave::pg::detail {

// Retain the existing deferred-Task lifetime lease without exposing it in the public migration API.
struct MigrationAccess {
  using Borrow = Connection::Borrow;
  static Borrow borrow(Connection &connection) noexcept;
  static Result<u32> server_version(Connection &connection) noexcept;
  static Result<Failure> failure(Connection &connection);
  // Swap in a command timeout and return the previous one.
  static std::chrono::milliseconds command_timeout(Connection &connection, std::chrono::milliseconds timeout) noexcept;
};

} // namespace weave::pg::detail
