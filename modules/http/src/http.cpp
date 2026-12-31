#include "internal.hpp"

#include <atomic>
#include <mutex>

namespace weave::http {

std::chrono::steady_clock::time_point detail::read_deadline(std::chrono::milliseconds duration)
{
  using Clock = std::chrono::steady_clock;
  auto now = Clock::now();
  auto max = Clock::time_point::max();
  return duration.count() > 0 && duration < std::chrono::duration_cast<std::chrono::milliseconds>(max - now)
    ? now + duration
    : max;
}

void detail::Stream::bound(std::chrono::milliseconds duration)
{
  deadline = read_deadline(duration);
}

Task<std::size_t> detail::Stream::read()
{
  // Only grow after an entire TCP buffer was filled and its bytes consumed.
  // TLS reads already deliver at most one plaintext record.
  if (expand && !bulk) {
    bulk = std::make_unique_for_overwrite<BulkBuffer>();
  }
  return tls ? tls->read(buffer) : tcp->read(input());
}

std::chrono::milliseconds detail::shortest_timeout(const ServerOptions &options) noexcept
{
  std::chrono::milliseconds shortest{};
  for (auto duration : {options.idle_timeout, options.header_timeout, options.body_timeout}) {
    if (duration.count() && (!shortest.count() || duration < shortest)) {
      shortest = duration;
    }
  }
  return shortest;
}

namespace {

Result<Version> protocol(const detail::Stream &stream, Version requested)
{
  if (!stream.tls) {
    return requested == Version::http2 ? Version::http2 : Version::http1;
  }

  auto label = stream.tls->negotiated_protocol();
  if (label == "h2" && requested != Version::http1) {
    return Version::http2;
  }
  if ((label.empty() || label == "http/1.1") && requested != Version::http2) {
    return Version::http1;
  }
  return std::unexpected(std::make_error_code(std::errc::protocol_not_supported));
}

Task<void> handle(TcpStream socket, Handler &handler, const ServerOptions &options)
{
  if (!handler || !options.limits.header_bytes || !options.limits.streams || options.idle_timeout.count() < 0 ||
    options.header_timeout.count() < 0 || options.body_timeout.count() < 0) {
    co_await fail(std::errc::invalid_argument);
  }

  detail::Stream stream;
  stream.idle = options.idle_timeout;
  if (options.tls) {
    stream.tls.emplace(co_await tls::server(std::move(socket), *options.tls));
  } else {
    stream.tcp.emplace(std::move(socket));
  }

  auto version = protocol(stream, options.version);
  if (!version) {
    co_await fail(version.error());
  }

  if (*version == Version::http2) {
    co_await detail::serve2(stream, handler, options);
  } else {
    co_await detail::serve1(stream, handler, options);
  }
  // Closing an unused connection cancels its TLS read, which leaves no usable engine for close_notify.
  if (stream.tls && !stream.retired && !options.drain.stop_requested()) {
    co_await stream.tls->shutdown_send();
  }
}

} // namespace

std::optional<std::string_view> header(const Headers &headers, std::string_view name) noexcept
{
  for (const auto &field : headers) {
    if (detail::equal(field.name, name)) {
      return field.value;
    }
  }
  return std::nullopt;
}

Response text(std::string body, int status)
{
  Response response;
  response.status = status;
  response.headers.push_back({"content-type", "text/plain; charset=utf-8"});
  response.body = std::move(body);
  return response;
}

struct Client::State {
  using Clock = std::chrono::steady_clock;

  struct Idle {
    std::unique_ptr<detail::Stream> stream;
    Clock::time_point returned;
  };

  detail::Origin origin;
  ClientOptions options;
  std::vector<Idle> idle;
  detail::CookieJar cookies;
  std::unique_ptr<Semaphore> capacity;
  // Set by create() when HTTP/2 was selected; replacement connections keep that version.
  bool multiplexed = false;
  detail::SessionPtr session;
  std::size_t session_calls = 0;
  Clock::time_point session_used;
  Semaphore reconnect{1};
  std::mutex mutex;
  std::size_t active = 0;
  bool closed = false;

  ~State()
  {
    if (session) {
      detail::abort2(*session);
    }
  }

  struct Operation {
    State &state;

    ~Operation()
    {
      std::lock_guard lock(state.mutex);
      --state.active;
    }
  };

