#include <weave/redis/connection.hpp>
#include <weave/database/detail/url.hpp>
#include <weave/tls.hpp>
#include <weave/timer.hpp>
#include <weave/scope.hpp>
#include <weave/io/detail/context_access.hpp>
#include <openssl/crypto.h>
#include <variant>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <deque>
#include "reader.hpp"
#include "pubsub_state.hpp"
#include "command_wire.hpp"
#include "pool_access.hpp"

namespace weave::redis {

namespace {

class ClientCategory final : public std::error_category {
public:
  const char *name() const noexcept override
  {
    return "weave.redis";
  }

  std::string message(int value) const override
  {
    switch (static_cast<ClientError>(value)) {
    case ClientError::invalid_options:
      return "Invalid Redis connection options";
    case ClientError::invalid_command:
      return "Invalid Redis command";
    case ClientError::unsupported:
      return "Unsupported Redis session mode";
    case ClientError::protocol:
      return "Invalid Redis RESP reply";
    case ClientError::resource_limit:
      return "Redis request or reply limit exceeded";
    case ClientError::tls_required:
      return "Verified TLS is required";
    case ClientError::closed:
      return "Redis connection is closed";
    case ClientError::busy:
      return "Redis connection is busy";
    case ClientError::server_error:
      return "Redis server error; inspect last_failure()";
    case ClientError::cross_slot:
      return "Redis command keys do not share one cluster slot";
    case ClientError::redirection_limit:
      return "Redis cluster redirection limit exceeded";
    case ClientError::sentinel_unreachable:
      return "No Redis Sentinel could be reached";
    case ClientError::unknown_service:
      return "Reachable Redis Sentinels do not know this service";
    }
    return "Unknown Redis client error";
  }
};

// Exact-size storage avoids growing credential-bearing buffers. Clear every encoded command on release.
struct CommandBytes {
  std::vector<char> bytes;

  explicit CommandBytes(std::size_t size) : bytes(size)
  {
  }

  CommandBytes(CommandBytes &&) noexcept = default;
  CommandBytes(const CommandBytes &) = delete;

  ~CommandBytes()
  {
    if (!bytes.empty()) {
      OPENSSL_cleanse(bytes.data(), bytes.size());
    }
  }
};

Result<CommandBytes> encode(std::span<const std::string_view> arguments, const Options &options)
{
  auto size = detail::request_size(arguments, options);
  if (!size) {
    return std::unexpected(size.error());
  }

  const auto count = std::to_string(arguments.size());
  CommandBytes output{*size};
  char *next = output.bytes.data();
  auto append = [&](std::string_view text) {
    if (!text.empty()) {
      std::memcpy(next, text.data(), text.size());
    }
    next += text.size();
  };

  append("*");
  append(count);
  append("\r\n");
  for (auto argument : arguments) {
    append("$");
    append(std::to_string(argument.size()));
    append("\r\n");
    append(argument);
    append("\r\n");
  }

  return output;
}

Result<std::vector<CommandBytes>> encode_commands(
  const std::vector<Command> &commands,
  const Options &options,
  bool transaction)
{
  if (commands.size() > options.max_batch_commands) {
    return std::unexpected(make_error_code(ClientError::resource_limit));
  }

  std::vector<CommandBytes> encoded;
  encoded.reserve(commands.size() + (transaction ? 2 : 0));
  std::size_t total = 0;
  auto append = [&](std::span<const std::string_view> arguments) -> Result<void> {
    auto command = encode(arguments, options);
    if (!command) {
      return std::unexpected(command.error());
    }
    if (command->bytes.size() > options.max_request_bytes - total) {
      return std::unexpected(make_error_code(ClientError::resource_limit));
    }

    total += command->bytes.size();
    encoded.push_back(std::move(*command));

    return {};
  };

  if (transaction) {
    const std::array<std::string_view, 1> start{"MULTI"};
    if (auto result = append(start); !result) {
      return std::unexpected(result.error());
    }
  }

  constexpr std::array controls{"MULTI", "EXEC", "DISCARD", "WATCH", "UNWATCH"};
  for (const auto &command : commands) {
    if (auto checked = detail::validate_command(command); !checked) {
      return std::unexpected(checked.error());
    }
    if (transaction) {
      for (auto control : controls) {
        if (detail::equal_command(command.front(), control)) {
          return std::unexpected(make_error_code(ClientError::invalid_command));
        }
      }
    }
    if (command.size() > options.max_arguments) {
      return std::unexpected(make_error_code(ClientError::resource_limit));
    }

    std::vector<std::string_view> arguments;
    arguments.reserve(command.size());
    for (const auto &argument : command) {
      arguments.push_back(argument);
    }
    if (auto result = append(arguments); !result) {
      return std::unexpected(result.error());
    }
  }

  if (transaction) {
    const std::array<std::string_view, 1> finish{"EXEC"};
    if (auto result = append(finish); !result) {
      return std::unexpected(result.error());
    }
  }

  return encoded;
}

} // namespace

std::error_code make_error_code(ClientError error) noexcept
{
  static const ClientCategory category;
  return {static_cast<int>(error), category};
}

struct Password::Storage {
  std::vector<char> bytes;

