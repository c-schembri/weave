#include "internal.hpp"
#include "oauth_uri_prefix.h"
#include <uriparser/Uri.h>
#include "nghttp2_prefix.h"
#include <nghttp2/nghttp2.h>
#include <algorithm>
#include <charconv>

namespace weave::http::detail {

namespace {

struct Uri {
  UriUriA value{};

  ~Uri()
  {
    uriFreeUriMembersA(&value);
  }
};

std::string_view view(UriTextRangeA field)
{
  return field.first ? std::string_view(field.first, field.afterLast) : std::string_view{};
}

char lower(char c)
{
  return c >= 'A' && c <= 'Z' ? static_cast<char>(c + ('a' - 'A')) : c;
}

const u8 *bytes(std::string_view value)
{
  return reinterpret_cast<const u8 *>(value.data());
}

bool valid_fields(const Headers &fields, std::size_t remaining)
{
  constexpr std::string_view reserved[] = {
    "host",
    "connection",
    "content-length",
    "transfer-encoding",
    "te",
    "trailer",
    "upgrade",
    "keep-alive",
    "proxy-connection",
    "expect",
    "http2-settings"};

  for (const auto &[name, value] : fields) {
    if (name.empty() || name.front() == ':' || name.size() > remaining) {
      return false;
    }
    remaining -= name.size();
    if (value.size() > remaining || remaining - value.size() < 4) {
      return false;
    }
    remaining -= value.size() + 4;

    std::string key = name;
    std::ranges::transform(key, key.begin(), lower);
    if (!nghttp2_check_header_name(bytes(key), key.size()) ||
      !nghttp2_check_header_value_rfc9113(bytes(value), value.size()) ||
      std::ranges::find(reserved, key) != std::end(reserved)) {
      return false;
    }
  }
  return true;
}

} // namespace

bool equal(std::string_view a, std::string_view b) noexcept
{
  return std::ranges::equal(a, b, {}, lower, lower);
}

bool valid_target(std::string_view target)
{
  if (!target.starts_with('/') || target.contains('#') || !nghttp2_check_path(bytes(target), target.size())) {
    return false;
  }
  if (!target.contains('%')) {
    return true;
  }
  // Validate escapes before decoding. C-string query fields cannot represent NUL.
  if (target.contains("%00")) {
    return false;
  }
  Uri parsed;
  auto absolute = "http://local" + std::string(target);
  return uriParseSingleUriExA(&parsed.value, absolute.data(), absolute.data() + absolute.size(), nullptr) ==
    URI_SUCCESS;
}

std::string decode_segment(std::string_view value)
{
  std::string decoded(value);
  auto end = uriUnescapeInPlaceA(decoded.data());
  decoded.resize(static_cast<std::size_t>(end - decoded.data()));
  return decoded;
}

bool valid_token(std::string_view token)
{
  return !token.empty() && nghttp2_check_method(bytes(token), token.size());
}

bool valid_method(std::string_view method)
{
  return method != "CONNECT" && method != "PRI" && valid_token(method);
}

bool valid_request(const Request &request, Limits limits)
{
  const auto &method = request.method;
  if ((request.source && !request.body.empty()) || method.size() > limits.header_bytes || !valid_method(method) ||
    request.body.size() > limits.body_bytes) {
    return false;
  }

  auto remaining = limits.header_bytes - method.size();
  return request.target.size() <= remaining && valid_target(request.target) &&
    valid_fields(request.headers, remaining - request.target.size());
}

bool valid_response(const Response &response, Limits limits)
{
  if ((response.source && !response.body.empty()) || response.status < 200 || response.status > 599 ||
    response.body.size() > limits.body_bytes) {
    return false;
  }
  if (response.status == 204 || response.status == 205 || response.status == 304) {
    if (!response.body.empty() || response.source) {
      return false;
    }
  }
  return valid_fields(response.headers, limits.header_bytes);
}

Result<Origin> parse_url(std::string_view url)
{
  const auto invalid = std::unexpected(std::make_error_code(std::errc::invalid_argument));
  if (url.empty() || url.size() > 32768 || url.find('\0') != std::string_view::npos) {
    return invalid;
  }

  Uri parsed;
  auto &uri = parsed.value;
  if (uriParseSingleUriExA(&uri, url.data(), url.data() + url.size(), nullptr) != URI_SUCCESS) {
    return invalid;
  }

  Origin result;
  result.secure = equal(view(uri.scheme), "https");
  if ((!result.secure && !equal(view(uri.scheme), "http")) || uri.userInfo.first || uri.fragment.first ||
    uri.hostData.ipFuture.first) {
    return invalid;
  }

  auto host = view(uri.hostText);
  if (host.empty() || host.size() > 253) {
    return invalid;
  }
  if (!uri.hostData.ip6 && !uri.hostData.ip4) {
    auto labels = host;
    bool numeric = true;
    while (!labels.empty()) {
      auto end = labels.find('.');
      auto label = labels.substr(0, end);
      if (label.empty() || label.size() > 63 || label.front() == '-' || label.back() == '-') {
        return invalid;
      }
      for (auto c : label) {
        if (c >= '0' && c <= '9') {
          continue;
        }
        numeric = false;
        if ((lower(c) < 'a' || lower(c) > 'z') && c != '-') {
          return invalid;
        }
      }
      if (end == std::string_view::npos) {
        break;
      }
      labels.remove_prefix(end + 1);
    }
    if (numeric) {
      return invalid;
    }
  }

  result.host = host;
  result.authority = uri.hostData.ip6 ? "[" + result.host + "]" : result.host;
  result.port = result.secure ? 443 : 80;
  if (uri.portText.first) {
    auto port = view(uri.portText);
    auto last = port.data() + port.size();
    auto converted = std::from_chars(port.data(), last, result.port);
    if (converted.ec != std::errc{} || converted.ptr != last || !result.port) {
      return invalid;
    }
    result.authority += ':';
    result.authority += port;
  }

  result.target = "/";
  for (auto *segment = uri.pathHead; segment; segment = segment->next) {
    result.target += view(segment->text);
    if (segment->next) {
      result.target += '/';
    }
  }
  if (uri.query.first) {
    result.target += '?';
    result.target += view(uri.query);
  }
  return result;
}

Result<std::string> resolve(const Origin &origin, std::string_view path, std::string_view location)
{
  auto invalid = std::unexpected(std::make_error_code(std::errc::protocol_error));
  if (location.empty() || location.contains('\0') || location.size() > 32768) {
    return invalid;
  }
  auto url = (origin.secure ? "https://" : "http://") + origin.authority;
  url += path;
  Uri base;
  Uri relative;
  Uri destination;
  if (uriParseSingleUriExA(&base.value, url.data(), url.data() + url.size(), nullptr) != URI_SUCCESS ||
    uriParseSingleUriExA(&relative.value, location.data(), location.data() + location.size(), nullptr) != URI_SUCCESS ||
    uriAddBaseUriA(&destination.value, &relative.value, &base.value) != URI_SUCCESS) {
    return invalid;
  }
  const auto &uri = destination.value;
  if (!equal(view(uri.scheme), view(base.value.scheme)) || !equal(view(uri.hostText), origin.host) ||
    uri.userInfo.first || uri.hostData.ipFuture.first || view(uri.portText) != view(base.value.portText)) {
    return std::unexpected(std::make_error_code(std::errc::permission_denied));
  }
  std::string target = "/";
  for (auto *part = uri.pathHead; part; part = part->next) {
    target += view(part->text);
    if (part->next) {
      target += '/';
    }
  }
  if (uri.query.first) {
    target += '?';
    target += view(uri.query);
  }
  return target;
}

bool valid_authority(std::string_view authority)
{
  auto parsed = parse_url("http://" + std::string(authority));
  return parsed && parsed->authority == authority;
}

} // namespace weave::http::detail

