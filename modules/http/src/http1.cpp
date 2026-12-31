#include "internal.hpp"
#include "oauth_llhttp_prefix.h"
#include <llhttp.h>
#include <charconv>
#include <cstring>

namespace weave::http::detail {

namespace {

struct Parser {
  llhttp_t native{};
  llhttp_settings_t callbacks{};
  Request *request;
  Response *response;
  Limits limits;
  bool head;
  bool complete = false;
  bool keep_alive = false;
  bool chunked = false;
  bool streaming = false;
  bool started = false;
  bool got_headers = false;
  // Stays set when a streamed body read fails, so the transport can no longer carry a response.
  bool broken = false;
  std::size_t expected = 0;
  std::size_t overhead = 0;
  std::size_t offset = 0;
  std::string incoming;
  std::chrono::milliseconds header_timeout{};
  std::chrono::milliseconds body_timeout{};
  int interim = 0;
  std::string name;
  std::string value;
  std::size_t remaining;
  std::errc error = std::errc::protocol_error;

  Parser(Request *in, Response *out, Limits bounds, bool skip_body = false)
      : request(in), response(out), limits(bounds), head(skip_body), remaining(bounds.header_bytes)
  {
    llhttp_settings_init(&callbacks);
    callbacks.on_url = [](llhttp_t *parser, const char *data, std::size_t size) {
      auto &state = self(parser);
      return state.append(state.request->target, data, size);
    };
    callbacks.on_header_field = [](llhttp_t *parser, const char *data, std::size_t size) {
      auto &state = self(parser);
      return state.append(state.name, data, size);
    };
    callbacks.on_header_value = [](llhttp_t *parser, const char *data, std::size_t size) {
      auto &state = self(parser);
      return state.append(state.value, data, size);
    };
    callbacks.on_header_value_complete = [](llhttp_t *parser) {
      return self(parser).field();
    };
    callbacks.on_headers_complete = [](llhttp_t *parser) {
      return self(parser).headers();
    };
    callbacks.on_body = [](llhttp_t *parser, const char *data, std::size_t size) -> int {
      auto &state = self(parser);
      auto &body = state.body();
      if (!state.streaming && size > state.limits.body_bytes - body.size()) {
        return state.overflow();
      }
      append_body(body, data, size, state.expected);
      return HPE_OK;
    };
    callbacks.on_message_complete = [](llhttp_t *parser) -> int {
      auto &state = self(parser);
      if (state.response && parser->status_code < 200) {
        state.response->headers.clear();
        state.chunked = false;
        return HPE_OK;
      }
      state.keep_alive = llhttp_should_keep_alive(parser) != 0;
      state.complete = true;
      return HPE_PAUSED;
    };
    llhttp_init(&native, in ? HTTP_REQUEST : HTTP_RESPONSE, &callbacks);
    native.data = this;
    if (request) {
      request->target.clear();
    }
  }

  static Parser &self(llhttp_t *parser)
  {
    return *static_cast<Parser *>(parser->data);
  }

  std::string &body()
  {
    if (streaming) {
      return incoming;
    }
    return request ? request->body : response->body;
  }

  int overflow()
  {
    error = std::errc::message_size;
    return HPE_USER;
  }

  int append(std::string &out, const char *data, std::size_t size)
  {
    if (size > remaining) {
      return overflow();
    }
    remaining -= size;
    out.append(data, size);
    return HPE_OK;
  }

  int field()
  {
    if (native.flags & F_TRAILING) {
      // Trailers are not promoted to initial fields.
      name.clear();
      value.clear();
      return HPE_OK;
    }
    if (equal(name, "transfer-encoding")) {
      if (chunked || !equal(value, "chunked")) {
        return HPE_USER;
      }
      chunked = true;
    }
    if (request && equal(name, "host")) {
      if (!request->authority.empty() || !valid_authority(value)) {
        return HPE_USER;
      }
      request->authority = value;
    }
    if (request && equal(name, "expect")) {
      return HPE_USER;
    }

    auto &fields = request ? request->headers : response->headers;
    fields.push_back({std::move(name), std::move(value)});
    name.clear();
    value.clear();
    return HPE_OK;
  }

