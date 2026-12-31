#include <weave/redis/sentinel.hpp>
#include <weave/io.hpp>
#include <weave/timer.hpp>
#include <weave/io/detail/context_access.hpp>
#include <algorithm>
#include <atomic>
#include <type_traits>
#include "sentinel_wire.hpp"
#include "command_wire.hpp"

namespace weave::redis {

namespace {

Result<void> managed_batch(const std::vector<Command> &commands)
{
  for (const auto &command : commands) {
    if (auto checked = detail::validate_managed_command(command); !checked) {
      return checked;
    }
  }

  return {};
}

} // namespace

struct Sentinel::Impl {
  SentinelOptions options;
  Context *context;
  std::atomic<std::size_t> borrowers{0};
  bool busy = false;
  bool closed = false;
  bool needs_discovery = true;
  std::optional<Connection> connection;
  std::optional<Server> last_primary;
  std::optional<Failure> diagnostic;

  explicit Impl(SentinelOptions configuration)
      : options(std::move(configuration)), context(weave::detail::current_context)
  {
    weave::detail::require(context != nullptr, "redis::Sentinel needs a running Context");
  }

  struct Guard {
    Impl &impl;

    ~Guard()
    {
      impl.busy = false;
    }
  };

  Result<void> check() const
  {
    weave::detail::ContextAccess::check_execution(*context);
    if (closed) {
      return std::unexpected(make_error_code(ClientError::closed));
    }
    if (busy) {
      return std::unexpected(make_error_code(ClientError::busy));
    }
    return {};
  }

  void remember(Connection &source)
  {
    auto failure = source.last_failure();
    if (failure) {
      diagnostic = std::move(*failure);
    }
  }

  Result<void> retire() noexcept
  {
    needs_discovery = true;
    if (connection) {
      return connection->close();
    }
    return {};
  }

  struct Query {
    std::optional<Server> primary;
    std::vector<Server> peers;
  };

  Task<Query> query(Server server, Connection::ConnectPhase &phase)
  {
    auto configuration = options.sentinel;
    configuration.host = server.host;
    configuration.port = server.port;

    auto source = co_await Connection::establish(std::move(configuration), &phase);
    auto lookup = source.execute({"SENTINEL", "GET-MASTER-ADDR-BY-NAME", options.service});
    auto reply = co_await as_result(std::move(lookup));
    if (!reply) {
      remember(source);
      co_await fail(reply.error());
    }

    auto address = detail::sentinel_primary(*reply);
    if (!address) {
      co_await fail(address.error());
    }

    Query result{std::move(*address), {}};
    if (result.primary && options.discover_sentinels) {
      auto list = source.execute({"SENTINEL", "SENTINELS", options.service});
      auto peers = co_await as_result(std::move(list));
      if (!peers) {
        remember(source);
        co_await fail(peers.error());
      }
      auto parsed = detail::sentinel_peers(*peers, options.max_sentinels);
      if (!parsed) {
        co_await fail(parsed.error());
      }

      result.peers = std::move(*parsed);
    }

    co_await source.disconnect();

    co_return result;
  }

  Task<std::optional<Connection>> verify(Server server, Connection::ConnectPhase &phase)
  {
    auto configuration = options.connection;
    configuration.host = server.host;
    configuration.port = server.port;

    auto candidate = co_await Connection::establish(std::move(configuration), &phase);
    auto role = co_await as_result(candidate.execute({"ROLE"}));
    if (!role) {
      remember(candidate);
      co_await fail(role.error());
    }

    auto primary = detail::sentinel_role(*role);
    if (!primary) {
      co_await fail(primary.error());
    }
    if (!*primary) {
      co_return std::nullopt;
    }

    co_return std::optional<Connection>{std::move(candidate)};
  }

  Result<void> merge(const Server &source, const std::vector<Server> &peers)
  {
    auto proposed = options.sentinels;
    for (const auto &peer : peers) {
      if (std::find(proposed.begin(), proposed.end(), peer) != proposed.end()) {
        continue;
      }
      if (proposed.size() == options.max_sentinels) {
        return std::unexpected(make_error_code(ClientError::resource_limit));
      }

      proposed.push_back(peer);
    }

    const auto found = std::find(proposed.begin(), proposed.end(), source);
    if (found != proposed.end()) {
      std::rotate(proposed.begin(), found, found + 1);
    }
    options.sentinels = std::move(proposed);

    return {};
  }

