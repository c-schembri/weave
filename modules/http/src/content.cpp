#include "internal.hpp"
#include "oauth_uri_prefix.h"
#include <uriparser/Uri.h>
#include <zlib.h>
#include <algorithm>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <limits>

namespace weave::http {

namespace {

const auto invalid = std::unexpected(std::make_error_code(std::errc::invalid_argument));

bool safe_text(std::string_view text)
{
  return std::ranges::all_of(text, [](unsigned char c) {
    return c >= 32 && c != 127;
  });
}

bool valid_quoted(std::string_view text)
{
  return safe_text(text) && !text.contains('"') && !text.contains('\\');
}

std::size_t copy_chunk(std::span<std::byte> dest, std::string_view source, std::size_t &offset)
{
  auto count = std::min(dest.size(), source.size() - offset);
  if (count) {
    std::memcpy(dest.data(), source.data() + offset, count);
  }
  offset += count;
  return count;
}

// Single-range adaptation of cpp-httplib v0.25.0 detail::parse_range_header
// (MIT, see httplib-LICENSE). Use checked from_chars rather than throwing stoll.
struct Range {
  i64 first = -1;
  i64 last = -1;
};

bool parse_range_header(std::string_view value, Range &range)
{
  if (value.size() <= 7 || !detail::equal(value.substr(0, 6), "bytes=")) {
    return false;
  }
  auto begin = value.data() + 6;
  auto end = value.data() + value.size();
  auto it = std::find(begin, end, '-');
  if (it == end) {
    return false;
  }
  auto number = [](const char *first, const char *last, i64 &out) {
    if (first == last) {
      return true;
    }
    if (*first < '0' || *first > '9') {
      return false;
    }
    auto result = std::from_chars(first, last, out);
    return result.ec == std::errc{} && result.ptr == last;
  };
  if (!number(begin, it, range.first) || !number(it + 1, end, range.last)) {
    return false;
  }
  if (range.first == -1) {
    return range.last >= 0;
  }
  return range.last == -1 || range.first <= range.last;
}

struct EventSource {
  weave::detail::CopyFunction<Task<std::optional<Event>>()> next;
  std::string pending;
  std::size_t offset = 0;