namespace weave::http {

namespace {

using QueryList = std::unique_ptr<UriQueryListA, decltype(&uriFreeQueryListA)>;

QueryList parse_query(std::string_view target)
{
  auto start = target.find('?');
  UriQueryListA *list = nullptr;
  if (start != std::string_view::npos && !target.contains("%00") && !target.contains('\0')) {
    auto first = target.data() + start + 1;
    auto last = target.data() + target.size();
    if (uriDissectQueryMallocExA(&list, nullptr, first, last, URI_TRUE, URI_BR_DONT_TOUCH) != URI_SUCCESS) {
      list = nullptr;
    }
  }
  return QueryList(list, uriFreeQueryListA);
}

} // namespace

std::string_view Request::path() const noexcept
{
  return std::string_view(target).substr(0, target.find('?'));
}

std::optional<std::string> Request::query(std::string_view name) const
{
  auto list = parse_query(target);
  for (auto *field = list.get(); field; field = field->next) {
    if (name == field->key) {
      return field->value ? field->value : "";
    }
  }
  return std::nullopt;
}

std::vector<std::string> Request::query_all(std::string_view name) const
{
  auto list = parse_query(target);
  std::vector<std::string> matches;
  for (auto *field = list.get(); field; field = field->next) {
    if (name == field->key) {
      matches.emplace_back(field->value ? field->value : "");
    }
  }
  return matches;
}

std::optional<std::string_view> Request::param(std::string_view name) const noexcept
{
  for (const auto &item : params) {
    if (name == item.name) {
      return item.value;
    }
  }
  return std::nullopt;
}

} // namespace weave::http