  Task<void> discover()
  {
    if (auto result = retire(); !result) {
      co_await fail(result.error());
    }

    connection.reset();

    for (;;) {
      co_await cancellation_point();
      const auto candidates = options.sentinels;
      bool replied = false;
      bool service_known = false;

      for (const auto &source : candidates) {
        Connection::ConnectPhase phase = Connection::ConnectPhase::setup;
        auto found = co_await as_result(timeout(options.sentinel.connect_timeout, query(source, phase)));
        if (!found) {
          // An AUTH-stage transport loss/timeout is not evidence that credentials may be retried elsewhere.
          if (!Connection::retryable_connect_failure(found.error(), phase)) {
            co_await fail(found.error());
          }
          continue;
        }

        replied = true;
        if (auto merged = merge(source, found->peers); !merged) {
          co_await fail(merged.error());
        }
        if (!found->primary) {
          continue;
        }

        service_known = true;
        phase = Connection::ConnectPhase::setup;
        auto verified = co_await as_result(timeout(options.connection.connect_timeout, verify(*found->primary, phase)));
        if (!verified) {
          if (!Connection::retryable_connect_failure(verified.error(), phase)) {
            co_await fail(verified.error());
          }
          continue;
        }
        if (!*verified) {
          continue;
        }

        connection.emplace(std::move(**verified));
        last_primary = std::move(found->primary);
        needs_discovery = false;
        diagnostic.reset();
        co_return;
      }

      if (!replied) {
        co_await fail(make_error_code(ClientError::sentinel_unreachable));
      }
      if (!service_known) {
        co_await fail(make_error_code(ClientError::unknown_service));
      }

      co_await sleep_for(options.retry_interval);
    }
  }
};

Sentinel::Borrow::Borrow(Sentinel &client) noexcept : impl(client.impl_.get())
{
  if (impl) {
    impl->borrowers.fetch_add(1, std::memory_order_relaxed);
  }
}

Sentinel::Borrow::Borrow(Borrow &&other) noexcept : impl(std::exchange(other.impl, nullptr))
{
}

Sentinel::Borrow::~Borrow()
{
  if (impl) {
    impl->borrowers.fetch_sub(1, std::memory_order_relaxed);
  }
}

Sentinel::Sentinel(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl))
{
}

Sentinel::Sentinel(Sentinel &&other) noexcept
{
  weave::detail::require(
    !other.impl_ || (!other.impl_->busy && other.impl_->borrowers.load() == 0),
    "a Redis Sentinel was moved while a command still uses it");
  impl_ = std::move(other.impl_);
}

Sentinel::~Sentinel()
{
  weave::detail::require(
    !impl_ || (!impl_->busy && impl_->borrowers.load() == 0),
    "a Redis Sentinel was destroyed while a command still uses it");
}

Task<Sentinel> Sentinel::establish(SentinelOptions options)
{
  const bool invalid_capacity = options.max_sentinels == 0 || options.max_sentinels > 1024 ||
    options.sentinels.size() > options.max_sentinels;
  const bool invalid_deadlines = options.discovery_timeout.count() <= 0 || options.retry_interval.count() <= 0;
  if (options.service.empty() || options.sentinels.empty() || invalid_capacity || invalid_deadlines ||
    options.sentinel.database != 0) {
    co_await fail(make_error_code(ClientError::invalid_options));
  }

  for (const auto &server : options.sentinels) {
    if (!detail::valid_server(server)) {
      co_await fail(make_error_code(ClientError::invalid_options));
    }
  }

  options.sentinel.host = options.sentinels.front().host;
  options.sentinel.port = options.sentinels.front().port;
  options.connection.host = "127.0.0.1";
  options.connection.port = 6379;
  if (auto configured = Connection::configure(options.sentinel); !configured) {
    co_await fail(configured.error());
  }
  if (auto configured = Connection::configure(options.connection); !configured) {
    co_await fail(configured.error());
  }

  auto impl = std::make_unique<Impl>(std::move(options));
  co_await impl->discover();

  co_return Sentinel{std::move(impl)};
}