  explicit Storage(std::string_view password) : bytes(password.begin(), password.end())
  {
  }

  ~Storage()
  {
    if (!bytes.empty()) {
      OPENSSL_cleanse(bytes.data(), bytes.size());
    }
  }
};

Password::Password(std::string_view password) : storage_(std::make_shared<const Storage>(password))
{
}

Password::Password(const char *password)
    : storage_(password ? std::make_shared<const Storage>(std::string_view{password}) : nullptr)
{
}

std::string_view Password::view() const noexcept
{
  if (!storage_ || storage_->bytes.empty()) {
    return {};
  }
  return {storage_->bytes.data(), storage_->bytes.size()};
}

struct Connection::Impl {
  Options options;
  Context *context = nullptr;
  std::optional<TcpStream> plain;
  std::optional<TlsStream<TcpStream>> secure;
  std::atomic<std::size_t> borrowers{0};
  bool busy = false;
  bool closed = false;
  bool pooled = false;
  std::optional<Failure> diagnostic;
  detail::Reader<Impl> reader{*this, options};
  detail::Subscriptions subscriptions;

  struct Push {
    Value value;
    std::size_t bytes;
  };

  std::deque<Push> pushes;
  std::size_t push_bytes = 0;

  explicit Impl(Options configuration) : options(std::move(configuration))
  {
  }

  Result<void> retire() noexcept
  {
    closed = true;
    if (secure) {
      return secure->close();
    }
    if (plain) {
      return plain->close();
    }
    return {};
  }

  struct Guard {
    Impl &impl;
    bool completed = false;

    ~Guard()
    {
      if (!completed) {
        static_cast<void>(impl.retire());
      }
      impl.busy = false;
    }
  };

  Task<std::size_t> read(std::span<std::byte> output)
  {
    return secure ? secure->read(output) : plain->read(output);
  }

  Task<void> write_all(std::span<const std::byte> bytes)
  {
    return secure ? secure->write_all(bytes) : plain->write_all(bytes);
  }

  Result<void> enqueue_push(Value value, std::size_t bytes)
  {
    if (pushes.size() == options.max_pending_pushes || bytes > options.max_pending_push_bytes - push_bytes) {
      return std::unexpected(make_error_code(ClientError::resource_limit));
    }

    push_bytes += bytes;
    pushes.push_back({std::move(value), bytes});

    return {};
  }

  Value pop_push()
  {
    auto push = std::move(pushes.front());
    pushes.pop_front();
    push_bytes -= push.bytes;

    return std::move(push.value);
  }

  Task<Value> reply()
  {
    for (;;) {
      const auto before = reader.remaining_bytes();
      auto value = co_await reader.next();
      if (value.kind != ValueKind::push) {
        co_return value;
      }
      if (auto queued = enqueue_push(std::move(value), before - reader.remaining_bytes()); !queued) {
        co_await fail(queued.error());
      }
    }
  }

  Task<void> drain_buffered_pushes()
  {
    while (reader.buffered()) {
      if (options.protocol != Protocol::resp3) {
        co_await fail(make_error_code(ClientError::protocol));
      }

      const auto before = reader.remaining_bytes();
      auto value = co_await reader.next();
      if (value.kind != ValueKind::push) {
        co_await fail(make_error_code(ClientError::protocol));
      }
      if (auto queued = enqueue_push(std::move(value), before - reader.remaining_bytes()); !queued) {
        co_await fail(queued.error());
      }
    }
  }

  Task<std::vector<Value>> exchange(std::span<const CommandBytes> commands)
  {
    std::vector<Value> values;
    values.reserve(commands.size());

    auto send = [&]() -> Task<void> {
      for (const auto &command : commands) {
        co_await write_all(std::as_bytes(std::span{command.bytes}));
      }
    };
    auto receive = [&]() -> Task<void> {
      for (std::size_t index = 0; index < commands.size(); ++index) {
        values.push_back(co_await reply());
      }
    };

    co_await when_all(send(), receive());
    co_await drain_buffered_pushes();

    co_return values;
  }

  Result<void> remember_error(const Value &value)
  {
    if (value.kind != ValueKind::error && value.kind != ValueKind::bulk_error) {
      return {};
    }

    const auto delimiter = value.text.find(' ');
    diagnostic = Failure{value.text.substr(0, delimiter), value.text};

    return std::unexpected(make_error_code(ClientError::server_error));
  }