  bool admit()
  {
    std::lock_guard lock(mutex);
    if (closed) {
      return false;
    }
    ++active;
    return true;
  }

  Task<std::unique_ptr<detail::Stream>> connect()
  {
    auto stream = std::make_unique<detail::Stream>();
    auto socket = co_await tcp::connect(origin.host, origin.port);
    // Small WINDOW_UPDATE frames must not wait behind unacknowledged data.
    auto configured = socket.no_delay();
    if (!configured) {
      co_await fail(configured.error());
    }
    if (options.tls) {
      stream->tls.emplace(co_await tls::client(std::move(socket), *options.tls, origin.host));
    } else {
      stream->tcp.emplace(std::move(socket));
    }
    co_return stream;
  }

  // Keeps an HTTP/2 session alive for one call, even if later calls have moved to a replacement.
  struct SessionLease {
    State &state;
    detail::SessionPtr session;

    ~SessionLease()
    {
      if (!session) {
        return;
      }
      std::lock_guard lock(state.mutex);
      --state.session_calls;
      state.session_used = Clock::now();
    }
  };

  bool expired(Clock::time_point used) const
  {
    return options.idle_timeout.count() && Clock::now() - used >= options.idle_timeout;
  }

  bool take_session(SessionLease &lease)
  {
    std::lock_guard lock(mutex);
    const bool stale = !session_calls && expired(session_used);
    if (stale || !detail::usable2(*session)) {
      return false;
    }
    ++session_calls;
    lease.session = session;
    return true;
  }

  Task<void> checkout(SessionLease &lease)
  {
    if (take_session(lease)) {
      co_return;
    }
    // Calls that arrive together share one replacement.
    auto permit = co_await reconnect.acquire();
    if (take_session(lease)) {
      co_return;
    }
    auto stream = co_await connect();
    auto selected = protocol(*stream, Version::http2);
    if (!selected) {
      co_await fail(selected.error());
    }
    auto next = detail::connect2(std::move(stream), options.limits);
    if (!next) {
      co_await fail(next.error());
    }

    std::lock_guard lock(mutex);
    if (!session_calls) {
      detail::abort2(*session);
    }
    session = std::move(*next);
    ++session_calls;
    lease.session = session;
  }

  struct Lease {
    State &state;
    std::unique_ptr<detail::Stream> stream;

    ~Lease()
    {
      if (!stream || stream->retired) {
        return;
      }
      std::lock_guard lock(state.mutex);
      state.idle.push_back({std::move(stream), Clock::now()});
    }
  };

  Task<void> checkout(Lease &lease)
  {
    {
      std::lock_guard lock(mutex);
      if (!idle.empty()) {
        auto &slot = idle.back();
        if (!expired(slot.returned)) {
          lease.stream = std::move(slot.stream);
        }
        idle.pop_back();
      }
    }
    if (!lease.stream) {
      lease.stream = co_await connect();
      lease.stream->retired = true;
      auto selected = protocol(*lease.stream, Version::http1);
      if (!selected) {
        co_await fail(selected.error());
      }
    }
    lease.stream->retired = true;
  }

  bool attach_cookies(Request &request)
  {
    if (!options.max_cookies) {
      return true;
    }
    // A queued request must see replacements and deletions from the previous lease.
    auto count = request.headers.size();
    {
      std::lock_guard lock(mutex);
      if (!cookies.attach(request, options.limits.header_bytes)) {
        return false;
      }
    }
    return request.headers.size() == count || detail::valid_request(request, options.limits);
  }

  void remember(const Request &request, const Response &response)
  {
    if (options.max_cookies) {
      std::lock_guard lock(mutex);
      cookies.store(origin, request.path(), response.headers, options.max_cookies);
    }
  }