Task<Sentinel> Sentinel::connect(SentinelOptions options)
{
  const auto deadline = options.discovery_timeout;
  auto task = establish(std::move(options));
  if (deadline.count() <= 0) {
    return task;
  }

  return timeout(deadline, std::move(task));
}

template <class T, class... Args>
Task<T> Sentinel::call_impl(
  Borrow borrow,
  Task<T> (Connection::*method)(Args...),
  std::tuple<Args...> arguments,
  Result<void> preflight)
{
  if (!borrow.impl) {
    co_await fail(make_error_code(ClientError::closed));
  }

  auto &impl = *borrow.impl;
  if (auto checked = impl.check(); !checked) {
    co_await fail(checked.error());
  }

  co_await cancellation_point();
  if (!preflight) {
    co_await fail(preflight.error());
  }

  impl.busy = true;
  Impl::Guard guard{impl};
  impl.diagnostic.reset();
  if (impl.needs_discovery || !impl.connection || !impl.connection->open()) {
    co_await timeout(impl.options.discovery_timeout, impl.discover());
  }

  auto task = std::apply(
    [&](auto &&...args) {
      return ((*impl.connection).*method)(std::move(args)...);
    },
    arguments);
  auto result = co_await as_result(std::move(task));
  impl.remember(*impl.connection);

  bool rediscover = !impl.connection->open();
  if (impl.diagnostic) {
    // Queue-time role errors may be hidden by terminal EXECABORT; verify again before a later call.
    rediscover = rediscover || impl.diagnostic->code == "READONLY" || impl.diagnostic->code == "EXECABORT";
  }
  if constexpr (std::is_same_v<T, Value>) {
    if (result) {
      rediscover = rediscover || detail::readonly_reply(*result);
    }
  } else if constexpr (std::is_same_v<T, std::vector<Value>>) {
    if (result) {
      for (const auto &value : *result) {
        rediscover = rediscover || detail::readonly_reply(value);
      }
    }
  }
  if (rediscover) {
    static_cast<void>(impl.retire());
  }

  if (!result) {
    co_await fail(result.error());
  }

  if constexpr (std::is_void_v<T>) {
    co_return;
  } else {
    co_return std::move(*result);
  }
}

Task<void> Sentinel::refresh_impl(Borrow borrow)
{
  if (!borrow.impl) {
    co_await fail(make_error_code(ClientError::closed));
  }

  auto &impl = *borrow.impl;
  if (auto checked = impl.check(); !checked) {
    co_await fail(checked.error());
  }

  co_await cancellation_point();

  impl.busy = true;
  Impl::Guard guard{impl};
  impl.diagnostic.reset();

  co_await impl.discover();
}

Task<void> Sentinel::refresh()
{
  auto task = refresh_impl(Borrow{*this});
  if (!impl_) {
    return task;
  }

  return timeout(impl_->options.discovery_timeout, std::move(task));
}

Result<std::optional<Server>> Sentinel::primary() const
{
  if (!impl_) {
    return std::unexpected(make_error_code(ClientError::closed));
  }
  if (impl_->busy) {
    return std::unexpected(make_error_code(ClientError::busy));
  }

  return impl_->last_primary;
}

Result<std::vector<Server>> Sentinel::sentinels() const
{
  if (!impl_) {
    return std::unexpected(make_error_code(ClientError::closed));
  }
  if (impl_->busy) {
    return std::unexpected(make_error_code(ClientError::busy));
  }

  return impl_->options.sentinels;
}

Result<std::optional<Value>> Sentinel::take_push()
{
  if (!impl_ || impl_->closed) {
    return std::unexpected(make_error_code(ClientError::closed));
  }
  if (impl_->busy) {
    return std::unexpected(make_error_code(ClientError::busy));
  }
  if (!impl_->connection) {
    return std::optional<Value>{};
  }

  return impl_->connection->take_push();
}