  Task<Value> request(std::span<const std::string_view> arguments)
  {
    weave::detail::ContextAccess::check_execution(*context);
    if (closed) {
      co_await fail(make_error_code(ClientError::closed));
    }
    if (busy) {
      co_await fail(make_error_code(ClientError::busy));
    }

    co_await cancellation_point();
    auto encoded = encode(arguments, options);
    if (!encoded) {
      co_await fail(encoded.error());
    }

    busy = true;
    Guard guard{*this};
    diagnostic.reset();
    reader.reset_budget();

    const std::array<CommandBytes, 1> commands{std::move(*encoded)};
    auto values = co_await exchange(commands);
    guard.completed = true;

    if (auto checked = remember_error(values.front()); !checked) {
      co_await fail(checked.error());
    }
    co_return std::move(values.front());
  }

  Task<Value> command(const Command &arguments)
  {
    if (closed) {
      co_await fail(make_error_code(ClientError::closed));
    }
    if (auto checked = detail::validate_command(arguments); !checked) {
      co_await fail(checked.error());
    }
    if (arguments.size() > options.max_arguments) {
      co_await fail(make_error_code(ClientError::resource_limit));
    }

    std::vector<std::string_view> views;
    views.reserve(arguments.size());
    for (const auto &argument : arguments) {
      views.push_back(argument);
    }

    co_return co_await request(views);
  }

  Result<void> expect_status(const Value &value, std::string_view expected)
  {
    if (value.kind == ValueKind::simple_string && value.text == expected) {
      return {};
    }

    static_cast<void>(retire());
    return std::unexpected(make_error_code(ClientError::protocol));
  }

  Task<void> initialize(Password password, ConnectPhase *phase);
};

Connection::Borrow::Borrow(Connection &connection) noexcept : impl(connection.impl_.get())
{
  if (impl) {
    impl->borrowers.fetch_add(1, std::memory_order_relaxed);
  }
}

Connection::Borrow::Borrow(Borrow &&other) noexcept : impl(std::exchange(other.impl, nullptr))
{
}

Connection::Borrow::~Borrow()
{
  if (impl) {
    impl->borrowers.fetch_sub(1, std::memory_order_relaxed);
  }
}

Connection::Connection(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl))
{
}

Connection::Connection(Connection &&other) noexcept
{
  weave::detail::require(
    !other.impl_ || (other.impl_->borrowers.load() == 0 && !other.impl_->busy && !other.impl_->pooled),
    "a Redis Connection was moved while a command still uses it, or out of its pool lease");
  impl_ = std::move(other.impl_);
}

Connection::~Connection()
{
  weave::detail::require(
    !impl_ || (impl_->borrowers.load() == 0 && !impl_->busy),
    "a Redis Connection was destroyed while a command still uses it");
}

Result<void> Connection::configure(Options &options)
{
  const bool authentication = options.password.storage_ != nullptr;
  const bool invalid_endpoint = options.host.empty() || options.host.find('\0') != std::string::npos ||
    options.port == 0;
  const bool invalid_limits = options.connect_timeout.count() <= 0 || options.command_timeout.count() < 0 ||
    options.max_request_bytes < 16 || options.max_response_bytes < 16 || options.max_arguments == 0 ||
    options.max_values == 0 || options.max_depth == 0 || options.max_depth > 128 || options.max_line_bytes < 3 ||
    options.max_batch_commands == 0;
  const bool invalid_transport = options.plaintext && options.tls;
  const bool missing_password = !options.user.empty() && !authentication;
  const bool invalid_protocol = options.protocol != Protocol::resp2 && options.protocol != Protocol::resp3;
  if (invalid_endpoint || invalid_limits || invalid_transport || missing_password || invalid_protocol) {
    return std::unexpected(make_error_code(ClientError::invalid_options));
  }
  if (authentication && options.plaintext) {
    return std::unexpected(make_error_code(ClientError::tls_required));
  }

  if (!options.plaintext && !options.tls) {
    auto context = TlsContext::client();
    if (!context) {
      return std::unexpected(context.error());
    }
    options.tls = std::move(*context);
  }

  if (options.tls && options.tls->verification() != TlsVerification::hostname) {
    return std::unexpected(make_error_code(ClientError::tls_required));
  }

  return {};
}

bool Connection::retryable_connect_failure(Error error, ConnectPhase phase) noexcept
{
  if (phase == ConnectPhase::setup || phase == ConnectPhase::authentication) {
    return false;
  }

  if (phase == ConnectPhase::transport) {
    // DNS/native endpoint errors have platform-specific categories. No TLS/AUTH has advanced in this phase.
    return error != std::errc::operation_canceled && error != std::errc::invalid_argument &&
      error != std::errc::not_enough_memory && error != std::errc::no_buffer_space &&
      error != std::errc::too_many_files_open && error != std::errc::too_many_files_open_in_system &&
      error != std::errc::permission_denied && error != std::errc::operation_not_permitted;
  }

  return error == std::errc::connection_refused || error == std::errc::connection_reset ||
    error == std::errc::connection_aborted || error == std::errc::network_unreachable ||
    error == std::errc::host_unreachable || error == std::errc::address_not_available ||
    error == std::errc::broken_pipe || error == std::errc::timed_out;
}

