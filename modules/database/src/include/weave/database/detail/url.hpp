#pragma once

#include <weave/core/detail/number.hpp>
#include <weave/task.hpp>
#include <weave/database/url.hpp>
#include <openssl/crypto.h>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace weave::db::detail {

// For calls that take a URL: bad input fails the returned Task like any other connection error.
template <class T>
Task<T> failed(Error error)
{
  co_return std::unexpected(error);
}

// The decoded parts of a connection URL. Wipes the password; copy it out rather than moving it.
struct UrlParts {
  std::string scheme;
  std::string user;
  std::optional<std::string> password;
  std::string host;
  std::optional<u16> port;
  std::string path;
  std::vector<std::pair<std::string, std::string>> options;

  UrlParts() = default;
  UrlParts(const UrlParts &) = delete;

  ~UrlParts()
  {
    if (password) {
      OPENSSL_cleanse(password->data(), password->size());
    }
  }
};

inline int url_digit(char c) noexcept
{
  if (c >= '0' && c <= '9') {
    return c - '0';
  }
  const char lower = static_cast<char>(c | 0x20);
  return lower >= 'a' && lower <= 'f' ? lower - 'a' + 10 : -1;
}

// Decode into output, which reserves enough space first so that no copy of a secret is left behind.
inline bool url_decode(std::string_view text, std::string &output)
{
  output.clear();
  output.reserve(text.size());
  for (std::size_t index = 0; index < text.size(); ++index) {
    char c = text[index];
    if (c == '%') {
      if (text.size() - index < 3) {
        return false;
      }
      const int high = url_digit(text[index + 1]);
      const int low = url_digit(text[index + 2]);
      if (high < 0 || low < 0) {
        return false;
      }
      c = static_cast<char>(high * 16 + low);
      index += 2;
    }

    const auto byte = static_cast<unsigned char>(c);
    if (byte < 32 || byte == 127) {
      return false;
    }
    output.push_back(c);
  }
  return true;
}

// Split scheme://user:password@host:port/path?name=value. Strict: characters that would make the split
// ambiguous, such as '@' or '/' in a password, must be percent-encoded.
inline bool parse_url(std::string_view text, UrlParts &parts)
{
  const auto separator = text.find("://");
  if (separator == std::string_view::npos || text.find('#') != std::string_view::npos ||
    !url_decode(text.substr(0, separator), parts.scheme)) {
    return false;
  }
  text.remove_prefix(separator + 3);

  std::string_view query;
  if (const auto mark = text.find('?'); mark != std::string_view::npos) {
    query = text.substr(mark + 1);
    text = text.substr(0, mark);
  }
  if (const auto slash = text.find('/'); slash != std::string_view::npos) {
    const auto path = text.substr(slash + 1);
    if (path.find('/') != std::string_view::npos || !url_decode(path, parts.path)) {
      return false;
    }
    text = text.substr(0, slash);
  }

  if (const auto at = text.find('@'); at != std::string_view::npos) {
    const auto login = text.substr(0, at);
    text = text.substr(at + 1);
    const auto colon = login.find(':');
    if (!url_decode(login.substr(0, colon), parts.user)) {
      return false;
    }
    if (colon != std::string_view::npos && !url_decode(login.substr(colon + 1), parts.password.emplace())) {
      return false;
    }
  }

  std::string_view port;
  bool has_port = false;
  if (text.starts_with('[')) {
    const auto end = text.find(']');
    if (end == std::string_view::npos || (end + 1 != text.size() && text[end + 1] != ':')) {
      return false;
    }
    has_port = end + 1 != text.size();
    port = has_port ? text.substr(end + 2) : port;
    text = text.substr(1, end - 1);
  } else if (const auto colon = text.find(':'); colon != std::string_view::npos) {
    has_port = true;
    port = text.substr(colon + 1);
    text = text.substr(0, colon);
  }
  if (text.empty() || text.find_first_of("@[]") != std::string_view::npos || !url_decode(text, parts.host)) {
    return false;
  }
  if (has_port) {
    const auto error = weave::detail::parse_number(port, parts.port.emplace());
    if (error != std::errc{} || *parts.port == 0) {
      return false;
    }
  }

  while (!query.empty()) {
    const auto next = query.find('&');
    const auto field = query.substr(0, next);
    query = next == std::string_view::npos ? std::string_view() : query.substr(next + 1);
    const auto equals = field.find('=');
    auto &[name, value] = parts.options.emplace_back();
    if (equals == std::string_view::npos || !url_decode(field.substr(0, equals), name) ||
      !url_decode(field.substr(equals + 1), value)) {
      return false;
    }
  }
  return true;
}

} // namespace weave::db::detail
