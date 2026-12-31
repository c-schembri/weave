#include "internal.hpp"
#include "nghttp2_prefix.h"
#include <nghttp2/nghttp2.h>
#include <algorithm>
#include <charconv>
#include <cstring>
#include <map>
#include <mutex>

namespace weave::http::detail {

namespace {

constexpr u32 initial_window = 256 * 1024;
constexpr u32 bulk_window = 1024 * 1024;
constexpr std::size_t write_target = 3 * Stream::block;
constexpr std::size_t tcp_stream_target = 4 * Stream::block;
constexpr std::size_t frame_header = 9;
constexpr std::size_t tls_data_capacity = Stream::block - frame_header;

// One queued edge is enough: consumers always recheck state under the session lock.
void signal(Channel<int> &channel)
{
  int value = 1;
  auto result = channel.try_send(value);
  (void)result;
}

struct Exchange {
  Request request;
  Response response;
  Channel<int> changed{1};
  std::optional<JoinHandle<void>> handler;
  std::error_code error;
  std::string incoming;
  std::string outgoing;
  std::size_t header_bytes = 0;
  std::size_t expected = 0;
  std::size_t read_offset = 0;
  std::size_t offset = 0;
  bool headers = false;
  bool received = false;
  bool closed = false;
  bool streaming_in = false;
  bool streaming_out = false;
  bool need_data = false;
  bool eof = false;
  bool started = false;
  bool running = false;
  bool finished = false;
  bool discard = false;
  std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::time_point::max();
};

} // namespace

struct Session {
  nghttp2_session *native = nullptr;
  Limits limits;
  bool server = false;
  bool secure = false;
  bool stream_requests = false;
  std::chrono::milliseconds body_timeout{};
  std::chrono::milliseconds header_timeout{};
  std::chrono::milliseconds idle_timeout{};
  // Covers the preface and the start of the first request.
  std::chrono::steady_clock::time_point opening = std::chrono::steady_clock::time_point::max();
  std::chrono::steady_clock::time_point progress = std::chrono::steady_clock::now();
  CancelToken drain;
  const ErrorObserver *on_error = nullptr;
  bool draining = false;
  bool goaway = false;
  bool closing = false;
  bool eof = false;
  std::error_code error;
  std::mutex mutex;
  Channel<int> wake{1};
  Channel<int> input{1};
  bool reading = false;
  Channel<int> done{1};
  CancelSource stop;
  std::unique_ptr<Stream> transport;
  std::map<i32, Exchange> streams;
  i32 bulk_sink = 0;
  std::size_t batch_target = write_target;
  // One empty allocation for the next sink read, not one per idle stream.
  std::string spare;

  ~Session()
  {
    nghttp2_session_del(native);
  }

  int reject(std::errc reason = std::errc::protocol_error)
  {
    error = std::make_error_code(reason);
    return NGHTTP2_ERR_CALLBACK_FAILURE;
  }

  bool accepting() const noexcept
  {
    return !goaway && !eof && !error && !closing && nghttp2_session_check_request_allowed(native);
  }

  void advance()
  {
    if (idle_timeout.count()) {
      progress = std::chrono::steady_clock::now();
    }
  }

  void begin_drain()
  {
    draining = true;
    auto last = nghttp2_session_get_last_proc_stream_id(native);
    if (nghttp2_submit_goaway(native, NGHTTP2_FLAG_NONE, last, NGHTTP2_NO_ERROR, nullptr, 0)) {
      reject();
    }
  }

  void reset(i32 id, Exchange &item, std::error_code reason)
  {
    item.error = reason;
    if (!item.closed) {
      auto result = nghttp2_submit_rst_stream(native, NGHTTP2_FLAG_NONE, id, NGHTTP2_CANCEL);
      if (result < 0) {
        reject();
      }
    }
    signal(item.changed);
    signal(wake);
  }

  void consumed(i32 id, std::size_t count)
  {
    if (count && nghttp2_session_consume_stream(native, id, count) < 0) {
      reject();
    }
    if (error || nghttp2_session_want_write(native)) {
      signal(wake);
    }
  }