Task<void> Sentinel::disconnect_impl(Borrow borrow)
{
  if (!borrow.impl || borrow.impl->closed) {
    co_return;
  }

  auto &impl = *borrow.impl;
  if (auto checked = impl.check(); !checked) {
    co_await fail(checked.error());
  }

  co_await cancellation_point();

  impl.busy = true;
  Impl::Guard guard{impl};

  struct CloseGuard {
    Impl &impl;

    ~CloseGuard()
    {
      impl.closed = true;
      static_cast<void>(impl.retire());
    }
  } close{impl};

  if (impl.connection) {
    co_await impl.connection->disconnect();
  }
}

Task<void> Sentinel::disconnect()
{
  return disconnect_impl(Borrow{*this});
}

Result<void> Sentinel::close() noexcept
{
  if (!impl_) {
    return {};
  }
  if (impl_->busy) {
    return std::unexpected(make_error_code(ClientError::busy));
  }
  impl_->closed = true;
  return impl_->retire();
}

bool Sentinel::open() const noexcept
{
  return impl_ && !impl_->closed;
}

Result<std::optional<Failure>> Sentinel::last_failure() const
{
  if (!impl_) {
    return std::optional<Failure>{};
  }
  if (impl_->busy) {
    return std::unexpected(make_error_code(ClientError::busy));
  }
  return impl_->diagnostic;
}

Task<Value> Sentinel::execute(Command arguments)
{
  auto checked = detail::validate_managed_command(arguments);
  return call_impl<Value, Command>(
    Borrow{*this},
    &Connection::execute,
    std::tuple{std::move(arguments)},
    std::move(checked));
}

Task<std::vector<Value>> Sentinel::pipeline(std::vector<Command> commands)
{
  auto checked = managed_batch(commands);
  return call_impl<std::vector<Value>, std::vector<Command>>(
    Borrow{*this},
    &Connection::pipeline,
    std::tuple{std::move(commands)},
    std::move(checked));
}

Task<Value> Sentinel::transaction(std::vector<Command> commands)
{
  auto checked = managed_batch(commands);
  return call_impl<Value, std::vector<Command>>(
    Borrow{*this},
    &Connection::transaction,
    std::tuple{std::move(commands)},
    std::move(checked));
}

Task<void> Sentinel::ping()
{
  return call_impl<void>(Borrow{*this}, &Connection::ping, std::tuple{});
}

Task<std::optional<std::string>> Sentinel::get(std::string key)
{
  return call_impl<std::optional<std::string>, std::string>(
    Borrow{*this},
    &Connection::get,
    std::tuple{std::move(key)});
}

Task<void> Sentinel::set(std::string key, std::string value)
{
  return call_impl<void, std::string, std::string>(
    Borrow{*this},
    &Connection::set,
    std::tuple{std::move(key), std::move(value)});
}

Task<bool> Sentinel::set(std::string key, std::string value, SetOptions options)
{
  return call_impl<bool, std::string, std::string, SetOptions>(
    Borrow{*this},
    &Connection::set,
    std::tuple{std::move(key), std::move(value), std::move(options)});
}

Task<i64> Sentinel::del(std::vector<std::string> keys)
{
  return call_impl<i64, std::vector<std::string>>(Borrow{*this}, &Connection::del, std::tuple{std::move(keys)});
}

Task<i64> Sentinel::exists(std::vector<std::string> keys)
{
  return call_impl<i64, std::vector<std::string>>(Borrow{*this}, &Connection::exists, std::tuple{std::move(keys)});
}

Task<i64> Sentinel::increment(std::string key, i64 amount)
{
  return call_impl<i64, std::string, i64>(
    Borrow{*this},
    &Connection::increment,
    std::tuple{std::move(key), std::move(amount)});
}

Task<bool> Sentinel::expire(std::string key, std::chrono::seconds lifetime)
{
  return call_impl<bool, std::string, std::chrono::seconds>(
    Borrow{*this},
    &Connection::expire,
    std::tuple{std::move(key), std::move(lifetime)});
}

