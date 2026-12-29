#pragma once

#include <weave/http.hpp>
#include <weave/timer.hpp>
#include <weave/sync.hpp>
#include <algorithm>
#include <array>
#include <span>

namespace weave::http::detail {

std::chrono::steady_clock::time_point read_deadline(std::chrono::milliseconds duration);

struct Origin {
  std::string host;
  std::string authority;
  std::string target;
  u16 port;
  bool secure;
};

struct Stream {
  std::optional<TcpStream> tcp;
  std::optional<TlsStream<TcpStream>> tls;
  static constexpr std::size_t block = 16 * 1024;
  std::array<std::byte, block> buffer;
  using BulkBuffer = std::array<std::byte, 4 * block>;
  std::unique_ptr<BulkBuffer> bulk;
  bool expand = false;
  std::span<const std::byte> pending;
  bool retired = false;
  std::chrono::milliseconds idle{};
  std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::time_point::max();

  std::span<std::byte> input() noexcept
  {
    return bulk ? std::span<std::byte>(*bulk) : std::span<std::byte>(buffer);
  }

  std::span<const std::byte> received(std::size_t count) noexcept
  {
    if (!tls && !bulk && count == block)
      expand = true;
    return input().first(count);
  }

  Task<std::size_t> read();
  void bound(std::chrono::milliseconds duration);

  Task<void> write(std::span<const std::byte> bytes)
  {
    return tls ? tls->write_all(bytes) : tcp->write_all(bytes);
  }
};

// Treat the declared length only as a growth hint. Don't allocate from a
// header alone, and limit speculative space when a peer trickles a large body.
inline void append_body(std::string &body, const char *bytes, std::size_t size, std::size_t expected)
{
  auto received = body.size() + size;
  if (received > body.capacity() && received >= Stream::block && expected > received) {
    constexpr std::size_t cap = 1024 * 1024;
    if (received < cap)
      body.reserve(std::min({expected, received * 8, cap}));
  }
  body.append(bytes, size);
}

bool equal(std::string_view a, std::string_view b) noexcept;
bool valid_request(const Request &request, Limits limits);
bool valid_response(const Response &response, Limits limits);
bool valid_authority(std::string_view authority);
bool valid_target(std::string_view target);
bool valid_token(std::string_view token);
bool cookie_pair(std::string_view name, std::string_view value);

struct CookieJar {
  struct Entry {
    std::string name;
    std::string value;
    std::string path;
    std::chrono::sys_time<std::chrono::milliseconds> expires;
  };

  std::vector<Entry> entries;
  void store(const Origin &origin, std::string_view path, const Headers &fields, std::size_t capacity);
  bool attach(Request &request, std::size_t limit);
};

bool valid_method(std::string_view method);
std::string decode_segment(std::string_view value);
Result<Origin> parse_url(std::string_view url);
Result<std::string> resolve(const Origin &origin, std::string_view path, std::string_view location);
Result<void> decompress(Response &response, std::size_t limit);

struct Reader {
  virtual ~Reader() = default;
  virtual Task<std::size_t> read(std::span<std::byte> buffer) = 0;
};

Task<std::unique_ptr<Reader>> open1(
  Stream &stream,
  const Origin &origin,
  Request &request,
  Limits limits,
  Response &head);
Task<Response> exchange1(Stream &stream, const Origin &origin, Request &request, Limits limits);
Task<void> serve1(Stream &stream, Handler &handler, const ServerOptions &options);

struct Session;

using SessionPtr = std::shared_ptr<Session>;
Result<SessionPtr> connect2(std::unique_ptr<Stream> stream, Limits limits);
void abort2(Session &session) noexcept;
Task<void> finish2(Session &session);
Task<std::unique_ptr<Reader>> open2(Session &session, const Origin &origin, Request &request, Response &head);
Task<Response> exchange2(Session &session, const Origin &origin, Request &request);
Task<void> serve2(Stream &stream, Handler &handler, const ServerOptions &options);

} // namespace weave::http::detail
