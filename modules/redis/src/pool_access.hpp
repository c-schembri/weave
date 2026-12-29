#pragma once

#include <weave/redis/connection.hpp>

namespace weave::redis::detail {

// Pool inventory never reaches into the transport or protocol engine.
// Named friend hook shared by the connection and pool implementations; never installed.
struct PoolAccess {
  static Result<void> configure(Options &options);
  static void enroll(Connection &connection) noexcept;
  static bool recycle(Connection &connection) noexcept;
  static Task<void> reset(Connection &connection, Password password);
};

} // namespace weave::redis::detail