  int headers()
  {
    if (native.http_major != 1 || native.http_minor != 1 || native.upgrade) {
      return HPE_USER;
    }
    if (request) {
      if (request->authority.empty() || !valid_target(request->target) || native.method == HTTP_CONNECT) {
        return HPE_USER;
      }
      request->method = llhttp_method_name(static_cast<llhttp_method_t>(native.method));
      request->version = Version::http1;
    } else {
      auto status = native.status_code;
      if (status < 100 || status > 599 || status == 101) {
        return HPE_USER;
      }
      if (status < 200 && ++interim > 8) {
        return overflow();
      }
      response->status = status;
      response->version = Version::http1;
      if (head || status == 304) {
        got_headers = status >= 200;
        return 1;
      }
    }
    got_headers = request || native.status_code >= 200;
    if (!streaming && (native.flags & F_CONTENT_LENGTH)) {
      if (native.content_length > limits.body_bytes) {
        return overflow();
      }
      if (got_headers) {
        expected = static_cast<std::size_t>(native.content_length);
      }
    }
    return HPE_OK;
  }
};

Task<bool> receive(Stream &stream, Parser &parser)
{
  while (!parser.complete) {
    if (stream.pending.empty()) {
      stream.await_read();
      auto size = co_await stream.read();
      stream.ready();
      if (!size) {
        if (!parser.started && parser.request) {
          co_return false;
        }
        auto result = llhttp_finish(&parser.native);
        if (!parser.complete || (result != HPE_OK && result != HPE_PAUSED)) {
          co_await fail(std::errc::protocol_error);
        }
        parser.keep_alive = false;
        break;
      }
      // A streaming reader drains each block before reading again. Don't
      // promote the connection to bulk storage just to stage larger chunks.
      stream.pending = stream.received(size, !parser.streaming);
    }

    if (!parser.started) {
      parser.started = true;
      if (stream.unused) {
        stream.bound(parser.header_timeout);
      }
      stream.unused = false;
    }
    bool had_headers = parser.got_headers;
    auto before = parser.body().size();
    auto first = reinterpret_cast<const char *>(stream.pending.data());
    auto consumed = stream.pending.size();
    auto result = llhttp_execute(&parser.native, first, consumed);
    if (result == HPE_PAUSED && parser.complete) {
      consumed = static_cast<std::size_t>(llhttp_get_error_pos(&parser.native) - first);
    } else if (result != HPE_OK) {
      co_await fail(parser.error);
    }

    // Charge raw framing too: whitespace, extension bytes and tiny chunk floods.
    auto overhead = consumed - (parser.body().size() - before);
    if (overhead > parser.limits.header_bytes - parser.overhead) {
      co_await fail(std::errc::message_size);
    }
    parser.overhead += overhead;
    stream.pending = stream.pending.subspan(consumed);
    if (!had_headers && parser.got_headers) {
      stream.bound(parser.body_timeout);
    }
    if (parser.streaming && parser.got_headers) {
      if (parser.body().size() > before) {
        parser.overhead = 0;
      }
      if (!had_headers || !parser.body().empty()) {
        break;
      }
    }
  }
  co_return true;
}

Task<std::size_t> read_body(Stream &stream, Parser &parser, std::span<std::byte> buffer)
{
  auto &body = parser.body();
  if (buffer.empty()) {
    co_return std::size_t{};
  }
  if (body.empty() && !parser.complete) {
    parser.broken = true;
    co_await receive(stream, parser);
    parser.broken = false;
  }
  auto count = std::min(buffer.size(), body.size() - parser.offset);
  std::memcpy(buffer.data(), body.data() + parser.offset, count);
  parser.offset += count;
  if (parser.offset == body.size()) {
    body.clear();
    parser.offset = 0;
  }
  co_return count;
}

// A large body can take longer than the idle limit, provided that each part makes progress.
Task<void> write_bounded(Stream &stream, std::span<const std::byte> bytes)
{
  // A common multiple of the full TCP write and TLS record batch sizes.
  constexpr std::size_t part = 12 * Stream::block;
  while (!bytes.empty()) {
    auto next = stream.idle.count() ? bytes.first(std::min(bytes.size(), part)) : bytes;
    stream.await_write();
    co_await stream.write(next);
    stream.ready();
    bytes = bytes.subspan(next.size());
  }
}

Task<void> send_chunks(Stream &stream, BodySource &source)
{
  // Fill the payload in place, leaving room for the size and both CRLFs
  // so a full chunk fills exactly one or three TLS plaintext records.
  constexpr std::size_t max_digits = 4;
  constexpr std::size_t prefix = max_digits + 2;
  constexpr std::size_t max_chunk = 4 * Stream::block;
  static_assert(max_chunk - prefix - 2 <= 0xffff);
  auto bulk = stream.tls ? 3 * Stream::block : max_chunk;
  auto capacity = Stream::block;
  auto storage = std::make_unique_for_overwrite<char[]>(capacity);
  for (;;) {
    auto frame = std::span(storage.get(), capacity);
    auto buffer = std::as_writable_bytes(frame.subspan(prefix, capacity - prefix - 2));
    auto count = co_await source(buffer);
    if (count > buffer.size()) {
      co_await fail(std::errc::message_size);
    }

    char hex[max_digits];
    auto converted = std::to_chars(hex, hex + sizeof(hex), count, 16);
    auto digits = static_cast<std::size_t>(converted.ptr - hex);
    auto start = max_digits - digits;
    std::memcpy(frame.data() + start, hex, digits);
    std::memcpy(frame.data() + max_digits, "\r\n", 2);
    std::memcpy(frame.data() + prefix + count, "\r\n", 2);
    stream.await_write();
    co_await stream.write(std::as_bytes(frame.subspan(start, prefix + count + 2 - start)));
    stream.ready();
    if (!count) {
      co_return;
    }
    if (count == buffer.size() && capacity < bulk) {
      capacity = bulk;
      storage = std::make_unique_for_overwrite<char[]>(capacity);
    }
  }
}

Task<void> send(
  Stream &stream,
  std::string start,
  const Headers &headers,
  const std::string &body,
  BodySource &source,
  bool length,
  bool emit,
  bool close)
{
  for (const auto &[name, value] : headers) {
    start.append(name).append(": ").append(value).append("\r\n");
  }
  if (source && emit) {
    start += "Transfer-Encoding: chunked\r\n";
  } else if (length && !source) {
    start.append("Content-Length: ").append(std::to_string(body.size())).append("\r\n");
  }
  if (close) {
    start += "Connection: close\r\n";
  }
  start += "\r\n";
  // Keep a small buffered message in one transport write. Don't duplicate
  // large bodies or pull from a producer before its headers are on the wire.
  bool separate = emit && !source && !body.empty();
  if (separate && start.size() <= stream.buffer.size() && body.size() <= stream.buffer.size() - start.size()) {
    start.append(body);
    separate = false;
  }
  co_await write_bounded(stream, std::as_bytes(std::span(start)));
  if (source && emit) {
    co_await send_chunks(stream, source);
  } else if (separate) {
    co_await write_bounded(stream, std::as_bytes(std::span(body)));
  }
}

struct Reader1 final : Reader {
  Stream &stream;
  Parser parser;

