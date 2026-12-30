#include "internal.hpp"
#include <algorithm>

namespace weave::http {
namespace {

// Adapted from cpp-httplib v0.25.0 FormDataParser, parse_header and
// parse_disposition_params (MIT, httplib-LICENSE). Keep a bounded suffix
// between reads, reject ambiguous parameters and don't URL-decode metadata.
const auto malformed = std::unexpected(std::make_error_code(std::errc::invalid_argument));
const auto overflow = std::unexpected(std::make_error_code(std::errc::message_size));

std::string_view trim(std::string_view s)
{
  auto first = s.find_first_not_of(" \t");
  return first == s.npos ? std::string_view{} : s.substr(first, s.find_last_not_of(" \t") - first + 1);
}

bool printable(std::string_view s)
{
  return std::ranges::all_of(s, [](unsigned char c) {
    return c >= 32 && c != 127;
  });
}

template <class F>
bool parameters(std::string_view s, std::string_view expected, F accept)
{
  auto end = s.find(';');
  if (end == s.npos || !detail::equal(trim(s.substr(0, end)), expected)) {
    return false;
  }
  s.remove_prefix(end);
  while (!s.empty()) {
    if (!s.starts_with(';')) {
      return false;
    }
    s.remove_prefix(1);
    auto eq = s.find_first_of("=;");
    if (eq == s.npos || s[eq] != '=') {
      return false;
    }
    auto key = trim(s.substr(0, eq));
    if (!detail::valid_token(key)) {
      return false;
    }
    s = trim(s.substr(eq + 1));
    std::string_view value;
    if (s.starts_with('"')) {
      s.remove_prefix(1);
      auto quote = s.find('"');
      if (quote == s.npos) {
        return false;
      }
      value = s.substr(0, quote);
      s = trim(s.substr(quote + 1));
    } else {
      auto next = s.find(';');
      value = trim(s.substr(0, next));
      if (value.empty() || value.find_first_of(" \t\"") != value.npos) {
        return false;
      }
      s = next == s.npos ? std::string_view{} : s.substr(next);
    }
    if (!printable(value) || value.contains('\\') || !accept(key, value)) {
      return false;
    }
  }
  return true;
}

struct FormDataParser {
  enum class Phase {
    initial,
    headers,
    body,
    boundary,
    done
  };
  Phase phase = Phase::initial;
  MultipartLimits limits;
  std::size_t remaining;
  std::string delimiter;
  std::string pending;
  std::vector<Part> parts;
  bool disposition = false;

  explicit FormDataParser(MultipartLimits bounds) : limits(bounds), remaining(0)
  {
  }

  bool start(const Headers &fields)
  {
    for (const auto &[key, value] : fields) {
      if (!detail::equal(key, "content-type")) {
        continue;
      }
      if (!delimiter.empty()) {
        return false;
      }
      if (!parameters(
            value,
            "multipart/form-data",
            [&](auto name, auto boundary) {
              if (!detail::equal(name, "boundary")) {
                return true;
              }
              if (!delimiter.empty() || boundary.empty() || boundary.size() > 70 || boundary.ends_with(' ') ||
                boundary.find_first_not_of(
                  "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ'()+_,-./:=? ") != boundary.npos) {
                return false;
              }
              delimiter = "\r\n--";
              delimiter += boundary;
              return true;
            }) ||
        delimiter.empty()) {
        return false;
      }
    }
    return !delimiter.empty();
  }

  bool field(std::string_view line)
  {
    auto colon = line.find(':');
    auto key = line.substr(0, colon);
    if (colon == line.npos || !detail::valid_token(key)) {
      return false;
    }
    auto value = trim(line.substr(colon + 1));
    auto &part = parts.back();
    if (detail::equal(key, "content-type")) {
      if (!part.content_type.empty() || value.empty() || !printable(value)) {
        return false;
      }
      part.content_type = value;
      return true;
    }
    if (!detail::equal(key, "content-disposition")) {
      return printable(value) && !detail::equal(key, "content-transfer-encoding");
    }
    if (disposition) {
      return false;
    }
    bool file = false;
    return parameters(
             value,
             "form-data",
             [&](auto name, auto text) {
               if (detail::equal(name, "name")) {
                 if (disposition) {
                   return false;
                 }
                 disposition = true;
                 part.name = text;
               } else if (detail::equal(name, "filename")) {
                 if (file) {
                   return false;
                 }
                 file = true;
                 part.filename = text;
               } else if (detail::equal(name, "filename*")) {
                 return false;
               }
               return true;
             }) &&
      disposition;
  }