Task<i64> Sentinel::ttl(std::string key)
{
  return call_impl<i64, std::string>(Borrow{*this}, &Connection::ttl, std::tuple{std::move(key)});
}

Task<std::vector<std::optional<std::string>>> Sentinel::mget(std::vector<std::string> keys)
{
  return call_impl<std::vector<std::optional<std::string>>, std::vector<std::string>>(
    Borrow{*this},
    &Connection::mget,
    std::tuple{std::move(keys)});
}

Task<void> Sentinel::mset(Fields values)
{
  return call_impl<void, Fields>(Borrow{*this}, &Connection::mset, std::tuple{std::move(values)});
}

Task<std::optional<std::string>> Sentinel::hget(std::string key, std::string field)
{
  return call_impl<std::optional<std::string>, std::string, std::string>(
    Borrow{*this},
    &Connection::hget,
    std::tuple{std::move(key), std::move(field)});
}

Task<i64> Sentinel::hset(std::string key, Fields fields)
{
  return call_impl<i64, std::string, Fields>(
    Borrow{*this},
    &Connection::hset,
    std::tuple{std::move(key), std::move(fields)});
}

Task<Fields> Sentinel::hgetall(std::string key)
{
  return call_impl<Fields, std::string>(Borrow{*this}, &Connection::hgetall, std::tuple{std::move(key)});
}

Task<i64> Sentinel::hdel(std::string key, std::vector<std::string> fields)
{
  return call_impl<i64, std::string, std::vector<std::string>>(
    Borrow{*this},
    &Connection::hdel,
    std::tuple{std::move(key), std::move(fields)});
}

Task<i64> Sentinel::lpush(std::string key, std::vector<std::string> values)
{
  return call_impl<i64, std::string, std::vector<std::string>>(
    Borrow{*this},
    &Connection::lpush,
    std::tuple{std::move(key), std::move(values)});
}

Task<i64> Sentinel::rpush(std::string key, std::vector<std::string> values)
{
  return call_impl<i64, std::string, std::vector<std::string>>(
    Borrow{*this},
    &Connection::rpush,
    std::tuple{std::move(key), std::move(values)});
}

Task<std::vector<std::string>> Sentinel::lrange(std::string key, i64 first, i64 last)
{
  return call_impl<std::vector<std::string>, std::string, i64, i64>(
    Borrow{*this},
    &Connection::lrange,
    std::tuple{std::move(key), std::move(first), std::move(last)});
}

Task<i64> Sentinel::sadd(std::string key, std::vector<std::string> members)
{
  return call_impl<i64, std::string, std::vector<std::string>>(
    Borrow{*this},
    &Connection::sadd,
    std::tuple{std::move(key), std::move(members)});
}

Task<i64> Sentinel::srem(std::string key, std::vector<std::string> members)
{
  return call_impl<i64, std::string, std::vector<std::string>>(
    Borrow{*this},
    &Connection::srem,
    std::tuple{std::move(key), std::move(members)});
}

Task<std::vector<std::string>> Sentinel::smembers(std::string key)
{
  return call_impl<std::vector<std::string>, std::string>(
    Borrow{*this},
    &Connection::smembers,
    std::tuple{std::move(key)});
}

Task<i64> Sentinel::zadd(std::string key, std::vector<ScoredMember> members)
{
  return call_impl<i64, std::string, std::vector<ScoredMember>>(
    Borrow{*this},
    &Connection::zadd,
    std::tuple{std::move(key), std::move(members)});
}

Task<std::vector<std::string>> Sentinel::zrange(std::string key, i64 first, i64 last)
{
  return call_impl<std::vector<std::string>, std::string, i64, i64>(
    Borrow{*this},
    &Connection::zrange,
    std::tuple{std::move(key), std::move(first), std::move(last)});
}

Task<std::optional<f64>> Sentinel::zscore(std::string key, std::string member)
{
  return call_impl<std::optional<f64>, std::string, std::string>(
    Borrow{*this},
    &Connection::zscore,
    std::tuple{std::move(key), std::move(member)});
}

