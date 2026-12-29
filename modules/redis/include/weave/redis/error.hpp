#pragma once

#include <weave/task.hpp>

namespace weave::redis {

/// Client failures. Transport/TLS errors retain their native categories; server errors have last_failure() detail.
enum class ClientError {
  invalid_options = 1,
  invalid_command,
  unsupported,
  protocol,
  resource_limit,
  tls_required,
  closed,
  busy,
  server_error,
  cross_slot,
  redirection_limit,
  sentinel_unreachable,
  unknown_service
};

/// Convert a Redis client failure to its stable error category.
std::error_code make_error_code(ClientError error) noexcept;

} // namespace weave::redis

template <>
struct std::is_error_code_enum<weave::redis::ClientError> : std::true_type {};
