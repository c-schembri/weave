#pragma once

#include <string>
#include <string_view>

namespace weave::db {

/// Where to connect, written as a URL such as "mysql://user:password@host:3306/database".
/// Borrows the text only during the call it is passed to. A null pointer, as std::getenv returns for a missing
/// variable, counts as empty and fails that call instead of crashing.
class ConnectionUrl {
  std::string_view text_;

public:
  ConnectionUrl(const char *text) noexcept : text_(text ? std::string_view(text) : std::string_view())
  {
  }

  ConnectionUrl(std::string_view text) noexcept : text_(text)
  {
  }

  ConnectionUrl(const std::string &text) noexcept : text_(text)
  {
  }

  std::string_view text() const noexcept
  {
    return text_;
  }
};

} // namespace weave::db