Task<ScanPage> Sentinel::scan(std::string cursor, ScanOptions options)
{
  return call_impl<ScanPage, std::string, ScanOptions>(
    Borrow{*this},
    &Connection::scan,
    std::tuple{std::move(cursor), std::move(options)});
}

Task<i64> Sentinel::publish(std::string channel, std::string payload)
{
  return call_impl<i64, std::string, std::string>(
    Borrow{*this},
    &Connection::publish,
    std::tuple{std::move(channel), std::move(payload)});
}

Task<i64> Sentinel::spublish(std::string channel, std::string payload)
{
  return call_impl<i64, std::string, std::string>(
    Borrow{*this},
    &Connection::spublish,
    std::tuple{std::move(channel), std::move(payload)});
}

Task<std::string> Sentinel::xadd(std::string key, Fields fields, StreamAddOptions options)
{
  return call_impl<std::string, std::string, Fields, StreamAddOptions>(
    Borrow{*this},
    &Connection::xadd,
    std::tuple{std::move(key), std::move(fields), std::move(options)});
}

Task<std::vector<StreamEntry>> Sentinel::xrange(std::string key, std::string first, std::string last, u64 count)
{
  return call_impl<std::vector<StreamEntry>, std::string, std::string, std::string, u64>(
    Borrow{*this},
    &Connection::xrange,
    std::tuple{std::move(key), std::move(first), std::move(last), std::move(count)});
}

Task<std::vector<StreamRead>> Sentinel::xread(std::vector<StreamOffset> streams, StreamReadOptions options)
{
  return call_impl<std::vector<StreamRead>, std::vector<StreamOffset>, StreamReadOptions>(
    Borrow{*this},
    &Connection::xread,
    std::tuple{std::move(streams), std::move(options)});
}

Task<void> Sentinel::xgroup_create(std::string key, std::string group, std::string id, bool make_stream)
{
  return call_impl<void, std::string, std::string, std::string, bool>(
    Borrow{*this},
    &Connection::xgroup_create,
    std::tuple{std::move(key), std::move(group), std::move(id), std::move(make_stream)});
}

Task<std::vector<StreamRead>> Sentinel::xreadgroup(
  std::string group,
  std::string consumer,
  std::vector<StreamOffset> streams,
  StreamReadOptions options)
{
  return call_impl<std::vector<StreamRead>, std::string, std::string, std::vector<StreamOffset>, StreamReadOptions>(
    Borrow{*this},
    &Connection::xreadgroup,
    std::tuple{std::move(group), std::move(consumer), std::move(streams), std::move(options)});
}

Task<i64> Sentinel::xack(std::string key, std::string group, std::vector<std::string> ids)
{
  return call_impl<i64, std::string, std::string, std::vector<std::string>>(
    Borrow{*this},
    &Connection::xack,
    std::tuple{std::move(key), std::move(group), std::move(ids)});
}

Task<i64> Sentinel::xdel(std::string key, std::vector<std::string> ids)
{
  return call_impl<i64, std::string, std::vector<std::string>>(
    Borrow{*this},
    &Connection::xdel,
    std::tuple{std::move(key), std::move(ids)});
}

Task<i64> Sentinel::xlen(std::string key)
{
  return call_impl<i64, std::string>(Borrow{*this}, &Connection::xlen, std::tuple{std::move(key)});
}

Task<PendingSummary> Sentinel::xpending(std::string key, std::string group)
{
  return call_impl<PendingSummary, std::string, std::string>(
    Borrow{*this},
    &Connection::xpending,
    std::tuple{std::move(key), std::move(group)});
}

Task<AutoClaim> Sentinel::xautoclaim(
  std::string key,
  std::string group,
  std::string consumer,
  std::chrono::milliseconds minimum_idle,
  std::string start,
  u64 count)
{
  return call_impl<AutoClaim, std::string, std::string, std::string, std::chrono::milliseconds, std::string, u64>(
    Borrow{*this},
    &Connection::xautoclaim,
    std::tuple{
      std::move(key),
      std::move(group),
      std::move(consumer),
      std::move(minimum_idle),
      std::move(start),
      std::move(count)});
}