  Task<Response> send(Request &request)
  {
    auto fields = request.headers.size();
    if (!detail::valid_request(request, options.limits)) {
      co_await fail(std::errc::invalid_argument);
    }
    auto permit = co_await capacity->acquire();
    if (!attach_cookies(request)) {
      co_await fail(std::errc::message_size);
    }
    Response response;
    if (multiplexed) {
      SessionLease lease{*this, {}};
      co_await checkout(lease);
      response = co_await detail::exchange2(*lease.session, origin, request);
    } else {
      Lease lease{*this, {}};
      co_await checkout(lease);
      response = co_await detail::exchange1(*lease.stream, origin, request, options.limits);
    }
    request.headers.resize(fields);
    remember(request, response);
    co_return response;
  }
};

struct ResponseStream::State {
  struct Resources {
    // Release registration and transport before refunding the slot and dropping the owner.
    std::shared_ptr<Client::State> owner;
    Client::State::Operation operation;
    std::optional<Semaphore::Permit> permit;
    Client::State::Lease lease;
    Client::State::SessionLease session;
    std::unique_ptr<detail::Reader> reader;

    explicit Resources(std::shared_ptr<Client::State> client)
        : owner(std::move(client)), operation{*owner}, lease{*owner, {}}, session{*owner, {}}
    {
    }
  };