  void consumed_by_sink(i32 id, std::size_t count, std::size_t &delivered)
  {
    // Only one callback stream can hold extra credit per connection. Wait
    // for successful consumption, not just DATA arrival or a length hint.
    if (!bulk_sink && limits.body_bytes > initial_window) {
      delivered += count;
      if (delivered >= initial_window / 2) {
        auto window = static_cast<i32>(std::min<std::size_t>(limits.body_bytes, bulk_window));
        if (nghttp2_session_set_local_window_size(native, NGHTTP2_FLAG_NONE, id, window)) {
          reject();
        }
        bulk_sink = id;
      }
    }
    consumed(id, count);
  }
};

namespace {

bool reclaimable(const Exchange &item)
{
  return item.closed && (!item.started || item.finished || (item.handler && item.handler->ready()));
}

int begin_headers(nghttp2_session *, const nghttp2_frame *frame, void *data)
{
  auto &session = *static_cast<Session *>(data);
  if (session.server && frame->headers.cat == NGHTTP2_HCAT_REQUEST) {
    if (session.streams.size() >= session.limits.streams) {
      // A peer can refill the advertised window before the writer's next
      // dispatch pass. Reap only closed streams whose handlers no longer borrow them.
      std::erase_if(session.streams, [](const auto &entry) {
        return reclaimable(entry.second);
      });
      if (session.streams.size() >= session.limits.streams) {
        return session.reject(std::errc::message_size);
      }
    }
    auto &item = session.streams[frame->hd.stream_id];
    session.opening = std::chrono::steady_clock::time_point::max();
    if (session.header_timeout.count()) {
      item.deadline = read_deadline(session.header_timeout);
    }
    item.streaming_in = session.stream_requests;
    auto &request = item.request;
    request.version = Version::http2;
    request.method.clear();
    request.target.clear();
  }
  return 0;
}

int field(
  nghttp2_session *,
  const nghttp2_frame *frame,
  const u8 *name,
  std::size_t name_size,
  const u8 *value,
  std::size_t value_size,
  u8,
  void *data)
{
  auto &session = *static_cast<Session *>(data);
  auto it = session.streams.find(frame->hd.stream_id);
  if (it == session.streams.end() || it->second.error) {
    return 0;
  }
  auto &item = it->second;
  auto remaining = session.limits.header_bytes - item.header_bytes;
  if (name_size > remaining || value_size > remaining - name_size || remaining - name_size - value_size < 32) {
    session.reset(it->first, item, std::make_error_code(std::errc::message_size));
    return 0;
  }
  item.header_bytes += name_size + value_size + 32;
  if (item.headers) {
    return 0; // Do not merge trailers into the initial fields.
  }

  std::string_view key(reinterpret_cast<const char *>(name), name_size);
  std::string_view content(reinterpret_cast<const char *>(value), value_size);
  if (key == ":method") {
    item.request.method = content;
  } else if (key == ":path") {
    item.request.target = content;
  } else if (key == ":authority" || (session.server && key == "host")) {
    if (!item.request.authority.empty() && item.request.authority != content) {
      return session.reject();
    }
    item.request.authority = content;
  } else if (key == ":status") {
    auto end = content.data() + content.size();
    auto parsed = std::from_chars(content.data(), end, item.response.status);
    if (parsed.ec != std::errc{} || parsed.ptr != end || item.response.status < 100 || item.response.status > 599) {
      return session.reject();
    }
    item.response.version = Version::http2;
  } else if (!key.starts_with(':')) {
    if (session.server && key == "expect") {
      return session.reject();
    }
    if (key == "content-length" && !item.streaming_in) {
      // nghttp2 owns framing and validates lengths. This is a capacity hint only.
      std::size_t length = 0;
      auto end = content.data() + content.size();
      auto parsed = std::from_chars(content.data(), end, length);
      if (parsed.ec == std::errc{} && parsed.ptr == end && length <= session.limits.body_bytes) {
        item.expected = length;
      }
    }
    auto &fields = session.server ? item.request.headers : item.response.headers;
    fields.push_back({std::string(key), std::string(content)});
  }
  return 0;
}

int chunk(nghttp2_session *native, u8, i32 id, const u8 *bytes, std::size_t size, void *data)
{
  auto &session = *static_cast<Session *>(data);
  if (nghttp2_session_consume_connection(native, size) < 0) {
    return session.reject();
  }
  auto it = session.streams.find(id);
  if (it == session.streams.end() || it->second.error) {
    return 0;
  }
  auto &item = it->second;
  if (item.streaming_in && !item.discard) {
    // Compact only when the consumed prefix pays for the copy. Small pulls
    // must not shift a full receive window on each read.
    if (item.read_offset && item.read_offset >= item.incoming.size() - item.read_offset) {
      item.incoming.erase(0, item.read_offset);
      item.read_offset = 0;
    }
    auto &buffer = item.incoming;
    bool notify = buffer.empty();
    if (notify && buffer.capacity() < session.spare.capacity()) {
      buffer.swap(session.spare);
    }
    auto next = buffer.size() + size;
    if (next > buffer.capacity() && next >= Stream::block && next < initial_window) {
      buffer.reserve(next <= 4 * Stream::block ? 4 * Stream::block : initial_window);
    }
    buffer.append(reinterpret_cast<const char *>(bytes), size);
    // A pending reader only needs the empty-to-nonempty transition.
    if (notify) {
      signal(item.changed);
    }
    return 0;
  }

  session.consumed(id, size);
  if (item.discard) {
    return 0;
  }
  auto &body = session.server ? item.request.body : item.response.body;
  if (size > session.limits.body_bytes - body.size()) {
    session.reset(id, item, std::make_error_code(std::errc::message_size));
    return 0;
  }
  append_body(body, reinterpret_cast<const char *>(bytes), size, item.expected);
  return 0;
}

int received(nghttp2_session *, const nghttp2_frame *frame, void *data)
{
  auto &session = *static_cast<Session *>(data);
  if (frame->hd.type == NGHTTP2_GOAWAY) {
    session.goaway = true;
    if (!session.server) {
      for (auto &[id, item] : session.streams) {
        if (id > frame->goaway.last_stream_id && !item.closed) {
          item.error = std::make_error_code(std::errc::connection_aborted);
          signal(item.changed);
        }
      }
    }
  }
  if (frame->hd.type != NGHTTP2_HEADERS && frame->hd.type != NGHTTP2_DATA) {
    return 0;
  }
  auto it = session.streams.find(frame->hd.stream_id);
  if (it == session.streams.end()) {
    return 0;
  }

  auto &item = it->second;
  if (frame->hd.type == NGHTTP2_HEADERS && !item.headers) {
    if (!session.server && item.response.status < 200) {
      item.response.headers.clear();
      item.expected = 0;
      return 0;
    }
    item.headers = true;
    // Only a known buffered body can enlarge credit from headers alone.
    if (!item.error && !item.streaming_in && item.expected > initial_window &&
      !(frame->hd.flags & NGHTTP2_FLAG_END_STREAM)) {
      auto window = static_cast<i32>(std::min<std::size_t>(item.expected, bulk_window));
      if (nghttp2_session_set_local_window_size(session.native, NGHTTP2_FLAG_NONE, it->first, window)) {
        return session.reject();
      }
    }
    if (!session.server && item.streaming_in) {
      signal(item.changed);
    }
    if (session.server) {
      item.deadline = std::chrono::steady_clock::time_point::max();
      if (session.body_timeout.count()) {
        item.deadline = read_deadline(session.body_timeout);
      }
    }
  }
  if (frame->hd.flags & NGHTTP2_FLAG_END_STREAM) {
    item.received = true;
    item.deadline = std::chrono::steady_clock::time_point::max();
    signal(item.changed);
  }
  return 0;
}

int closed(nghttp2_session *, i32 id, u32 code, void *data)
{
  auto &session = *static_cast<Session *>(data);
  auto it = session.streams.find(id);
  if (it == session.streams.end()) {
    return 0;
  }
  auto &item = it->second;
  if (!item.error && (code || !item.received || !item.headers)) {
    item.error = std::make_error_code(std::errc::connection_reset);
  }
  item.closed = true;
  signal(item.changed);
  signal(session.wake);
  return 0;
}

nghttp2_ssize provide(
  nghttp2_session *,
  i32 id,
  u8 *buffer,
  std::size_t size,
  u32 *flags,
  nghttp2_data_source *,
  void *data)
{
  auto &session = *static_cast<Session *>(data);
  auto it = session.streams.find(id);
  if (it == session.streams.end() || it->second.error) {
    return NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE;
  }

  auto &item = it->second;
  if (item.streaming_out && item.offset == item.outgoing.size() && !item.eof) {
    item.need_data = true;
    signal(item.changed);
    return NGHTTP2_ERR_DEFERRED;
  }
  if (session.secure) {
    size = std::min(size, tls_data_capacity);
  } else if (item.streaming_out && !item.eof) {
    session.batch_target = tcp_stream_target;
  }
  auto count = std::min(size, item.outgoing.size() - item.offset);
  std::memcpy(buffer, item.outgoing.data() + item.offset, count);
  item.offset += count;
  if (item.offset == item.outgoing.size() && (!item.streaming_out || item.eof)) {
    *flags |= NGHTTP2_DATA_FLAG_EOF;
  }
  return static_cast<nghttp2_ssize>(count);
}

struct Submission {
  std::vector<nghttp2_nv> fields;
  nghttp2_data_provider2 provider{};