  Result<void> feed(std::string_view bytes)
  {
    if (bytes.size() > limits.bytes) {
      return overflow;
    }
    limits.bytes -= bytes.size();
    pending.append(bytes);
    std::string_view input = pending;
    while (!input.empty()) {
      if (phase == Phase::initial) {
        auto prefix = std::string_view(delimiter).substr(2);
        if (input.size() < prefix.size()) {
          break;
        }
        if (!input.starts_with(prefix)) {
          return malformed;
        }
        input.remove_prefix(prefix.size());
        phase = Phase::boundary;
      } else if (phase == Phase::boundary) {
        if (input.size() < 2) {
          break;
        }
        if (input.starts_with("--") && !parts.empty()) {
          phase = Phase::done;
        } else if (input.starts_with("\r\n")) {
          if (parts.size() == limits.parts) {
            return overflow;
          }
          parts.emplace_back();
          disposition = false;
          remaining = limits.header_bytes;
          phase = Phase::headers;
        } else {
          return malformed;
        }
        input.remove_prefix(2);
      } else if (phase == Phase::headers) {
        auto end = input.find("\r\n");
        if (end == input.npos) {
          if (input.size() >= remaining) {
            return overflow;
          }
          break;
        }
        if (end + 2 > remaining) {
          return overflow;
        }
        remaining -= end + 2;
        if (!end) {
          if (!disposition) {
            return malformed;
          }
          phase = Phase::body;
        } else if (!field(input.substr(0, end))) {
          return malformed;
        }
        input.remove_prefix(end + 2);
      } else if (phase == Phase::body) {
        auto pos = input.find(delimiter);
        if (pos == input.npos) {
          auto count = input.size() - std::min(input.size(), delimiter.size() - 1);
          parts.back().data.append(input.substr(0, count));
          input.remove_prefix(count);
          break;
        }
        parts.back().data.append(input.substr(0, pos));
        input.remove_prefix(pos + delimiter.size());
        phase = Phase::boundary;
      } else {
        if (!std::string_view("\r\n").starts_with(input)) {
          return malformed;
        }
        break;
      }
    }
    pending.erase(0, pending.size() - input.size());
    return {};
  }

  Result<std::vector<Part>> finish()
  {
    if (phase != Phase::done || (!pending.empty() && pending != "\r\n")) {
      return malformed;
    }
    return std::move(parts);
  }
};

} // namespace

Result<std::vector<Part>> parse_multipart(const Request &request, MultipartLimits limits)
{
  FormDataParser parser(limits);
  if (request.source || !parser.start(request.headers)) {
    return malformed;
  }
  std::string_view bytes = request.body;
  if (bytes.size() > limits.bytes) {
    return overflow;
  }
  while (!bytes.empty()) {
    auto chunk = bytes.substr(0, 16384);
    auto result = parser.feed(chunk);
    if (!result) {
      return std::unexpected(result.error());
    }
    bytes.remove_prefix(chunk.size());
  }
  return parser.finish();
}

Task<std::vector<Part>> read_multipart(Request &request, MultipartLimits limits)
{
  if (!request.source) {
    auto result = parse_multipart(request, limits);
    if (!result) {
      co_await fail(result.error());
    }
    co_return std::move(*result);
  }
  FormDataParser parser(limits);
  if (!request.body.empty() || !parser.start(request.headers)) {
    co_await fail(std::errc::invalid_argument);
  }
  std::array<std::byte, 16384> buffer;
  while (auto count = co_await request.source(buffer)) {
    if (count > buffer.size()) {
      co_await fail(std::errc::invalid_argument);
    }
    auto result = parser.feed({reinterpret_cast<const char *>(buffer.data()), count});
    if (!result) {
      co_await fail(result.error());
    }
  }
  auto parts = parser.finish();
  if (!parts) {
    co_await fail(parts.error());
  }
  co_return std::move(*parts);
}

} // namespace weave::http
