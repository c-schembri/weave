#pragma once

#include <weave/tls.hpp>
#include <weave/core/detail/chrono.hpp>
#include <weave/core/detail/function.hpp>
#include <weave/core/detail/number.hpp>
#include <span>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include <type_traits>
#include <utility>

namespace weave::http {

/// Automatic uses HTTP/1.1 on TCP and negotiates h2 or http/1.1 on TLS.
/// Explicit HTTP/2 on TCP means prior knowledge, never HTTP Upgrade.
enum class Version {
  automatic,
  http1,
  http2
};

/// Header and buffered body budgets, and maximum concurrent HTTP/2 streams.
/// Streaming callbacks bound in-flight bytes, not the total length of a transfer.
struct Limits {
  std::size_t header_bytes = 32 * 1024;
  std::size_t body_bytes = 4 * 1024 * 1024;
  u32 streams = 16;
};

/// An owning header field. Repeated fields retain their order.
struct Header {
  std::string name;
  std::string value;
};

using Headers = std::vector<Header>;

/// Find the first field ignoring ASCII case. The view borrows the unchanged headers.
std::optional<std::string_view> header(const Headers &headers, std::string_view name) noexcept;

/// Owning, decoded match for a named route segment.
struct Parameter {
  std::string name;
  std::string value;
};

/// Owning outbound query fields, in wire order. Pass to get(); use query() for typed values.
struct Query {
  std::vector<Parameter> fields;

  /// Copy lvalue fields or take ownership of a moved vector.
  explicit Query(std::same_as<std::vector<Parameter>> auto values) : fields(std::move(values))
  {
  }
};

namespace detail {

template <class T, class... Rest>
void add_query_fields(Query &out, std::string_view name, T &&value, Rest &&...rest)
{
  using U = std::remove_cvref_t<T>;
  std::string text;

  if constexpr (std::same_as<U, bool>) {
    text = value ? "true" : "false";
  } else if constexpr (std::is_arithmetic_v<U>) {
    text = weave::detail::number_text(value);
  } else {
    static_assert(std::convertible_to<T, std::string_view>, "Expected text, a number or a boolean query value");
    if constexpr (std::is_pointer_v<U>) {
      weave::detail::require(value != nullptr);
    }
    text = std::forward<T>(value);
  }

  out.fields.push_back({std::string(name), std::move(text)});
  if constexpr (sizeof...(Rest)) {
    add_query_fields(out, std::forward<Rest>(rest)...);
  }
}

} // namespace detail

/// Own alternating name/value pairs, preserving duplicates. Names and text are unescaped input;
/// numbers and bool use locale-independent text. Copies views and lvalues, moves rvalue strings.
/// C strings must be non-null and terminated.
template <class... Args>
  requires(sizeof...(Args) >= 2 && sizeof...(Args) % 2 == 0)
Query query(Args &&...args)
{
  Query out(std::vector<Parameter>{});
  out.fields.reserve(sizeof...(Args) / 2);
  detail::add_query_fields(out, std::forward<Args>(args)...);
  return out;
}

/// Fill a borrowed buffer asynchronously; return zero at EOF. Never retain the span.
using BodySource = weave::detail::CopyFunction<Task<std::size_t>(std::span<std::byte>)>;

/// Consume borrowed response bytes before returning. Failure aborts this exchange.
using BodySink = weave::detail::CopyFunction<Task<void>(std::span<const std::byte>)>;

/// Supply an origin-form target including the query. Use either body or source.
/// The client assigns authority and version. Servers receive these from the wire.
struct Request {
  std::string method = "GET";
  std::string target = "/";
  Headers headers;
  std::string body;
  std::string authority;
  Version version = Version::automatic;
  std::vector<Parameter> params;
  /// Outgoing upload, or a borrowed reader valid only inside a streaming server handler.
  BodySource source;
  /// Client-only streaming destination. A streamed response has an empty body.
  BodySink sink;

  /// Encoded path without the query. Borrows the unchanged target.
  std::string_view path() const noexcept;

  /// First decoded query value, or nullopt for an absent key. A bare key means empty.
  std::optional<std::string> query(std::string_view name) const;

  /// All decoded values in wire order. Query names are case-sensitive; plus means space.
  std::vector<std::string> query_all(std::string_view name) const;