Task<void> Connection::Impl::initialize(Password password, ConnectPhase *phase)
{
  if (password.storage_) {
    if (phase) {
      *phase = ConnectPhase::authentication;
    }

    std::array<std::string_view, 3> arguments{"AUTH", options.user, password.view()};
    if (options.user.empty()) {
      arguments[1] = arguments[2];
    }
    const auto count = options.user.empty() ? 2 : 3;
    auto reply = co_await request(std::span{arguments}.first(count));
    if (auto checked = expect_status(reply, "OK"); !checked) {
      co_await fail(checked.error());
    }

    password = {};
  }

  if (options.protocol == Protocol::resp3) {
    if (phase) {
      *phase = ConnectPhase::negotiation;
    }

    const std::array<std::string_view, 2> arguments{"HELLO", "3"};
    auto reply = co_await request(arguments);
    if (reply.kind != ValueKind::map) {
      co_await fail(make_error_code(ClientError::protocol));
    }

    bool protocol_seen = false;
    for (std::size_t index = 0; index < reply.elements.size(); index += 2) {
      const auto &key = reply.elements[index];
      const auto &value = reply.elements[index + 1];
      if ((key.kind == ValueKind::bulk_string || key.kind == ValueKind::simple_string) && key.text == "proto") {
        if (protocol_seen || value.kind != ValueKind::integer || value.integer != 3) {
          co_await fail(make_error_code(ClientError::protocol));
        }
        protocol_seen = true;
      }
    }

    if (!protocol_seen) {
      co_await fail(make_error_code(ClientError::protocol));
    }
  }

  if (options.database != 0) {
    if (phase) {
      *phase = ConnectPhase::selection;
    }

    const auto database = std::to_string(options.database);
    const std::array<std::string_view, 2> arguments{"SELECT", database};
    auto reply = co_await request(arguments);
    if (auto checked = expect_status(reply, "OK"); !checked) {
      co_await fail(checked.error());
    }
  }
}

Task<Connection> Connection::establish(Options options, ConnectPhase *phase)
{
  if (auto configured = configure(options); !configured) {
    co_await fail(configured.error());
  }

  auto impl = std::make_unique<Impl>(std::move(options));
  impl->context = weave::detail::current_context;
  weave::detail::require(impl->context != nullptr, "redis::connect() needs a running Context");

  if (phase) {
    *phase = ConnectPhase::transport;
  }
  impl->plain.emplace(co_await tcp::connect(*impl->context, impl->options.host, impl->options.port));
  if (auto configured = impl->plain->no_delay(); !configured) {
    co_await fail(configured.error());
  }

  if (impl->options.tls) {
    if (phase) {
      *phase = ConnectPhase::tls;
    }
    impl->secure.emplace(co_await tls::client(std::move(*impl->plain), *impl->options.tls, impl->options.host));
    impl->plain.reset();
  }

  co_await impl->initialize(std::exchange(impl->options.password, {}), phase);
  if (phase) {
    *phase = ConnectPhase::ready;
  }

  co_return Connection{std::move(impl)};
}

Result<Options> Options::parse(std::string_view url)
{
  const auto invalid = std::unexpected(make_error_code(ClientError::invalid_options));
  db::detail::UrlParts parts;
  if (!db::detail::parse_url(url, parts) || (parts.scheme != "redis" && parts.scheme != "rediss")) {
    return invalid;
  }

  Options options;
  options.host = parts.host;
  options.port = parts.port.value_or(options.port);
  options.user = parts.user;
  options.plaintext = parts.scheme == "redis";
  if (parts.password) {
    options.password = Password(std::string_view(*parts.password));
  }
  if (!parts.path.empty()) {
    if (weave::detail::parse_number(parts.path, options.database) != std::errc{}) {
      return invalid;
    }
  }

  bool chosen = false;
  for (const auto &[name, value] : parts.options) {
    if (name != "protocol" || chosen || (value != "2" && value != "3")) {
      return invalid;
    }
    chosen = true;
    options.protocol = value == "3" ? Protocol::resp3 : Protocol::resp2;
  }
  return options;
}

Task<Connection> connect(Options options)
{
  const auto deadline = options.connect_timeout;
  if (deadline.count() <= 0) {
    return Connection::establish(std::move(options));
  }
  return timeout(deadline, Connection::establish(std::move(options)));
}

Task<Connection> connect(db::ConnectionUrl url)
{
  auto options = Options::parse(url.text());
  if (!options) {
    return db::detail::failed<Connection>(options.error());
  }
  return connect(std::move(*options));
}

template <class T>
Task<T> Connection::bounded(Impl *impl, Task<T> operation)
{
  if (!impl || impl->options.command_timeout.count() == 0) {
    return operation;
  }
  return timeout(impl->options.command_timeout, std::move(operation));
}