  Task<std::size_t> operator()(std::span<std::byte> buffer)
  {
    if (offset == pending.size()) {
      pending.clear();
      offset = 0;
      if (!next) {
        co_await fail(std::errc::invalid_argument);
      }
      auto event = co_await next();
      if (!event) {
        co_return std::size_t{};
      }
      if (!safe_text(event->event) || !safe_text(event->id)) {
        co_await fail(std::errc::invalid_argument);
      }
      if (!event->event.empty()) {
        pending += "event: " + event->event + "\n";
      }
      if (!event->id.empty()) {
        pending += "id: " + event->id + "\n";
      }
      std::string_view data = event->data;
      for (;;) {
        auto end = data.find_first_of("\r\n");
        pending += "data: ";
        pending += data.substr(0, end);
        pending += '\n';
        if (end == std::string_view::npos) {
          break;
        }
        auto length = data.substr(end).starts_with("\r\n") ? 2 : 1;
        data.remove_prefix(end + length);
      }
      pending += '\n';
    }
    co_return copy_chunk(buffer, pending, offset);
  }
};

} // namespace

Result<void> detail::decompress(Response &response, std::size_t limit)
{
  auto encoding = header(response.headers, "content-encoding");
  if (!encoding) {
    return {};
  }
  if (std::ranges::count_if(response.headers, [](const Header &field) {
        return equal(field.name, "content-encoding");
      }) != 1) {
    return std::unexpected(std::make_error_code(std::errc::not_supported));
  }
  if (equal(*encoding, "identity")) {
    return {};
  }
  const bool gzip = equal(*encoding, "gzip");
  if (!gzip && !equal(*encoding, "deflate")) {
    return std::unexpected(std::make_error_code(std::errc::not_supported));
  }
  if (response.body.size() > std::numeric_limits<uInt>::max()) {
    return std::unexpected(std::make_error_code(std::errc::message_size));
  }

  z_stream state{};
  if (inflateInit2(&state, gzip ? 31 : 15) != Z_OK) {
    return std::unexpected(std::make_error_code(std::errc::not_enough_memory));
  }

  struct End {
    z_stream &state;

    ~End()
    {
      inflateEnd(&state);
    }
  } end{state};

  state.next_in = reinterpret_cast<Bytef *>(response.body.data());
  state.avail_in = static_cast<uInt>(response.body.size());
  std::array<Bytef, 16384> buffer;
  std::string decoded;
  for (;;) {
    state.next_out = buffer.data();
    state.avail_out = static_cast<uInt>(buffer.size());
    int status = inflate(&state, Z_NO_FLUSH);
    auto count = buffer.size() - state.avail_out;
    if (count > limit - decoded.size()) {
      return std::unexpected(std::make_error_code(std::errc::message_size));
    }
    decoded.append(reinterpret_cast<const char *>(buffer.data()), count);
    if (status == Z_STREAM_END && !state.avail_in) {
      break;
    }
    if (status != Z_OK) {
      return std::unexpected(std::make_error_code(std::errc::protocol_error));
    }
  }
  response.body = std::move(decoded);
  std::erase_if(response.headers, [](const Header &field) {
    return equal(field.name, "content-encoding") || equal(field.name, "content-length");
  });
  return {};
}

namespace {

bool encode_fields(std::string &out, const std::vector<Parameter> &fields, bool form)
{
  auto append = [&](const std::string &value) {
    if (value.contains('\0') || value.size() > (out.max_size() - out.size() - 1) / 3) {
      return false;
    }
    auto offset = out.size();
    out.resize(offset + value.size() * 3 + 1);
    auto end = uriEscapeExA(
      value.data(),
      value.data() + value.size(),
      out.data() + offset,
      form ? URI_TRUE : URI_FALSE,
      URI_FALSE);
    out.resize(static_cast<std::size_t>(end - out.data()));
    return true;
  };
  bool first = true;
  for (const auto &field : fields) {
    if (!first) {
      out += '&';
    }
    first = false;
    if (!append(field.name)) {
      return false;
    }
    out += '=';
    if (!append(field.value)) {
      return false;
    }
  }
  return true;
}

} // namespace

bool detail::append_query(std::string &target, const Query &query)
{
  if (query.fields.empty()) {
    return true;
  }
  if (!target.contains('?')) {
    target += '?';
  } else if (!target.ends_with('&') && target.find('?') != target.size() - 1) {
    target += '&';
  }
  return encode_fields(target, query.fields, false);
}

Result<Request> form(std::string target, const std::vector<Parameter> &fields)
{
  if (!detail::valid_target(target)) {
    return invalid;
  }
  Request request;
  request.method = "POST";
  request.target = std::move(target);
  request.headers.push_back({"content-type", "application/x-www-form-urlencoded"});
  if (!encode_fields(request.body, fields, true)) {
    return invalid;
  }
  return request;
}

Result<Request> multipart(std::string target, const std::vector<Part> &parts)
{
  if (!detail::valid_target(target) || parts.empty()) {
    return invalid;
  }
  std::size_t hash = 0;
  for (const auto &part : parts) {
    hash ^= std::hash<std::string>{}(part.data);
  }
  auto boundary = "weave-" + std::to_string(hash);
  Request request;
  request.method = "POST";
  request.target = std::move(target);
  request.headers.push_back({"content-type", "multipart/form-data; boundary=" + boundary});
  for (const auto &part : parts) {
    if (!valid_quoted(part.name) || !valid_quoted(part.filename) || !safe_text(part.content_type) ||
      part.data.contains(boundary)) {
      return invalid;
    }
    request.body += "--" + boundary + "\r\nContent-Disposition: form-data; name=\"" + part.name + "\"";
    if (!part.filename.empty()) {
      request.body += "; filename=\"" + part.filename + "\"";
    }
    if (!part.content_type.empty()) {
      request.body += "\r\nContent-Type: " + part.content_type;
    }
    request.body += "\r\n\r\n";
    request.body += part.data;
    request.body += "\r\n";
  }
  request.body += "--" + boundary + "--\r\n";
  return request;
}

Result<Header> cookies(const std::vector<Parameter> &pairs)
{
  if (pairs.empty()) {
    return invalid;
  }
  Header result{"cookie", {}};
  for (const auto &[name, value] : pairs) {
    if (!detail::cookie_pair(name, value)) {
      return invalid;
    }
    if (!result.value.empty()) {
      result.value += "; ";
    }
    result.value += name + "=" + value;
  }
  return result;
}

Result<Header> set_cookie(std::string name, std::string value, bool secure, std::optional<std::chrono::seconds> age)
{
  if (!detail::cookie_pair(name, value) || (age && age->count() < 0)) {
    return invalid;
  }
  Header result{"set-cookie", name + "=" + value + "; Path=/; HttpOnly; SameSite=Lax"};
  if (secure) {
    result.value += "; Secure";
  }
  if (age) {
    result.value += "; Max-Age=" + std::to_string(age->count());
  }
  return result;
}

Response events(weave::detail::CopyFunction<Task<std::optional<Event>>()> next)
{
  Response response;
  response.headers = {{"content-type", "text/event-stream"}, {"cache-control", "no-cache"}};
  response.source = EventSource{std::move(next), {}, 0};
  return response;
}

StaticFile::StaticFile(std::shared_ptr<const std::string> data, std::string type)
    : data_(std::move(data)), type_(std::move(type))
{
}

Result<StaticFile> StaticFile::load(const std::string &path, std::string type, std::size_t limit)
{
  if (path.contains('\0') || !safe_text(type) || type.empty()) {
    return invalid;
  }
  std::FILE *raw = nullptr;
#ifdef _WIN32
  auto result = fopen_s(&raw, path.c_str(), "rb");
  if (result) {
    return std::unexpected(std::error_code(result, std::generic_category()));
  }
#else
  raw = std::fopen(path.c_str(), "rb");
  if (!raw) {
    return std::unexpected(std::error_code(errno, std::generic_category()));
  }
#endif
  auto close_file = [](std::FILE *file) noexcept {
    std::fclose(file);
  };
  std::unique_ptr<std::FILE, decltype(close_file)> handle(raw, close_file);
  auto data = std::make_shared<std::string>();
  char buffer[16384];
  while (auto count = std::fread(buffer, 1, sizeof(buffer), raw)) {
    if (count > limit - data->size()) {
      return std::unexpected(std::make_error_code(std::errc::message_size));
    }
    data->append(buffer, count);
  }
  if (std::ferror(raw)) {
    return std::unexpected(std::make_error_code(std::errc::io_error));
  }
  return StaticFile(std::move(data), std::move(type));
}

Response StaticFile::serve(const Request &request) const
{
  if (request.method != "GET" && request.method != "HEAD") {
    auto response = text("Method Not Allowed", 405);
    response.headers.push_back({"allow", "GET, HEAD"});
    return response;
  }
  Response response;
  response.headers = {{"content-type", type_}, {"accept-ranges", "bytes"}};
  auto size = static_cast<i64>(data_->size());
  i64 first = 0;
  i64 end = size;
  auto value = header(request.headers, "range");
  Range range;
  if (request.method == "GET" && value && !header(request.headers, "if-range") && parse_range_header(*value, range)) {
    first = range.first == -1 ? size - std::min(range.last, size) : range.first;
    if (range.first != -1 && range.last >= 0 && range.last < size) {
      end = range.last + 1;
    }
    if (first >= end) {
      response.status = 416;
      response.headers.push_back({"content-range", "bytes */" + std::to_string(size)});
      return response;
    }
    response.status = 206;
    response.headers.push_back(
      {"content-range", "bytes " + std::to_string(first) + "-" + std::to_string(end - 1) + "/" + std::to_string(size)});
  }
  response.source = [data = data_, offset = static_cast<std::size_t>(first), end](
                      std::span<std::byte> buffer) mutable -> Task<std::size_t> {
    co_return copy_chunk(buffer, std::string_view(*data).substr(0, static_cast<std::size_t>(end)), offset);
  };
  return response;
}

} // namespace weave::http