  /// Look up a decoded route parameter. The view borrows the unchanged params.
  std::optional<std::string_view> param(std::string_view name) const noexcept;
};

/// Owning reply. All final HTTP status codes are values, not Task errors.
struct Response {
  int status = 200;
  Headers headers;
  std::string body;
  Version version = Version::automatic;
  /// Optional server producer instead of body. Own its state beyond handler return.
  BodySource source;
};

/// Make a UTF-8 plain-text response, copying lvalues or taking moved text.
Response text(std::string body, int status = 200);

/// Fail a server handler with this error to answer with a 4xx or 5xx status and its standard text:
/// co_await weave::fail(http::status_error(404)). Any other failure answers with 500.
std::error_code status_error(int status) noexcept;

/// Encode a form POST. Repeated names are retained; NUL in text is rejected.
Result<Request> form(std::string target, const std::vector<Parameter> &fields);

/// One buffered multipart field, optionally a binary file with a media type.
struct Part {
  std::string name;
  std::string data;
  std::string filename;
  std::string content_type;
};

/// Encode a multipart POST with a collision-checked boundary. Does not read files.
Result<Request> multipart(std::string target, const std::vector<Part> &parts);

/// Limits for the complete encoded form, each part's headers and the part count.
struct MultipartLimits {
  std::size_t bytes = 4 * 1024 * 1024;
  std::size_t header_bytes = 8192;
  std::size_t parts = 128;
};

/// Decode a buffered multipart/form-data request into owned fields in wire order.
/// Filenames are untrusted metadata, not filesystem paths. Rejects a streaming source.
Result<std::vector<Part>> parse_multipart(const Request &request, MultipartLimits limits = {});

/// Borrow the request through completion, consuming its source (if present) once.
/// Returns owned parts. On error or cancellation the source may be partially read.
Task<std::vector<Part>> read_multipart(Request &request, MultipartLimits limits = {});

/// Build a Cookie request field from explicit cookie pairs.
Result<Header> cookies(const std::vector<Parameter> &pairs);

/// Create a host-only Set-Cookie field with Path=/, HttpOnly and SameSite=Lax.
/// Secure defaults on. Use an age of zero to expire the cookie.
Result<Header> set_cookie(
  std::string name,
  std::string value,
  bool secure = true,
  std::optional<std::chrono::seconds> age = {});

/// One server-sent event. Data can contain multiple lines; event and id cannot.
struct Event {
  std::string data;
  std::string event;
  std::string id;
};

/// Produce events lazily until nullopt. Own the callback, not its reference captures.
/// The producer must cooperate with cancellation and own any state used after handler return.
Response events(weave::detail::CopyFunction<Task<std::optional<Event>>()> next);

/// Immutable snapshot for serving a trusted, explicitly chosen file. Copies share the snapshot.
class StaticFile {
public:
  /// Read synchronously outside I/O workers, up to the supplied byte limit.
  static Result<StaticFile> load(const std::string &path, std::string type, std::size_t limit = 64 * 1024 * 1024);
  /// Make an independent streaming GET/HEAD reply, supporting one byte range.
  /// The response retains the snapshot. Untrusted request paths never select filesystem paths.
  Response serve(const Request &request) const;

private:
  StaticFile(std::shared_ptr<const std::string> data, std::string type);
  std::shared_ptr<const std::string> data_;
  std::string type_;
};

/// Single-origin client configuration. base_url is an HTTP(S) origin without a path.
/// Optional preloaded client credentials must advertise the desired ALPN protocols.
struct ClientOptions {
  std::string base_url;
  Version version = Version::automatic;
  Limits limits;
  std::optional<TlsContext> tls;
  /// Maximum HTTP/1.1 connections. HTTP/2 multiplexes a single transport.
  std::size_t max_connections = 1;
  /// Replace a connection that has been idle this long before its next request. Zero disables.
  /// Keep it below the server's limit, which would otherwise close a connection as it is reused.
  std::chrono::milliseconds idle_timeout = std::chrono::seconds(30);
  /// Limit for one request from start to finish: waiting for a free connection, reconnecting, redirects
  /// and the body. For open() it ends when the headers arrive. Zero disables.
  /// Reaching it fails with timed_out and cancels the request; the server may still have processed it.
  std::chrono::milliseconds request_timeout{0};
  /// Follow up to this many same-origin redirects for buffered GETs. Zero disables.
  unsigned redirects = 0;
  /// Request and decode gzip or deflate on buffered responses within body_bytes.
  bool decompress = false;
  /// Opt in to an in-memory, single-origin cookie jar. Zero disables storage.
  std::size_t max_cookies = 0;
};

/// Move-only response with a live transport lease. Keep the Context alive until
/// destruction. Dropping it before EOF discards the HTTP/1.1 transport or resets
/// this HTTP/2 stream. Reading to EOF returns capacity without losing metadata.
class ResponseStream {
public:
  ResponseStream(ResponseStream &&) noexcept;
  ~ResponseStream();