Task<Value> Connection::execute_impl(Borrow borrow, std::vector<std::string> arguments)
{
  if (!borrow.impl || borrow.impl->closed) {
    co_await fail(make_error_code(ClientError::closed));
  }
  co_return co_await borrow.impl->command(arguments);
}

Task<void> Connection::reset_impl(Borrow borrow, Password password)
{
  if (!borrow.impl || borrow.impl->closed) {
    co_await fail(make_error_code(ClientError::closed));
  }

  auto &impl = *borrow.impl;
  weave::detail::ContextAccess::check_execution(*impl.context);
  if (impl.busy || impl.borrowers.load(std::memory_order_relaxed) != 1) {
    co_await fail(make_error_code(ClientError::busy));
  }

  co_await cancellation_point();

  struct ResetGuard {
    Impl &impl;
    bool completed = false;

    ~ResetGuard()
    {
      if (!completed) {
        static_cast<void>(impl.retire());
      }
    }
  } guard{impl};

  const std::array<std::string_view, 1> arguments{"RESET"};
  auto reply = co_await impl.request(arguments);
  if (auto checked = impl.expect_status(reply, "RESET"); !checked) {
    co_await fail(checked.error());
  }

  impl.pushes.clear();
  impl.push_bytes = 0;
  impl.diagnostic.reset();
  impl.subscriptions = {};

  co_await impl.initialize(std::move(password), nullptr);
  guard.completed = true;
}

Result<void> detail::PoolAccess::configure(Options &options)
{
  return Connection::configure(options);
}

void detail::PoolAccess::enroll(Connection &connection) noexcept
{
  weave::detail::require(connection.impl_ != nullptr);
  connection.impl_->pooled = true;
}

bool detail::PoolAccess::recycle(Connection &connection) noexcept
{
  weave::detail::require(connection.impl_ != nullptr);
  auto &impl = *connection.impl_;
  weave::detail::require(impl.borrowers.load(std::memory_order_relaxed) == 0 && !impl.busy);
  return !impl.closed;
}

Task<void> detail::PoolAccess::reset(Connection &connection, Password password)
{
  return Connection::reset_impl(Connection::Borrow{connection}, std::move(password));
}

template <class T>
Task<T> Connection::typed_run(Borrow borrow, Result<Command> command, Result<T> (*decode)(Value, const Command &))
{
  if (!borrow.impl || borrow.impl->closed) {
    co_await fail(make_error_code(ClientError::closed));
  }
  if (!command) {
    co_await fail(command.error());
  }

  auto reply = co_await borrow.impl->command(*command);
  auto value = decode(std::move(reply), *command);
  if (!value) {
    static_cast<void>(borrow.impl->retire());
    co_await fail(value.error());
  }

  if constexpr (std::is_void_v<T>) {
    co_return;
  } else {
    co_return std::move(*value);
  }
}

template <class T>
Task<T> Connection::typed_impl(
  Borrow borrow,
  Result<Command> command,
  Result<T> (*decode)(Value, const Command &),
  bool blocking)
{
  auto *impl = blocking ? nullptr : borrow.impl;
  return bounded(impl, typed_run(std::move(borrow), std::move(command), decode));
}

template Task<void> Connection::typed_impl(Borrow, Result<Command>, Result<void> (*)(Value, const Command &), bool);
template Task<bool> Connection::typed_impl(Borrow, Result<Command>, Result<bool> (*)(Value, const Command &), bool);
template Task<i64> Connection::typed_impl(Borrow, Result<Command>, Result<i64> (*)(Value, const Command &), bool);
template Task<std::string> Connection::typed_impl(
  Borrow,
  Result<Command>,
  Result<std::string> (*)(Value, const Command &),
  bool);
template Task<std::optional<std::string>> Connection::typed_impl(
  Borrow,
  Result<Command>,
  Result<std::optional<std::string>> (*)(Value, const Command &),
  bool);
template Task<std::optional<f64>> Connection::typed_impl(
  Borrow,
  Result<Command>,
  Result<std::optional<f64>> (*)(Value, const Command &),
  bool);
template Task<std::vector<std::string>> Connection::typed_impl(
  Borrow,
  Result<Command>,
  Result<std::vector<std::string>> (*)(Value, const Command &),
  bool);
template Task<std::vector<std::optional<std::string>>> Connection::typed_impl(
  Borrow,
  Result<Command>,
  Result<std::vector<std::optional<std::string>>> (*)(Value, const Command &),
  bool);
template Task<Fields> Connection::typed_impl(Borrow, Result<Command>, Result<Fields> (*)(Value, const Command &), bool);
template Task<ScanPage> Connection::typed_impl(
  Borrow,
  Result<Command>,
  Result<ScanPage> (*)(Value, const Command &),
  bool);