  void add(std::string_view name, std::string_view value)
  {
    // submit_*2 copies both ranges before returning and normalizes names.
    auto ptr = [](std::string_view text) {
      return reinterpret_cast<u8 *>(const_cast<char *>(text.data()));
    };
    bool sensitive = equal(name, "authorization") || equal(name, "proxy-authorization") || equal(name, "cookie") ||
      equal(name, "set-cookie");
    auto flags = sensitive ? NGHTTP2_NV_FLAG_NO_INDEX : NGHTTP2_NV_FLAG_NONE;
    fields.push_back({ptr(name), ptr(value), name.size(), value.size(), static_cast<u8>(flags)});
  }

  std::string length;

  const nghttp2_data_provider2 *prepare(const Headers &headers, std::size_t size, bool streaming)
  {
    for (const auto &field : headers) {
      add(field.name, field.value);
    }
    // Let peers size large buffered transfers without changing the framing
    // of streaming messages or adding a header to every small exchange.
    if (!streaming && size >= Stream::block) {
      length = std::to_string(size);
      add("content-length", length);
    }
    provider.read_callback = provide;
    return size || streaming ? &provider : nullptr;
  }
};

// Only the connection tasks call mem_send/mem_recv. Never retain library
// output across an unlocked suspension, or hold the mutex across application I/O.
Task<void> read_frames(Session &session, Stream &stream)
{
  for (;;) {
    // Do not leave a TLS read outstanding on an idle client. TLS shutdown
    // needs exclusive access and cancelling a TLS read retires the engine.
    bool need_input;
    {
      std::lock_guard lock(session.mutex);
      if (session.closing || (session.goaway && session.streams.empty())) {
        co_return;
      }
      need_input = session.server || std::ranges::any_of(session.streams, [](const auto &entry) {
        return !entry.second.closed && !entry.second.error;
      });
      session.reading = need_input;
    }
    if (!need_input) {
      auto notified = co_await as_result(session.input.receive());
      if (!notified) {
        co_return;
      }
      continue;
    }
    auto result = co_await as_result(stream.read());
    std::lock_guard lock(session.mutex);
    session.reading = false;
    if (!result || !*result) {
      session.eof = true;
      if (!result && !session.closing) {
        session.error = result.error();
      }
      signal(session.wake);
      co_return;
    }

    session.advance();
    auto bytes = reinterpret_cast<const u8 *>(stream.received(*result).data());
    auto used = nghttp2_session_mem_recv2(session.native, bytes, *result);
    if ((used < 0 || static_cast<std::size_t>(used) != *result) && !session.error) {
      session.reject();
    }
    bool done = session.error || !nghttp2_session_want_read(session.native);
    // Server reads may admit a handler. Client DATA alone needs only its
    // exchange task; wake the writer for control traffic or shutdown.
    if (done || session.server || session.goaway || nghttp2_session_want_write(session.native)) {
      signal(session.wake);
    }
    if (done) {
      co_return;
    }
  }
}

Task<std::size_t> read_incoming(Session &session, i32 id, Exchange &item, std::span<std::byte> buffer)
{
  if (buffer.empty()) {
    co_return std::size_t{};
  }
  for (;;) {
    std::error_code error;
    std::size_t count = 0;
    bool end = false;
    {
      std::lock_guard lock(session.mutex);
      error = item.error;
      end = item.received;
      if (!error && !item.incoming.empty()) {
        count = std::min(item.incoming.size() - item.read_offset, buffer.size());
        std::memcpy(buffer.data(), item.incoming.data() + item.read_offset, count);
        item.read_offset += count;
        if (item.read_offset == item.incoming.size()) {
          item.incoming.clear();
          item.read_offset = 0;
        }
        if (!end) {
          session.consumed(id, count);
        }
      }
    }
    if (error) {
      co_await fail(error);
    }
    if (count || end) {
      co_return count;
    }
    co_await item.changed.receive();
  }
}

// Async callbacks run on the exchange task. Deferred DATA has at most one
// staged chunk. A slow sink withholds only this stream's receive credit.
Task<void> transfer(Session &session, i32 id, Exchange &item, BodySource &source, BodySink *sink)
{
  auto capacity = session.secure ? tls_data_capacity : Stream::block;
  std::size_t delivered_bytes = 0;
  std::string chunk;
  for (;;) {
    bool produce = false;
    bool finished = false;
    chunk.clear();
    std::string bytes;
    std::error_code error;
    {
      std::lock_guard lock(session.mutex);
      error = item.error;
      produce = item.need_data && !item.closed;
      if (produce) {
        // Refill the consumed string at its existing size. Clearing it
        // first would zero the entire range on every full producer call.
        bytes.swap(item.outgoing);
        item.offset = 0;
      }
      finished = item.closed || (session.server && (!item.streaming_out || item.eof));
      if (sink && *sink && !item.incoming.empty()) {
        chunk.swap(item.incoming);
      }
    }
    if (error) {
      co_await fail(error);
    }
    bool delivered = !chunk.empty();
    if (delivered) {
      co_await (*sink)(std::as_bytes(std::span(chunk)));
      std::lock_guard lock(session.mutex);
      if (!item.closed && !item.received && !item.error) {
        session.consumed_by_sink(id, chunk.size(), delivered_bytes);
      }
      // The callback no longer borrows the bytes. Bound retained capacity
      // even when the string implementation grows beyond the requested size.
      if (chunk.capacity() > session.spare.capacity() && chunk.capacity() <= 2 * initial_window) {
        chunk.clear();
        session.spare.swap(chunk);
      }
    }
    if (finished) {
      co_return;
    }
    if (produce) {
      bytes.resize(capacity);
      auto count = co_await source(std::as_writable_bytes(std::span(bytes)));
      if (count > bytes.size()) {
        co_await fail(std::errc::message_size);
      }
      // Leave space for DATA headers in a full three-record TLS batch
      // or a four-frame TCP batch.
      if (count == capacity) {
        capacity = session.secure ? 3 * tls_data_capacity : tcp_stream_target - 4 * frame_header;
      }
      bytes.resize(count);
      std::lock_guard lock(session.mutex);
      if (!item.error && !item.closed) {
        session.advance();
        item.outgoing = std::move(bytes);
        item.need_data = false;
        item.eof = count == 0;
        if (nghttp2_session_resume_data(session.native, id) < 0) {
          item.error = std::make_error_code(std::errc::protocol_error);
        }
        signal(session.wake);
      }
    } else if (!delivered) {
      co_await item.changed.receive();
    }
  }
}

Task<void> respond(Session &session, i32 id, Exchange &item, Handler &handler)
{
  Request request;
  {
    std::lock_guard lock(session.mutex);
    if (item.closed || item.error) {
      co_return;
    }
    item.running = true;
    request = std::move(item.request);
  }
  if (!valid_target(request.target) || !valid_authority(request.authority) || request.method == "CONNECT") {
    co_await fail(std::errc::protocol_error);
  }
  if (item.streaming_in) {
    request.source = [&session, id, &item](std::span<std::byte> buffer) {
      return read_incoming(session, id, item, buffer);
    };
  }
  bool head = request.method == "HEAD";
  auto handled = co_await as_result(handler(request));
  if (handled && !valid_response(*handled, session.limits)) {
    handled = std::unexpected(std::make_error_code(std::errc::invalid_argument));
  }
  if (!handled) {
    co_await cancellation_point();
    bool broken = false;
    {
      std::lock_guard lock(session.mutex);
      broken = item.closed || item.error;
    }
    if (broken) {
      co_await fail(handled.error());
    }
    handled = failed_response(request, handled.error(), *session.on_error);
  }
  auto &response = *handled;

  Submission submission;
  auto status = std::to_string(response.status);
  submission.add(":status", status);
  auto provider = submission.prepare(response.headers, head ? 0 : response.body.size(), !head && response.source);
  {
    std::lock_guard lock(session.mutex);
    if (item.closed || item.error) {
      co_return;
    }
    session.advance();
    item.discard = true;
    if (!item.received) {
      session.consumed(id, item.incoming.size() - item.read_offset);
    }
    item.incoming.clear();
    item.read_offset = 0;
    item.outgoing = std::move(response.body);
    item.streaming_out = !head && bool(response.source);
    auto &fields = submission.fields;
    if (nghttp2_submit_response2(session.native, id, fields.data(), fields.size(), provider)) {
      item.error = std::make_error_code(std::errc::protocol_error);
    }
    signal(session.wake);
  }
  co_await transfer(session, id, item, response.source, nullptr);
}

Task<void> handle_stream(Session &session, i32 id, Exchange &item, Handler &handler)
{
  auto result = co_await as_result(respond(session, id, item, handler));
  std::lock_guard lock(session.mutex);
  if (!result && !item.closed) {
    session.reset(id, item, result.error());
  }
  session.advance();
  item.finished = true;
  signal(session.wake);
}

Result<void> dispatch(Session &session, TaskScope &children, Handler &handler)
{
  std::vector<JoinHandle<void>> cancel;
  {
    std::lock_guard lock(session.mutex);
    for (auto it = session.streams.begin(); it != session.streams.end();) {
      auto &item = it->second;
      if (item.closed) {
        if (reclaimable(item)) {
          it = session.streams.erase(it);
          continue;
        }
        if (item.error && item.running && item.handler) {
          cancel.emplace_back(std::move(*item.handler));
          item.handler.reset();
        }
      } else if (!item.error && !item.started && (item.received || (item.streaming_in && item.headers))) {
        item.started = true;
        auto job = children.spawn(handle_stream(session, it->first, item, handler));
        if (!job) {
          return std::unexpected(job.error());
        }
        item.handler.emplace(std::move(*job));
      }
      ++it;
    }
  }
  for (auto &job : cancel) {
    job.cancel();
  }
  return {};
}

Task<void> pump(Session &session, Stream &stream, Handler *handler, TaskScope &children)
{
  auto reader = children.spawn(read_frames(session, stream));
  if (!reader) {
    co_await fail(reader.error());
  }

  std::stop_callback stop_requested(session.drain.native_token(), [&]() noexcept {
    signal(session.wake);
  });
  std::vector<std::byte> output;
  bool written = false;
  for (;;) {
    if (handler) {
      auto dispatched = dispatch(session, children, *handler);
      if (!dispatched) {
        co_await fail(dispatched.error());
      }
    }
    bool stop = false;
    bool closing = false;
    std::error_code error;
    output.clear();
    {
      std::lock_guard lock(session.mutex);
      if (written) {
        session.advance();
      }
      if (session.drain.stop_requested() && !session.draining) {
        session.begin_drain();
      }
      // Drain only immediately available output. Copy before the next nghttp2
      // call invalidates bytes; bound lock time even for tiny control frames.
      session.batch_target = write_target;
      for (unsigned i = 0; !session.error && i < 32 && output.size() < session.batch_target; ++i) {
        const u8 *bytes = nullptr;
        auto count = nghttp2_session_mem_send2(session.native, &bytes);
        if (count < 0) {
          session.reject();
        }
        if (count <= 0) {
          break;
        }
        auto first = reinterpret_cast<const std::byte *>(bytes);
        output.insert(output.end(), first, first + count);
      }
      error = session.error;
      closing = session.closing && !session.reading;
      stop = session.eof || session.closing || ((session.draining || session.goaway) && session.streams.empty()) ||
        (!nghttp2_session_want_read(session.native) && !nghttp2_session_want_write(session.native));
      if (stop && output.empty() && !closing && !error && std::ranges::any_of(session.streams, [](const auto &entry) {
            return !entry.second.closed;
          })) {
        error = std::make_error_code(std::errc::connection_reset);
      }
    }
    if (error) {
      co_await fail(error);
    }
    written = !output.empty();
    if (written) {
      co_await stream.write(output);
      continue;
    }
    if (stop) {
      if (closing && stream.tls) {
        co_await stream.tls->shutdown_send();
      }
      reader->cancel();
      co_return;
    }
    co_await session.wake.receive();
  }
}

Task<void> run(Session &session, Stream &stream, Handler *handler)
{
  co_await weave::scope([&](TaskScope &children) {
    return pump(session, stream, handler, children);
  });
}

void complete(Session &session, std::error_code error)
{
  {
    std::lock_guard lock(session.mutex);
    session.eof = true;
    session.error = error;
    for (auto &[id, item] : session.streams) {
      if (!item.closed && !item.error) {
        item.error = error ? error : std::make_error_code(std::errc::connection_reset);
      }
      signal(item.changed);
    }
    session.transport.reset();
  }
  session.done.close();
}

Task<void> run_client(Session &session)
{
  auto result = co_await as_result(run(session, *session.transport, nullptr));
  complete(session, result ? std::error_code{} : result.error());
}

Result<SessionPtr> start2(bool server, Limits limits)
{
  SessionPtr session(new Session);
  session->server = server;
  session->limits = limits;
  nghttp2_session_callbacks *callbacks = nullptr;
  if (nghttp2_session_callbacks_new(&callbacks)) {
    return std::unexpected(std::make_error_code(std::errc::not_enough_memory));
  }

  nghttp2_session_callbacks_set_on_begin_headers_callback(callbacks, begin_headers);
  nghttp2_session_callbacks_set_on_header_callback(callbacks, field);
  nghttp2_session_callbacks_set_on_data_chunk_recv_callback(callbacks, chunk);
  nghttp2_session_callbacks_set_on_frame_recv_callback(callbacks, received);
  nghttp2_session_callbacks_set_on_stream_close_callback(callbacks, closed);
  nghttp2_option *options = nullptr;
  if (nghttp2_option_new(&options)) {
    nghttp2_session_callbacks_del(callbacks);
    return std::unexpected(std::make_error_code(std::errc::not_enough_memory));
  }
  nghttp2_option_set_no_auto_window_update(options, 1);
  auto create = server ? nghttp2_session_server_new2 : nghttp2_session_client_new2;
  auto result = create(&session->native, callbacks, session.get(), options);
  nghttp2_option_del(options);
  nghttp2_session_callbacks_del(callbacks);
  if (result) {
    return std::unexpected(std::make_error_code(std::errc::not_enough_memory));
  }

  // Give each stream room for several DATA frames, and multiplexed streams
  // separate connection credit. Only consumed bytes replenish stream credit.
  const auto window = static_cast<u32>(
    std::clamp<std::size_t>(limits.body_bytes, NGHTTP2_INITIAL_WINDOW_SIZE, initial_window));
  nghttp2_settings_entry settings[] = {
    {NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS, limits.streams},
    {NGHTTP2_SETTINGS_INITIAL_WINDOW_SIZE, window},
    {NGHTTP2_SETTINGS_ENABLE_PUSH, 0}};
  if (nghttp2_submit_settings(session->native, NGHTTP2_FLAG_NONE, settings, server ? 2 : 3) ||
    nghttp2_session_set_local_window_size(session->native, NGHTTP2_FLAG_NONE, 0, 4 * 1024 * 1024)) {
    return std::unexpected(std::make_error_code(std::errc::protocol_error));
  }
  return session;
}

// The waiting coroutine owns this stream registration. Cancellation unlinks it
// under the same lock as all callbacks, without touching the connection reader.
struct Registration {
  Session &session;
  i32 id;