  /// Final status, fields and version. The body remains empty. Borrows this stream.
  const Response &response() const & noexcept;

  /// Borrow this unmoved stream and a nonempty buffer until completion. Zero means
  /// EOF. Reads must be serialized. Failure or cancellation ends the stream.
  Task<std::size_t> read(std::span<std::byte> buffer);

private:
  friend class Client;
  struct State;
  explicit ResponseStream(std::unique_ptr<State> state);
  std::unique_ptr<State> state_;
};

/// Concurrent single-origin client. Keep this object and its Context
/// alive and unmoved until all deferred Tasks finish, including cancellation.
class Client {
public:
  Client(Client &&) noexcept;
  ~Client();

  /// Own options before suspension and connect on the active Context. HTTPS uses
  /// verified TLS by default. Explicit HTTP/2 over TLS requires negotiated h2.
  static Task<Client> create(ClientOptions options);

  /// Own a request by value. HTTP/1.1 retires a failed transport; cancellation
  /// normally resets only the affected HTTP/2 stream. A failed request is never retried,
  /// but the next one opens a new connection if the last was lost.
  Task<Response> request(Request request);

  /// GET an owned origin-form path on this connection.
  Task<Response> get(std::string target, Headers headers = {});

  /// Append percent-encoded fields to an origin-form target, preserving any existing query.
  /// Own all inputs as for get(); NUL in a field fails the lazy request with invalid_argument.
  Task<Response> get(std::string target, Query fields, Headers headers = {});

  /// POST owned binary or text bytes with optional headers on this connection.
  Task<Response> post(std::string target, std::string body, Headers headers = {});

  /// Stream a GET into an owned callback. Each awaited callback applies backpressure.
  /// Reference captures must live until completion, including cancellation.
  Task<Response> stream(std::string target, BodySink sink, Headers headers = {});

  /// GET final headers and a pull reader for raw bytes. Owns target and headers.
  /// No redirects or decompression. Holds a pool slot until EOF, failure or drop.
  Task<ResponseStream> open(std::string target, Headers headers = {});

  /// Send one bounded group, multiplexed on HTTP/2 and sequential on HTTP/1.1.
  /// Results follow input order. Failure does not imply no requests were processed.
  Task<std::vector<Response>> batch(std::vector<Request> requests);

  /// Retire idle transports, sending GOAWAY and close_notify where possible.
  /// Active calls report operation_in_progress. Live readers retain the client state.
  Task<void> close();

private:
  struct State;
  friend class ResponseStream;
  explicit Client(std::shared_ptr<State> state);
  Task<Response> perform(Request request);
  Task<ResponseStream> start(std::string target, Headers headers);
  template <class T>
  Task<T> bounded(Task<T> operation) const;
  std::shared_ptr<State> state_;
};

/// Own an absolute HTTP(S) URL and perform one GET on the active Context.
/// Does not follow redirects. Use Client to retain a connection or supply credentials.
Task<Response> get(std::string url, Headers headers = {});

/// One-shot GET with owning query fields; encoding and lifetime rules match Client::get.
Task<Response> get(std::string url, Query fields, Headers headers = {});

/// Own URL, body and fields before suspension. POST once on the active Context without replay.
Task<Response> post(std::string url, std::string body, Headers headers = {});

/// The request reference is valid only until the handler Task finishes. If the Task fails, the client gets the
/// status from status_error(), or 500, without the error's details. See ServerOptions::on_error.
using Handler = weave::detail::MoveFunction<Task<Response>(Request &)>;

/// A filter may return a response directly or await next(request) once. Both references
/// are borrowed for the call only. Do not move, replace or retain the next handler.
using Middleware = weave::detail::MoveFunction<Task<Response>(Request &, Handler &)>;

/// Move-only handler for literal paths and :name segments. Configure before serving;
/// callbacks are owned, their reference captures are not. Different connections may
/// invoke the same callback concurrently. Pass std::move(router) to serve().
class Router {
public:
  Router();
  Router(Router &&) noexcept;
  ~Router();