  Reader1(Stream &transport, Response &head, Limits limits) : stream(transport), parser(nullptr, &head, limits)
  {
    parser.streaming = true;
  }

  Task<std::size_t> read(std::span<std::byte> buffer) override
  {
    auto count = co_await read_body(stream, parser, buffer);
    if (parser.complete && !count) {
      if (!stream.pending.empty()) {
        co_await fail(std::errc::protocol_error);
      }
      stream.retired = !parser.keep_alive;
    }
    co_return count;
  }
};

Task<void> send_request(Stream &stream, const Origin &origin, Request &request)
{
  auto start = request.method + " " + request.target + " HTTP/1.1\r\nHost: " + origin.authority + "\r\n";
  return send(stream, std::move(start), request.headers, request.body, request.source, true, true, false);
}

} // namespace

Task<std::unique_ptr<Reader>> open1(
  Stream &stream,
  const Origin &origin,
  Request &request,
  Limits limits,
  Response &head)
{
  co_await send_request(stream, origin, request);
  auto reader = std::make_unique<Reader1>(stream, head, limits);
  co_await receive(stream, reader->parser);
  if (reader->parser.complete && !stream.pending.empty()) {
    co_await fail(std::errc::protocol_error);
  }
  co_return std::unique_ptr<Reader>(std::move(reader));
}

Task<Response> exchange1(Stream &stream, const Origin &origin, Request &request, Limits limits)
{
  co_await send_request(stream, origin, request);
  Response response;
  Parser parser(nullptr, &response, limits, request.method == "HEAD");
  parser.streaming = bool(request.sink);
  do {
    co_await receive(stream, parser);
    if (request.sink && !parser.incoming.empty()) {
      co_await request.sink(std::as_bytes(std::span(parser.incoming)));
      parser.incoming.clear();
    }
  } while (!parser.complete);
  if (!stream.pending.empty()) {
    co_await fail(std::errc::protocol_error);
  }
  stream.retired = !parser.keep_alive;
  co_return response;
}

namespace {

Task<void> serve_messages(Stream &stream, Handler &handler, const ServerOptions &options)
{
  stream.bound(options.header_timeout);
  for (;;) {
    Request request;
    Parser parser(&request, nullptr, options.limits);
    parser.streaming = options.stream_requests;
    parser.header_timeout = options.header_timeout;
    parser.body_timeout = options.body_timeout;
    if (options.drain.stop_possible()) {
      bool ready = false;
      auto reading = weave::scope([&](TaskScope &scope) -> Task<void> {
        std::stop_callback stop(options.drain.native_token(), [&]() noexcept {
          scope.cancel();
        });
        ready = co_await receive(stream, parser);
      });
      auto result = co_await as_result(std::move(reading));
      if (options.drain.stop_requested()) {
        co_return;
      }
      if (!result) {
        co_await fail(result.error());
      }
      if (!ready) {
        co_return;
      }
    } else if (!(co_await receive(stream, parser))) {
      co_return;
    }

    if (parser.streaming) {
      request.source = [&](std::span<std::byte> buffer) {
        return read_body(stream, parser, buffer);
      };
    }
    bool head = request.method == "HEAD";
    auto handled = co_await as_result(handler(request));
    if (handled && !valid_response(*handled, options.limits)) {
      handled = std::unexpected(std::make_error_code(std::errc::invalid_argument));
    }
    if (!handled) {
      if (parser.broken) {
        co_await fail(handled.error());
      }
      co_await cancellation_point();
      handled = failed_response(request, handled.error(), options.on_error);
    }
    auto &response = *handled;
    if (options.drain.stop_requested()) {
      parser.keep_alive = false;
    }

    auto start = "HTTP/1.1 " + std::to_string(response.status) + " \r\n";
    bool length = response.status != 204 && response.status != 304;
    co_await send(
      stream,
      std::move(start),
      response.headers,
      response.body,
      response.source,
      length,
      !head,
      !parser.keep_alive);
    if (!parser.keep_alive) {
      co_return;
    }
    stream.bound({});
    stream.unused = true;
  }
}

} // namespace

Task<void> serve1(Stream &stream, Handler &handler, const ServerOptions &options)
{
  auto step = shortest_timeout(options);
  auto serving = serve_messages(stream, handler, options);
  if (!step.count()) {
    co_await std::move(serving);
    co_return;
  }

  auto result = co_await as_result(supervise(std::move(serving), step, [&stream]() {
    return stream.expiry;
  }));
  if (result) {
    co_return;
  }
  stream.retired = stream.unused && result.error() == std::errc::timed_out;
  if (!stream.retired) {
    co_await fail(result.error());
  }
}

} // namespace weave::http::detail