template Task<std::vector<StreamEntry>> Connection::typed_impl(
  Borrow,
  Result<Command>,
  Result<std::vector<StreamEntry>> (*)(Value, const Command &),
  bool);
template Task<std::vector<StreamRead>> Connection::typed_impl(
  Borrow,
  Result<Command>,
  Result<std::vector<StreamRead>> (*)(Value, const Command &),
  bool);
template Task<PendingSummary> Connection::typed_impl(
  Borrow,
  Result<Command>,
  Result<PendingSummary> (*)(Value, const Command &),
  bool);
template Task<AutoClaim> Connection::typed_impl(
  Borrow,
  Result<Command>,
  Result<AutoClaim> (*)(Value, const Command &),
  bool);

Task<Value> Connection::execute(std::vector<std::string> arguments)
{
  return bounded(impl_.get(), execute_impl(Borrow{*this}, std::move(arguments)));
}

Task<std::vector<Value>> Connection::pipeline_impl(Borrow borrow, std::vector<Command> commands)
{
  if (!borrow.impl || borrow.impl->closed) {
    co_await fail(make_error_code(ClientError::closed));
  }

  auto &impl = *borrow.impl;
  weave::detail::ContextAccess::check_execution(*impl.context);
  if (impl.busy) {
    co_await fail(make_error_code(ClientError::busy));
  }

  co_await cancellation_point();
  auto encoded = encode_commands(commands, impl.options, false);
  if (!encoded) {
    co_await fail(encoded.error());
  }
  if (commands.empty()) {
    co_return std::vector<Value>{};
  }

  impl.busy = true;
  Impl::Guard guard{impl};
  impl.diagnostic.reset();
  impl.reader.reset_budget();

  auto replies = co_await impl.exchange(*encoded);
  for (const auto &reply : replies) {
    static_cast<void>(impl.remember_error(reply));
  }

  guard.completed = true;
  co_return replies;
}

Task<std::vector<Value>> Connection::pipeline(std::vector<Command> commands)
{
  return bounded(impl_.get(), pipeline_impl(Borrow{*this}, std::move(commands)));
}

Task<Value> Connection::transaction_impl(Borrow borrow, std::vector<Command> commands)
{
  if (!borrow.impl || borrow.impl->closed) {
    co_await fail(make_error_code(ClientError::closed));
  }

  auto &impl = *borrow.impl;
  weave::detail::ContextAccess::check_execution(*impl.context);
  if (impl.busy) {
    co_await fail(make_error_code(ClientError::busy));
  }

  co_await cancellation_point();
  auto encoded = encode_commands(commands, impl.options, true);
  if (!encoded) {
    co_await fail(encoded.error());
  }

  impl.busy = true;
  Impl::Guard guard{impl};
  impl.diagnostic.reset();
  impl.reader.reset_budget();

  auto start = co_await impl.exchange(std::span{*encoded}.first(1));
  if (auto checked = impl.remember_error(start.front()); !checked) {
    guard.completed = true;
    co_await fail(checked.error());
  }
  if (auto checked = impl.expect_status(start.front(), "OK"); !checked) {
    co_await fail(checked.error());
  }

  auto replies = co_await impl.exchange(std::span{*encoded}.subspan(1));
  bool queue_error = false;
  for (std::size_t index = 0; index < commands.size(); ++index) {
    if (auto checked = impl.remember_error(replies[index]); !checked) {
      queue_error = true;
    } else if (auto status = impl.expect_status(replies[index], "QUEUED"); !status) {
      co_await fail(status.error());
    }
  }

  auto &result = replies.back();
  if (auto checked = impl.remember_error(result); !checked) {
    // EXECABORT explicitly discarded MULTI; unknown EXEC failures cannot promise session recovery.
    guard.completed = impl.diagnostic->code == "EXECABORT";
    co_await fail(checked.error());
  }
  const bool completed = result.kind == ValueKind::array || result.kind == ValueKind::null_array ||
    result.kind == ValueKind::null;
  const bool wrong_count = result.kind == ValueKind::array && result.elements.size() != commands.size();
  if (!completed || queue_error || wrong_count) {
    co_await fail(make_error_code(ClientError::protocol));
  }

  guard.completed = true;
  co_return std::move(result);
}

Task<Value> Connection::transaction(std::vector<Command> commands)
{
  return bounded(impl_.get(), transaction_impl(Borrow{*this}, std::move(commands)));
}

Task<Value> Connection::next_push_impl(Borrow borrow)
{
  if (!borrow.impl || borrow.impl->closed) {
    co_await fail(make_error_code(ClientError::closed));
  }

  auto &impl = *borrow.impl;
  weave::detail::ContextAccess::check_execution(*impl.context);
  if (impl.options.protocol != Protocol::resp3) {
    co_await fail(make_error_code(ClientError::unsupported));
  }
  if (impl.busy) {
    co_await fail(make_error_code(ClientError::busy));
  }

  co_await cancellation_point();
  if (!impl.pushes.empty()) {
    co_return impl.pop_push();
  }

  impl.busy = true;
  Impl::Guard guard{impl};
  impl.reader.reset_budget();

  auto value = co_await impl.reader.next();
  if (value.kind != ValueKind::push) {
    co_await fail(make_error_code(ClientError::protocol));
  }

  guard.completed = true;
  co_return value;
}

