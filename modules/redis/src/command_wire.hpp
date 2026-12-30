#pragma once

#include <weave/redis/connection.hpp>
#include <array>
#include <span>

namespace weave::redis::detail {

inline bool equal_command(std::string_view value, std::string_view expected)
{
  if (value.size() != expected.size()) {
    return false;
  }

  for (std::size_t index = 0; index < value.size(); ++index) {
    auto letter = value[index];
    if (letter >= 'a' && letter <= 'z') {
      letter = static_cast<char>(letter - 'a' + 'A');
    }
    if (letter != expected[index]) {
      return false;
    }
  }

  return true;
}

inline Result<void> validate_command(std::span<const std::string> arguments)
{
  if (arguments.empty() || arguments.front().empty()) {
    return std::unexpected(make_error_code(ClientError::invalid_command));
  }

  constexpr std::array blocked{
    "AUTH",
    "HELLO",
    "RESET",
    "CLIENT",
    "SUBSCRIBE",
    "PSUBSCRIBE",
    "SSUBSCRIBE",
    "UNSUBSCRIBE",
    "PUNSUBSCRIBE",
    "SUNSUBSCRIBE",
    "MONITOR",
    "SYNC",
    "PSYNC",
    "REPLCONF",
    "SHUTDOWN",
    "QUIT"};
  for (auto command : blocked) {
    if (equal_command(arguments.front(), command)) {
      return std::unexpected(make_error_code(ClientError::unsupported));
    }
  }

  return {};
}

inline Result<void> validate_managed_command(std::span<const std::string> arguments)
{
  if (auto checked = validate_command(arguments); !checked) {
    return checked;
  }

  constexpr std::array controls{
    "SELECT",
    "MULTI",
    "EXEC",
    "DISCARD",
    "WATCH",
    "UNWATCH",
    "ASKING",
    "READONLY",
    "READWRITE",
    "RESET",
    "SWAPDB"};
  for (auto control : controls) {
    if (equal_command(arguments.front(), control)) {
      return std::unexpected(make_error_code(ClientError::unsupported));
    }
  }

  return {};
}

inline Result<std::size_t> request_size(std::span<const std::string_view> arguments, const Options &options)
{
  if (arguments.size() > options.max_arguments) {
    return std::unexpected(make_error_code(ClientError::resource_limit));
  }

  std::size_t size = 1 + std::to_string(arguments.size()).size() + 2;
  if (size > options.max_request_bytes) {
    return std::unexpected(make_error_code(ClientError::resource_limit));
  }

  for (auto argument : arguments) {
    const auto header = 1 + std::to_string(argument.size()).size() + 4;
    if (header > options.max_request_bytes - size || argument.size() > options.max_request_bytes - size - header) {
      return std::unexpected(make_error_code(ClientError::resource_limit));
    }

    size += header + argument.size();
  }

  return size;
}

} // namespace weave::redis::detail