  /// Register a case-sensitive method and path. Calls can be chained. An invalid pattern or duplicate
  /// route is skipped, and serve() fails with the first such error before listening. See check().
  Router &add(std::string method, std::string pattern, Handler handler);

  /// Register GET, also used for HEAD unless an explicit HEAD route matches.
  Router &get(std::string pattern, Handler handler);

  /// Register POST with the same ownership and validation as add().
  Router &post(std::string pattern, Handler handler);
  /// Register PUT.
  Router &put(std::string pattern, Handler handler);
  /// Register PATCH.
  Router &patch(std::string pattern, Handler handler);
  /// Register DELETE.
  Router &del(std::string pattern, Handler handler);

  /// Append a filter around all dispatch, in registration order. An empty filter is an error like an invalid route.
  Router &use(Middleware middleware);

  /// The first registration error, or success. Optional: serve() checks it too. A moved-from router fails.
  [[nodiscard]] Result<void> check() const noexcept;

  /// Borrow router and request through completion. Unmatched paths return 404,
  /// unsupported methods on a matched path return 405 with Allow. Fails if check() does.
  Task<Response> operator()(Request &request);

private:
  struct State;
  std::unique_ptr<State> state_;
  Result<void> insert(std::string method, std::string pattern, Handler handler);
  void record(const Result<void> &registered) noexcept;
};

/// Omit credentials for TCP. For HTTPS supply a server context with ALPN configured.
struct ServerOptions {
  Version version = Version::automatic;
  Limits limits;
  std::optional<TlsContext> tls;
  /// Supply a handler-scoped Request::source instead of buffering requests.
  bool stream_requests = false;
  /// Bound admitted transports per listener, including idle keep-alive clients.
  std::size_t max_connections = 1024;
  /// Maximum time without transport progress while waiting for the peer to send or receive.
  /// Handler and body producer time is excluded. Also closes unused keep-alive connections. Zero disables.
  std::chrono::milliseconds idle_timeout = std::chrono::seconds(60);
  /// Maximum time to receive complete headers, from accepting the connection for the first message
  /// and from the first byte of later ones. Zero disables.
  std::chrono::milliseconds header_timeout = std::chrono::seconds(30);
  /// Maximum total time to receive a body, including streamed uploads. Raise it for long uploads; zero disables.
  std::chrono::milliseconds body_timeout = std::chrono::minutes(5);
  /// Stop accepting and drain admitted handlers. Cancel the serve Task for forced shutdown.
  CancelToken drain;
  /// Observe failed connections, and handlers that fail with a 5xx status. Without it, only failed handlers
  /// are logged. It may run concurrently; captured references must outlive the server. Never throw from it.
  weave::detail::CopyFunction<void(std::error_code)> on_error;
};

/// Borrow a pre-bound listener until completion. A drain request leaves it open.
Task<void> serve(TcpListener &listener, Handler handler, ServerOptions options = {});
/// Serve a router, failing first with its registration error if it has one.
Task<void> serve(TcpListener &listener, Router router, ServerOptions options = {});

/// Own an accepted socket and handler until peer EOF, error or cancellation.
/// Execute on the socket's Context or compatible runtime. Reference captures stay borrowed.
Task<void> serve_connection(TcpStream stream, Handler handler, ServerOptions options = {});
/// Serve one connection with a router, failing first with its registration error if it has one.
Task<void> serve_connection(TcpStream stream, Router router, ServerOptions options = {});

/// Own address, configuration and handler; listen on a numeric IP on the active Context.
/// Connections share the handler and can execute concurrently. Client failures are
/// isolated; listener cancellation cancels and drains clients before returning.
Task<void> serve(std::string address, u16 port, Handler handler, ServerOptions options = {});
/// Serve a router, failing with its registration error, if it has one, before listening.
Task<void> serve(std::string address, u16 port, Router router, ServerOptions options = {});

} // namespace weave::http