  ~Registration()
  {
    std::lock_guard lock(session.mutex);
    auto it = session.streams.find(id);
    if (!it->second.closed && !session.eof) {
      session.reset(id, it->second, std::make_error_code(std::errc::operation_canceled));
    }
    if (session.bulk_sink == id) {
      session.bulk_sink = 0;
    }
    session.streams.erase(it);
    signal(session.wake);
  }
};

} // namespace

Result<SessionPtr> connect2(std::unique_ptr<Stream> stream, Limits limits)
{
  auto started = start2(false, limits);
  if (!started) {
    return std::unexpected(started.error());
  }
  auto &session = **started;
  session.secure = stream->tls.has_value();
  session.transport = std::move(stream);
  weave::detach(run_client(session), {.cancel = session.stop.token()}, [owner = *started](Error error) noexcept {
    complete(*owner, error);
  });
  return started;
}

void abort2(Session &session) noexcept
{
  session.stop.cancel();
}

bool usable2(Session &session) noexcept
{
  std::lock_guard lock(session.mutex);
  return session.accepting();
}

Task<void> finish2(Session &session)
{
  {
    std::lock_guard lock(session.mutex);
    if (!session.eof) {
      session.closing = true;
      if (nghttp2_submit_goaway(session.native, NGHTTP2_FLAG_NONE, 0, NGHTTP2_NO_ERROR, nullptr, 0)) {
        session.reject();
      }
      signal(session.wake);
    }
  }
  co_await session.done.receive();
  if (session.error) {
    co_await fail(session.error);
  }
}

namespace {

struct Reader2 final : Reader {
  Registration registration;
  Exchange &item;

