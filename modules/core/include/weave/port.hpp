#pragma once

#include <cstdint>
#include <expected>
#include <string_view>
#include <system_error>

namespace weave {

/// Parse an entire unsigned decimal port in [0, 65535]; reject whitespace, signs and trailing characters.
/// Zero permits an OS-assigned local port. Borrows text only during the call; failure is invalid_argument.
[[nodiscard]] inline std::expected<std::uint16_t, std::error_code> parse_port(std::string_view text) noexcept
{
  std::uint32_t port = 0;
  auto valid = !text.empty();
  for (const auto character : text) {
    valid = valid && character >= '0' && character <= '9';
    if (!valid) {
      break;
    }

    port = port * 10 + static_cast<std::uint32_t>(character - '0');
    valid = port <= 65535;
  }

  if (!valid) {
    return std::unexpected(std::make_error_code(std::errc::invalid_argument));
  }
  return static_cast<std::uint16_t>(port);
}

} // namespace weave
