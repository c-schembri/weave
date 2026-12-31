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
  // The deadline covers the incoming message. Expiry is set only while waiting for the peer.
  std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::time_point::max();
  std::chrono::steady_clock::time_point expiry = std::chrono::steady_clock::time_point::max();
  // A keep-alive connection with no message in progress can expire without an error.
  bool unused = false;

  std::span<std::byte> input() noexcept
  {
    return bulk ? std::span<std::byte>(*bulk) : std::span<std::byte>(buffer);
  }

  std::span<const std::byte> received(std::size_t count, bool allow_growth = true) noexcept
  {
    if (allow_growth && !tls && !bulk && count == block) {
      expand = true;
    }
    return input().first(count);
  }

  Task<std::size_t> read();
  void bound(std::chrono::milliseconds duration);

  void await_read()
  {
    expiry = std::min(deadline, read_deadline(idle));
  }

  void await_write()
  {
    expiry = read_deadline(idle);
  }

  void ready() noexcept
  {
    expiry = std::chrono::steady_clock::time_point::max();
  }

  Task<void> write(std::span<const std::byte> bytes)
  {
    return tls ? tls->write_all(bytes) : tcp->write_all(bytes);
  }
};

// Shortest enabled server timeout, or zero when all are disabled.
std::chrono::milliseconds shortest_timeout(const ServerOptions &options) noexcept;

template <class F>
Task<void> watch(weave::detail::TimeoutState<void> &state, std::chrono::milliseconds step, F &due)
{
  using Winner = weave::detail::TimeoutWinner;
  using Clock = std::chrono::steady_clock;
  for (;;) {
    auto expiry = due();
    if (expiry <= Clock::now()) {
      break;
    }
    // A deadline created during this sleep is at least one step away, so it needs no wake-up.
    auto timer = sleep_until(std::min(expiry, read_deadline(step)));
    weave::detail::TaskAccess::bind(timer, state.timer_stop.token());
    auto slept = co_await as_result(std::move(timer));
    if (state.winner != Winner::none) {
      co_return;
    }
    if (!slept) {
      state.winner = Winner::cancelled;
      state.operation_stop.cancel();
      co_return;
    }
  }
  state.winner = Winner::deadline;
  state.operation_stop.cancel();
}

// Run one server connection under a single timer rather than wrapping every read and write.
// due() returns the current expiry and may move earlier or later between calls.
template <class F>
Task<void> supervise(Task<void> operation, std::chrono::milliseconds step, F due)
{
  weave::detail::TimeoutState<void> state;
  auto parent = co_await weave::detail::GetCancellation{};
  weave::detail::CancelLink operation_link(parent.native_token(), weave::detail::ForwardCancel{state.operation_stop});
  weave::detail::CancelLink timer_link(parent.native_token(), weave::detail::ForwardCancel{state.timer_stop});

  auto work = weave::detail::timeout_operation(state, std::move(operation));
  auto timer = watch(state, step, due);
  weave::detail::TaskAccess::bind(work, {});
  weave::detail::TaskAccess::bind(timer, {});
  auto cleanup = when_all(std::move(work), std::move(timer));
  weave::detail::TaskAccess::bind(cleanup, {});
  co_await std::move(cleanup);

  if (state.winner == weave::detail::TimeoutWinner::deadline) {
    co_await fail(std::errc::timed_out);
  }
  if (state.winner == weave::detail::TimeoutWinner::cancelled) {
    co_await fail(std::errc::operation_canceled);
  }
  if (!*state.result) {
    co_await fail(state.result->error());
  }
}

// Fixed steps keep a short first read from determining the size of a later
// reallocation. Reserve at most 8x the bytes received, never from headers alone.
inline void append_body(std::string &body, const char *bytes, std::size_t size, std::size_t expected)
{
  auto received = body.size() + size;
  if (received > body.capacity() && received >= Stream::block && expected > received) {
    constexpr std::size_t stages[] = {128 * 1024, 1024 * 1024, 4 * 1024 * 1024};
    for (auto stage : stages) {
      if (received < stage) {
        body.reserve(std::min(expected, stage));
        break;
      }
    }
  }
  body.append(bytes, size);
}

bool equal(std::string_view a, std::string_view b) noexcept;
bool valid_request(const Request &request, Limits limits);
bool valid_response(const Response &response, Limits limits);
bool valid_authority(std::string_view authority);
bool valid_target(std::string_view target);
bool append_query(std::string &target, const Query &query);
bool valid_token(std::string_view token);
bool cookie_pair(std::string_view name, std::string_view value);

struct CookieJar {
  struct Entry {
    std::string name;
    std::string value;
    std::string path;
    std::chrono::milliseconds expires; // Since the Unix epoch.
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
using ErrorObserver = decltype(ServerOptions::on_error);

// The reply for a handler that failed. Reports server faults, and never shows the client what went wrong.
Response failed_response(const Request &request, Error error, const ErrorObserver &on_error);

Task<void> serve1(Stream &stream, Handler &handler, const ServerOptions &options);

struct Session;

using SessionPtr = std::shared_ptr<Session>;
Result<SessionPtr> connect2(std::unique_ptr<Stream> stream, Limits limits);
void abort2(Session &session) noexcept;
// False once the peer or a failure has stopped the session from accepting another request.
bool usable2(Session &session) noexcept;
Task<void> finish2(Session &session);
Task<std::unique_ptr<Reader>> open2(Session &session, const Origin &origin, Request &request, Response &head);
Task<Response> exchange2(Session &session, const Origin &origin, Request &request);
Task<void> serve2(Stream &stream, Handler &handler, const ServerOptions &options);

} // namespace weave::http::detail