Task<Value> Connection::next_push()
{
  return next_push_impl(Borrow{*this});
}

Task<void> Connection::subscription_update_impl(
  Borrow borrow,
  std::vector<std::string> names,
  SubscriptionMode mode,
  bool remove)
{
  if (!borrow.impl || borrow.impl->closed) {
    co_await fail(make_error_code(ClientError::closed));
  }

  auto &impl = *borrow.impl;
  auto &state = impl.subscriptions;
  weave::detail::ContextAccess::check_execution(*impl.context);
  if (impl.busy) {
    co_await fail(make_error_code(ClientError::busy));
  }

  co_await cancellation_point();

  const auto command = detail::subscription_command(mode, remove);
  if (command.empty() || (!remove && names.empty()) || (state.mode && state.mode != mode)) {
    co_await fail(make_error_code(ClientError::invalid_command));
  }
  if (names.size() >= impl.options.max_arguments) {
    co_await fail(make_error_code(ClientError::resource_limit));
  }

  // Preflight the final retained inventory, without changing live state before acknowledgements arrive.
  auto proposed = state.names;
  auto name_bytes = state.name_bytes;
  if (remove && names.empty()) {
    proposed.clear();
    name_bytes = 0;
  } else {
    for (const auto &name : names) {
      const auto existing = proposed.find(name);
      if (remove && existing != proposed.end()) {
        name_bytes -= existing->size();
        proposed.erase(existing);
      } else if (!remove && existing == proposed.end()) {
        if (proposed.size() >= impl.options.max_subscriptions ||
          name.size() > impl.options.max_subscription_bytes - name_bytes) {
          co_await fail(make_error_code(ClientError::resource_limit));
        }

        name_bytes += name.size();
        proposed.insert(name);
      }
    }
  }

  std::vector<std::string_view> arguments{command};
  for (const auto &name : names) {
    arguments.push_back(name);
  }
  auto encoded = encode(arguments, impl.options);
  if (!encoded) {
    co_await fail(encoded.error());
  }

  const bool all = remove && names.empty();
  auto pending = all ? state.names : std::set<std::string>{};
  const auto acknowledgements = all ? (std::max)(std::size_t{1}, pending.size()) : names.size();

  impl.busy = true;
  Impl::Guard guard{impl};
  impl.diagnostic.reset();
  impl.reader.reset_budget();
  state.mode = mode;

  auto receive = [&]() -> Task<void> {
    std::size_t received = 0;
    while (received != acknowledgements) {
      const auto before = impl.reader.remaining_bytes();
      auto value = co_await impl.reader.next();
      if (auto checked = impl.remember_error(value); !checked) {
        co_await fail(checked.error());
      }

      auto frame = state.decode(std::move(value), impl.options.protocol);
      if (!frame) {
        co_await fail(frame.error());
      }
      if (auto message = std::get_if<Message>(&*frame)) {
        auto queued = state.enqueue(std::move(*message), before - impl.reader.remaining_bytes(), impl.options);
        if (!queued) {
          co_await fail(queued.error());
        }
        continue;
      }

      auto &ack = std::get<detail::SubscriptionAck>(*frame);
      if (ack.remove != remove) {
        co_await fail(make_error_code(ClientError::protocol));
      }
      if (all) {
        bool valid = !ack.name;
        if (!pending.empty()) {
          valid = ack.name && pending.erase(*ack.name) == 1;
        }

        if (!valid) {
          co_await fail(make_error_code(ClientError::protocol));
        }
      } else if (!ack.name || *ack.name != names[received]) {
        co_await fail(make_error_code(ClientError::protocol));
      }

      if (ack.name) {
        if (remove) {
          state.names.erase(*ack.name);
        } else {
          state.names.insert(*ack.name);
        }
      }

      if (static_cast<u64>(ack.count) != state.names.size()) {
        co_await fail(make_error_code(ClientError::protocol));
      }
      ++received;
    }
  };

  co_await when_all(impl.write_all(std::as_bytes(std::span{encoded->bytes})), receive());
  state.name_bytes = name_bytes;
  guard.completed = true;
}