Task<Value> Sentinel::next_push()
{
  return call_impl<Value>(Borrow{*this}, &Connection::next_push, std::tuple{});
}

struct BlockingSentinel::Driver {
  Result<Context> ctx = Context::create();
  std::optional<Sentinel> client;
};

BlockingSentinel::BlockingSentinel(std::unique_ptr<Driver> driver) noexcept : driver_(std::move(driver))
{
}

BlockingSentinel::BlockingSentinel(BlockingSentinel &&) noexcept = default;

BlockingSentinel::~BlockingSentinel() = default;

Result<BlockingSentinel> BlockingSentinel::connect(SentinelOptions options)
{
  auto driver = std::make_unique<Driver>();
  if (!driver->ctx) {
    return std::unexpected(driver->ctx.error());
  }

  auto client = driver->ctx->run(Sentinel::connect(std::move(options)));
  if (!client) {
    return std::unexpected(client.error());
  }
  driver->client.emplace(std::move(*client));

  return BlockingSentinel{std::move(driver)};
}

Result<Value> BlockingSentinel::execute(Command arguments)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->client->execute(std::move(arguments)));
}

Result<std::vector<Value>> BlockingSentinel::pipeline(std::vector<Command> commands)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->client->pipeline(std::move(commands)));
}

Result<Value> BlockingSentinel::transaction(std::vector<Command> commands)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->client->transaction(std::move(commands)));
}

Result<void> BlockingSentinel::ping()
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->client->ping());
}

Result<std::optional<std::string>> BlockingSentinel::get(std::string key)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->client->get(std::move(key)));
}

Result<void> BlockingSentinel::set(std::string key, std::string value)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->client->set(std::move(key), std::move(value)));
}

Result<bool> BlockingSentinel::set(std::string key, std::string value, SetOptions options)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->client->set(std::move(key), std::move(value), std::move(options)));
}

Result<i64> BlockingSentinel::del(std::vector<std::string> keys)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->client->del(std::move(keys)));
}

Result<i64> BlockingSentinel::exists(std::vector<std::string> keys)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->client->exists(std::move(keys)));
}

Result<i64> BlockingSentinel::increment(std::string key, i64 amount)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->client->increment(std::move(key), std::move(amount)));
}

Result<bool> BlockingSentinel::expire(std::string key, std::chrono::seconds lifetime)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->client->expire(std::move(key), std::move(lifetime)));
}

Result<i64> BlockingSentinel::ttl(std::string key)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->client->ttl(std::move(key)));
}

Result<std::vector<std::optional<std::string>>> BlockingSentinel::mget(std::vector<std::string> keys)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->client->mget(std::move(keys)));
}

Result<void> BlockingSentinel::mset(Fields values)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->client->mset(std::move(values)));
}

Result<std::optional<std::string>> BlockingSentinel::hget(std::string key, std::string field)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->client->hget(std::move(key), std::move(field)));
}

Result<i64> BlockingSentinel::hset(std::string key, Fields fields)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->client->hset(std::move(key), std::move(fields)));
}

Result<Fields> BlockingSentinel::hgetall(std::string key)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->client->hgetall(std::move(key)));
}

Result<i64> BlockingSentinel::hdel(std::string key, std::vector<std::string> fields)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->client->hdel(std::move(key), std::move(fields)));
}

Result<i64> BlockingSentinel::lpush(std::string key, std::vector<std::string> values)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->client->lpush(std::move(key), std::move(values)));
}

Result<i64> BlockingSentinel::rpush(std::string key, std::vector<std::string> values)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->client->rpush(std::move(key), std::move(values)));
}

Result<std::vector<std::string>> BlockingSentinel::lrange(std::string key, i64 first, i64 last)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->client->lrange(std::move(key), std::move(first), std::move(last)));
}

Result<i64> BlockingSentinel::sadd(std::string key, std::vector<std::string> members)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->client->sadd(std::move(key), std::move(members)));
}

Result<i64> BlockingSentinel::srem(std::string key, std::vector<std::string> members)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->client->srem(std::move(key), std::move(members)));
}