  Response head;
  std::optional<Resources> resources;
  std::error_code failure;
  std::atomic_flag busy{};
};

ResponseStream::ResponseStream(std::unique_ptr<State> state) : state_(std::move(state))
{
}

ResponseStream::ResponseStream(ResponseStream &&) noexcept = default;
ResponseStream::~ResponseStream() = default;

const Response &ResponseStream::response() const & noexcept
{
  return state_->head;
}

Task<std::size_t> ResponseStream::read(std::span<std::byte> buffer)
{
  if (!state_ || buffer.empty()) {
    co_await fail(std::errc::invalid_argument);
  }
  auto &state = *state_;
  if (state.busy.test_and_set()) {
    co_await fail(std::errc::operation_in_progress);
  }

  struct Unlock {
    std::atomic_flag &flag;

    ~Unlock()
    {
      flag.clear();
    }
  } unlock{state.busy};

  if (state.failure) {
    co_await fail(state.failure);
  }
  if (!state.resources) {
    co_return std::size_t{};
  }
  auto result = co_await as_result(state.resources->reader->read(buffer));
  if (!result || !*result) {
    state.resources.reset();
  }
  if (!result) {
    state.failure = result.error();
    co_await fail(state.failure);
  }
  co_return *result;
}

template <class T>
Task<T> Client::bounded(Task<T> operation) const
{
  if (!state_ || state_->options.request_timeout.count() == 0) {
    return operation;
  }
  return timeout(state_->options.request_timeout, std::move(operation));
}

Task<ResponseStream> Client::open(std::string target, Headers headers)
{
  return bounded(start(std::move(target), std::move(headers)));
}

Task<ResponseStream> Client::start(std::string target, Headers headers)
{
  if (!state_ || !state_->admit()) {
    co_await fail(std::errc::not_connected);
  }
  auto state = std::make_unique<ResponseStream::State>();
  auto &resources = state->resources.emplace(state_);
  Request request;
  request.target = std::move(target);
  request.headers = std::move(headers);
  auto limits = state_->options.limits;
  if (!detail::valid_request(request, limits)) {
    co_await fail(std::errc::invalid_argument);
  }
  resources.permit.emplace(co_await state_->capacity->acquire());
  if (!state_->attach_cookies(request)) {
    co_await fail(std::errc::message_size);
  }
  if (state_->multiplexed) {
    co_await state_->checkout(resources.session);
    resources.reader = co_await detail::open2(*resources.session.session, state_->origin, request, state->head);
  } else {
    co_await state_->checkout(resources.lease);
    resources.reader = co_await detail::open1(*resources.lease.stream, state_->origin, request, limits, state->head);
  }
  state_->remember(request, state->head);
  co_return ResponseStream(std::move(state));
}

Client::Client(std::shared_ptr<State> state) : state_(std::move(state))
{
}

Client::Client(Client &&) noexcept = default;
Client::~Client() = default;

Task<Client> Client::create(ClientOptions options)
{
  auto origin = detail::parse_url(options.base_url);
  if (!origin) {
    co_await fail(origin.error());
  }
  if (origin->target != "/" || (!origin->secure && options.tls) || !options.limits.header_bytes ||
    !options.limits.streams || !options.max_connections || options.idle_timeout.count() < 0 ||
    options.request_timeout.count() < 0 || origin->authority.size() > options.limits.header_bytes) {
    co_await fail(std::errc::invalid_argument);
  }

  if (origin->secure && !options.tls) {
    TlsClientOptions policy;
    if (options.version != Version::http1) {
      policy.alpn.emplace_back("h2");
    }
    if (options.version != Version::http2) {
      policy.alpn.emplace_back("http/1.1");
    }
    auto credentials = TlsContext::client(std::move(policy));
    if (!credentials) {
      co_await fail(credentials.error());
    }
    options.tls.emplace(std::move(*credentials));
  }

  auto state = std::make_shared<State>();
  state->origin = std::move(*origin);
  state->options = std::move(options);
  auto stream = co_await state->connect();
  auto selected = protocol(*stream, state->options.version);
  if (!selected) {
    co_await fail(selected.error());
  }
  if (*selected == Version::http2) {
    auto session = detail::connect2(std::move(stream), state->options.limits);
    if (!session) {
      co_await fail(session.error());
    }
    state->multiplexed = true;
    state->session = std::move(*session);
    state->session_used = State::Clock::now();
    state->capacity = std::make_unique<Semaphore>(state->options.limits.streams);
  } else {
    state->idle.push_back({std::move(stream), State::Clock::now()});
    state->capacity = std::make_unique<Semaphore>(state->options.max_connections);
  }
  co_return Client(std::move(state));
}

Task<std::vector<Response>> Client::batch(std::vector<Request> requests)
{
  if (!state_ || !state_->admit()) {
    co_await fail(std::errc::not_connected);
  }
  State::Operation operation{*state_};
  if (requests.size() > state_->options.limits.streams) {
    co_await fail(std::errc::message_size);
  }
  for (const auto &message : requests) {
    if (!detail::valid_request(message, state_->options.limits)) {
      co_await fail(std::errc::invalid_argument);
    }
  }

  std::vector<Response> responses(requests.size());
  if (!state_->multiplexed) {
    for (std::size_t i = 0; i < requests.size(); ++i) {
      responses[i] = co_await request(std::move(requests[i]));
    }
  } else {
    co_await weave::scope([&](TaskScope &group) -> Task<void> {
      for (std::size_t i = 0; i < requests.size(); ++i) {
        auto job = group.spawn([&, i]() -> Task<void> {
          responses[i] = co_await request(std::move(requests[i]));
        });
        if (!job) {
          co_await fail(job.error());
        }
      }
    });
  }
  co_return responses;
}

Task<void> Client::close()
{
  if (!state_) {
    co_return;
  }
  auto &state = *state_;
  bool busy;
  {
    std::lock_guard lock(state.mutex);
    busy = state.active != 0;
    if (!busy) {
      if (state.closed) {
        co_return;
      }
      state.closed = true;
    }
  }
  if (busy) {
    co_await fail(std::errc::operation_in_progress);
  }
  if (state.multiplexed) {
    co_await detail::finish2(*state.session);
  }
  for (auto &entry : state.idle) {
    auto &stream = *entry.stream;
    if (stream.tls) {
      co_await stream.tls->shutdown_send();
    }
    auto result = stream.tls ? stream.tls->close() : stream.tcp->close();
    if (!result) {
      co_await fail(result.error());
    }
  }
  state.idle.clear();
}

Task<Response> Client::request(Request request)
{
  return bounded(perform(std::move(request)));
}

Task<Response> Client::perform(Request request)
{
  if (!state_ || !state_->admit()) {
    co_await fail(std::errc::not_connected);
  }
  State::Operation operation{*state_};
  auto &options = state_->options;
  const bool follow = request.method == "GET" && request.body.empty() && !request.source && !request.sink;
  const bool decode = options.decompress && !request.sink && request.method != "HEAD";
  if (decode && !header(request.headers, "accept-encoding")) {
    request.headers.push_back({"accept-encoding", "gzip, deflate"});
  }
  for (unsigned hop = 0;; ++hop) {
    auto response = co_await state_->send(request);
    auto code = response.status;
    auto location = header(response.headers, "location");
    if (follow && location && options.redirects &&
      (code == 301 || code == 302 || code == 303 || code == 307 || code == 308)) {
      if (hop >= options.redirects) {
        co_await fail(std::errc::too_many_symbolic_link_levels);
      }
      auto next = detail::resolve(state_->origin, request.target, *location);
      if (!next) {
        co_await fail(next.error());
      }
      request.target = std::move(*next);
      continue;
    }
    if (decode && code != 304 && code != 204) {
      auto result = detail::decompress(response, options.limits.body_bytes);
      if (!result) {
        co_await fail(result.error());
      }
    }
    co_return response;
  }
}

Task<Response> Client::stream(std::string target, BodySink sink, Headers headers)
{
  if (!sink) {
    co_await fail(std::errc::invalid_argument);
  }
  Request message;
  message.target = std::move(target);
  message.headers = std::move(headers);
  message.sink = std::move(sink);
  co_return co_await request(std::move(message));
}

Task<Response> Client::get(std::string target, Headers headers)
{
  Request message;
  message.target = std::move(target);
  message.headers = std::move(headers);
  return request(std::move(message));
}

Task<Response> Client::get(std::string target, Query fields, Headers headers)
{
  if (!detail::append_query(target, fields)) {
    co_await fail(std::errc::invalid_argument);
  }
  co_return co_await get(std::move(target), std::move(headers));
}

Task<Response> Client::post(std::string target, std::string body, Headers headers)
{
  Request message;
  message.method = "POST";
  message.target = std::move(target);
  message.headers = std::move(headers);
  message.body = std::move(body);
  return request(std::move(message));
}

namespace {

Task<Response> send_once(std::string url, Request request)
{
  auto parsed = detail::parse_url(url);
  if (!parsed) {
    co_await fail(parsed.error());
  }
  request.target = std::move(parsed->target);
  ClientOptions options;
  options.base_url = (parsed->secure ? "https://" : "http://") + parsed->authority;
  auto client = co_await Client::create(std::move(options));
  co_return co_await client.request(std::move(request));
}

} // namespace

Task<Response> get(std::string url, Headers headers)
{
  Request request;
  request.headers = std::move(headers);
  return send_once(std::move(url), std::move(request));
}

Task<Response> get(std::string url, Query fields, Headers headers)
{
  if (!detail::append_query(url, fields)) {
    co_await fail(std::errc::invalid_argument);
  }
  co_return co_await get(std::move(url), std::move(headers));
}

Task<Response> post(std::string url, std::string body, Headers headers)
{
  Request request;
  request.method = "POST";
  request.body = std::move(body);
  request.headers = std::move(headers);
  return send_once(std::move(url), std::move(request));
}

Task<void> serve_connection(TcpStream stream, Handler handler, ServerOptions options)
{
  co_await handle(std::move(stream), handler, options);
}

Task<void> serve(TcpListener &listener, Handler handler, ServerOptions options)
{
  if (!handler || !options.max_connections || !options.limits.header_bytes || !options.limits.streams ||
    options.idle_timeout.count() < 0 || options.header_timeout.count() < 0 || options.body_timeout.count() < 0) {
    co_await fail(std::errc::invalid_argument);
  }
  Semaphore capacity(options.max_connections);
  co_await weave::scope([&](TaskScope &clients) -> Task<void> {
    // The drain token only cancels admission. Parent cancellation reaches
    // both scopes, so shutdown still drains pending native operations.
    auto admission = weave::scope([&](TaskScope &accepts) -> Task<void> {
      std::stop_callback stop(options.drain.native_token(), [&]() noexcept {
        accepts.cancel();
      });
      while (!options.drain.stop_requested()) {
        auto permit = co_await capacity.acquire();
        auto stream = co_await listener.accept({.no_delay = true});
        auto job = clients.spawn([&, owned = std::move(stream), slot = std::move(permit)]() mutable -> Task<void> {
          auto result = co_await as_result(handle(std::move(owned), handler, options));
          if (!result && options.on_error) {
            options.on_error(result.error());
          }
        });
        if (!job) {
          co_await fail(job.error());
        }
      }
    });
    auto result = co_await as_result(std::move(admission));
    if (!result && (!options.drain.stop_requested() || result.error() != std::errc::operation_canceled)) {
      co_await fail(result.error());
    }
  });
}

Task<void> serve(std::string address, u16 port, Handler handler, ServerOptions options)
{
  if (!handler || !options.limits.header_bytes || !options.limits.streams || address.find('\0') != std::string::npos) {
    co_await fail(std::errc::invalid_argument);
  }
  auto listener = co_await tcp::listen(address.c_str(), port, 512);
  co_await serve(listener, std::move(handler), std::move(options));
}

} // namespace weave::http