Task<std::optional<Message>> Connection::subscription_next_impl(Borrow borrow)
{
  if (!borrow.impl || borrow.impl->closed) {
    co_await fail(make_error_code(ClientError::closed));
  }

  auto &impl = *borrow.impl;
  auto &state = impl.subscriptions;
  weave::detail::ContextAccess::check_execution(*impl.context);
  if (impl.busy) {
    co_await fail(make_error_code(ClientError::busy));
  }

  co_await cancellation_point();
  if (!state.messages.empty()) {
    co_return state.pop();
  }
  if (state.names.empty()) {
    co_return std::nullopt;
  }

  impl.busy = true;
  Impl::Guard guard{impl};
  impl.reader.reset_budget();

  auto value = co_await impl.reader.next();
  if (auto checked = impl.remember_error(value); !checked) {
    co_await fail(checked.error());
  }

  auto frame = state.decode(std::move(value), impl.options.protocol);
  if (!frame || !std::holds_alternative<Message>(*frame)) {
    co_await fail(make_error_code(ClientError::protocol));
  }

  guard.completed = true;
  co_return std::get<Message>(std::move(*frame));
}

Result<std::optional<Message>> Connection::take_message()
{
  if (!impl_ || impl_->closed) {
    return std::unexpected(make_error_code(ClientError::closed));
  }
  if (impl_->busy) {
    return std::unexpected(make_error_code(ClientError::busy));
  }
  if (impl_->subscriptions.messages.empty()) {
    return std::optional<Message>{};
  }

  return std::optional<Message>{impl_->subscriptions.pop()};
}

Result<std::optional<Value>> Connection::take_push()
{
  if (!impl_ || impl_->pushes.empty()) {
    if (impl_ && impl_->busy) {
      return std::unexpected(make_error_code(ClientError::busy));
    }
    return std::optional<Value>{};
  }
  if (impl_->busy) {
    return std::unexpected(make_error_code(ClientError::busy));
  }

  return std::optional<Value>{impl_->pop_push()};
}

Task<void> Connection::ping_impl(Borrow borrow)
{
  if (!borrow.impl) {
    co_await fail(make_error_code(ClientError::closed));
  }

  const std::array<std::string_view, 1> arguments{"PING"};
  auto reply = co_await borrow.impl->request(arguments);
  if (auto checked = borrow.impl->expect_status(reply, "PONG"); !checked) {
    co_await fail(checked.error());
  }
}

Task<void> Connection::ping()
{
  return bounded(impl_.get(), ping_impl(Borrow{*this}));
}

Task<std::optional<std::string>> Connection::get_impl(Borrow borrow, std::string key)
{
  if (!borrow.impl) {
    co_await fail(make_error_code(ClientError::closed));
  }

  const std::array<std::string_view, 2> arguments{"GET", key};
  auto reply = co_await borrow.impl->request(arguments);
  if (reply.kind == ValueKind::null_bulk || reply.kind == ValueKind::null) {
    co_return std::nullopt;
  }
  if (reply.kind != ValueKind::bulk_string) {
    static_cast<void>(borrow.impl->retire());
    co_await fail(make_error_code(ClientError::protocol));
  }

  co_return std::move(reply.text);
}

Task<std::optional<std::string>> Connection::get(std::string key)
{
  return bounded(impl_.get(), get_impl(Borrow{*this}, std::move(key)));
}

Task<void> Connection::set_impl(Borrow borrow, std::string key, std::string value)
{
  if (!borrow.impl) {
    co_await fail(make_error_code(ClientError::closed));
  }

  const std::array<std::string_view, 3> arguments{"SET", key, value};
  auto reply = co_await borrow.impl->request(arguments);
  if (auto checked = borrow.impl->expect_status(reply, "OK"); !checked) {
    co_await fail(checked.error());
  }
}

Task<void> Connection::set(std::string key, std::string value)
{
  return bounded(impl_.get(), set_impl(Borrow{*this}, std::move(key), std::move(value)));
}

Task<void> Connection::disconnect_impl(Borrow borrow)
{
  if (!borrow.impl || borrow.impl->closed) {
    co_return;
  }

  auto &impl = *borrow.impl;
  weave::detail::ContextAccess::check_execution(*impl.context);
  if (impl.busy) {
    co_await fail(make_error_code(ClientError::busy));
  }

  co_await cancellation_point();

  impl.busy = true;
  Impl::Guard guard{impl};

  if (impl.secure) {
    co_await impl.secure->shutdown_send();
  }
  if (auto closed = impl.retire(); !closed) {
    co_await fail(closed.error());
  }

  guard.completed = true;
}

Task<void> Connection::disconnect()
{
  return disconnect_impl(Borrow{*this});
}

Result<void> Connection::close() noexcept
{
  if (!impl_) {
    return {};
  }
  if (impl_->busy) {
    return std::unexpected(make_error_code(ClientError::busy));
  }
  return impl_->retire();
}

bool Connection::open() const noexcept
{
  return impl_ && !impl_->closed;
}

Result<std::optional<Failure>> Connection::last_failure() const
{
  if (impl_ && impl_->busy) {
    return std::unexpected(make_error_code(ClientError::busy));
  }
  return impl_ ? impl_->diagnostic : std::optional<Failure>{};
}

} // namespace weave::redis