Result<std::vector<std::string>> BlockingSentinel::smembers(std::string key)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->client->smembers(std::move(key)));
}

Result<i64> BlockingSentinel::zadd(std::string key, std::vector<ScoredMember> members)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->client->zadd(std::move(key), std::move(members)));
}

Result<std::vector<std::string>> BlockingSentinel::zrange(std::string key, i64 first, i64 last)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->client->zrange(std::move(key), std::move(first), std::move(last)));
}

Result<std::optional<f64>> BlockingSentinel::zscore(std::string key, std::string member)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->client->zscore(std::move(key), std::move(member)));
}

Result<ScanPage> BlockingSentinel::scan(std::string cursor, ScanOptions options)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->client->scan(std::move(cursor), std::move(options)));
}

Result<i64> BlockingSentinel::publish(std::string channel, std::string payload)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->client->publish(std::move(channel), std::move(payload)));
}

Result<i64> BlockingSentinel::spublish(std::string channel, std::string payload)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->client->spublish(std::move(channel), std::move(payload)));
}

Result<std::string> BlockingSentinel::xadd(std::string key, Fields fields, StreamAddOptions options)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->client->xadd(std::move(key), std::move(fields), std::move(options)));
}

Result<std::vector<StreamEntry>> BlockingSentinel::xrange(
  std::string key,
  std::string first,
  std::string last,
  u64 count)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(
    driver_->client->xrange(std::move(key), std::move(first), std::move(last), std::move(count)));
}

Result<std::vector<StreamRead>> BlockingSentinel::xread(std::vector<StreamOffset> streams, StreamReadOptions options)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->client->xread(std::move(streams), std::move(options)));
}

Result<void> BlockingSentinel::xgroup_create(std::string key, std::string group, std::string id, bool make_stream)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(
    driver_->client->xgroup_create(std::move(key), std::move(group), std::move(id), std::move(make_stream)));
}

Result<std::vector<StreamRead>> BlockingSentinel::xreadgroup(
  std::string group,
  std::string consumer,
  std::vector<StreamOffset> streams,
  StreamReadOptions options)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(
    driver_->client->xreadgroup(std::move(group), std::move(consumer), std::move(streams), std::move(options)));
}

Result<i64> BlockingSentinel::xack(std::string key, std::string group, std::vector<std::string> ids)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->client->xack(std::move(key), std::move(group), std::move(ids)));
}

Result<i64> BlockingSentinel::xdel(std::string key, std::vector<std::string> ids)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->client->xdel(std::move(key), std::move(ids)));
}

Result<i64> BlockingSentinel::xlen(std::string key)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->client->xlen(std::move(key)));
}

Result<PendingSummary> BlockingSentinel::xpending(std::string key, std::string group)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->client->xpending(std::move(key), std::move(group)));
}

Result<AutoClaim> BlockingSentinel::xautoclaim(
  std::string key,
  std::string group,
  std::string consumer,
  std::chrono::milliseconds minimum_idle,
  std::string start,
  u64 count)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->client->xautoclaim(
    std::move(key),
    std::move(group),
    std::move(consumer),
    std::move(minimum_idle),
    std::move(start),
    std::move(count)));
}

Result<Value> BlockingSentinel::next_push()
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->client->next_push());
}

Result<void> BlockingSentinel::refresh()
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->client->refresh());
}

Result<std::optional<Server>> BlockingSentinel::primary() const
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->client->primary();
}

Result<std::vector<Server>> BlockingSentinel::sentinels() const
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->client->sentinels();
}

Result<std::optional<Value>> BlockingSentinel::take_push()
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->client->take_push();
}

Result<void> BlockingSentinel::disconnect()
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->client->disconnect());
}

Result<void> BlockingSentinel::close() noexcept
{
  if (!driver_) {
    return {};
  }
  return driver_->client->close();
}

bool BlockingSentinel::open() const noexcept
{
  return driver_ && driver_->client->open();
}

Result<std::optional<Failure>> BlockingSentinel::last_failure() const
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->client->last_failure();
}

} // namespace weave::redis