  Reader2(Session &session, i32 id, Exchange &exchange) : registration{session, id}, item(exchange)
  {
  }

  Task<std::size_t> read(std::span<std::byte> buffer) override
  {
    return read_incoming(registration.session, registration.id, item, buffer);
  }
};

std::pair<i32, Exchange *> submit(Session &session, const Origin &origin, Request &request, bool streaming)
{
  Submission submission;
  submission.add(":method", request.method);
  submission.add(":scheme", origin.secure ? "https" : "http");
  submission.add(":authority", origin.authority);
  submission.add(":path", request.target);
  auto provider = submission.prepare(request.headers, request.body.size(), bool(request.source));
  auto &fields = submission.fields;

  Exchange *item = nullptr;
  i32 id = -1;
  {
    std::lock_guard lock(session.mutex);
    if (session.accepting()) {
      id = nghttp2_submit_request2(session.native, nullptr, fields.data(), fields.size(), provider, nullptr);
      if (id > 0) {
        item = &session.streams[id];
        item->outgoing = std::move(request.body);
        item->streaming_out = bool(request.source);
        item->streaming_in = streaming;
        signal(session.input);
        signal(session.wake);
      }
    }
  }
  return {id, item};
}

} // namespace

Task<std::unique_ptr<Reader>> open2(Session &session, const Origin &origin, Request &request, Response &head)
{
  auto [id, item] = submit(session, origin, request, true);
  if (!item) {
    co_await fail(std::errc::not_connected);
  }
  auto reader = std::make_unique<Reader2>(session, id, *item);
  for (;;) {
    std::error_code error;
    bool ready;
    {
      std::lock_guard lock(session.mutex);
      error = item->error;
      ready = item->headers;
      if (ready) {
        head = std::move(item->response);
      }
    }
    if (error) {
      co_await fail(error);
    }
    if (ready) {
      co_return std::unique_ptr<Reader>(std::move(reader));
    }
    co_await item->changed.receive();
  }
}

Task<Response> exchange2(Session &session, const Origin &origin, Request &request)
{
  auto [id, item] = submit(session, origin, request, bool(request.sink));
  if (!item) {
    co_await fail(std::errc::not_connected);
  }
  Registration registration{session, id};
  co_await transfer(session, id, *item, request.source, &request.sink);
  co_return std::move(item->response);
}

namespace {

// The peer cannot advance a stream while its handler or body producer owns the next step.
bool awaits_application(const Exchange &item)
{
  if (item.closed || item.error) {
    return false;
  }
  bool readable = item.received || item.incoming.size() > item.read_offset;
  return item.need_data || (item.headers && !item.discard && readable);
}

std::chrono::steady_clock::time_point due(Session &session)
{
  using Clock = std::chrono::steady_clock;
  std::lock_guard lock(session.mutex);
  auto expiry = session.opening;
  bool working = false;
  for (const auto &[id, item] : session.streams) {
    if (!item.closed && !item.error) {
      expiry = std::min(expiry, item.deadline);
    }
    working = working || awaits_application(item);
  }
  if (!session.idle_timeout.count() || working) {
    return expiry;
  }

  auto idle = session.idle_timeout;
  bool unused = session.streams.empty() && session.opening == Clock::time_point::max();
  if (unused && !session.draining && Clock::now() - session.progress >= idle) {
    // Tell an unused peer to reconnect. Allow one more period to flush the notice.
    session.begin_drain();
    session.advance();
    signal(session.wake);
  }
  auto left = Clock::time_point::max() - session.progress;
  return idle < std::chrono::duration_cast<std::chrono::milliseconds>(left) ? std::min(expiry, session.progress + idle)
                                                                            : expiry;
}

} // namespace

Task<void> serve2(Stream &stream, Handler &handler, const ServerOptions &options)
{
  auto started = start2(true, options.limits);
  if (!started) {
    co_await fail(started.error());
  }
  auto &session = **started;
  session.secure = stream.tls.has_value();
  session.stream_requests = options.stream_requests;
  session.header_timeout = options.header_timeout;
  session.body_timeout = options.body_timeout;
  session.drain = options.drain;
  session.on_error = &options.on_error;
  session.idle_timeout = options.idle_timeout;
  session.opening = read_deadline(options.header_timeout);
  auto serving = run(session, stream, &handler);
  if (auto step = shortest_timeout(options); step.count()) {
    co_await supervise(std::move(serving), step, [&session]() {
      return due(session);
    });
    stream.retired = session.draining;
  } else {
    co_await std::move(serving);
  }
}

} // namespace weave::http::detail
