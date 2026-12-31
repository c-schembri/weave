#include <weave/redis/cluster.hpp>
#include <weave/io.hpp>
#include <weave/timer.hpp>
#include <weave/io/detail/context_access.hpp>
#include <algorithm>
#include <atomic>
#include "cluster_wire.hpp"
#include "command_wire.hpp"

namespace weave::redis {

namespace {

Result<Value> raw(Value value)
{
  return value;
}

Result<std::optional<std::string>> optional_text(Value value)
{
  if (value.kind == ValueKind::null || value.kind == ValueKind::null_bulk) {
    return std::nullopt;
  }
  if (value.kind != ValueKind::bulk_string) {
    return std::unexpected(make_error_code(ClientError::protocol));
  }
  return std::move(value.text);
}

Result<void> ok(Value value)
{
  if (value.kind != ValueKind::simple_string || value.text != "OK") {
    return std::unexpected(make_error_code(ClientError::protocol));
  }
  return {};
}

Result<std::optional<u16>> validate_cluster_command(
  const Command &command,
  const std::vector<std::size_t> &key_indexes,
  const Options &options)
{
  if (auto checked = detail::validate_managed_command(command); !checked) {
    return std::unexpected(checked.error());
  }
  if (key_indexes.size() > options.max_arguments || command.size() > options.max_arguments) {
    return std::unexpected(make_error_code(ClientError::resource_limit));
  }

  std::vector<std::string_view> views;
  for (const auto &argument : command) {
    views.push_back(argument);
  }
  if (auto size = detail::request_size(views, options); !size) {
    return std::unexpected(size.error());
  }

  std::optional<u16> slot;
  for (auto index : key_indexes) {
    if (index == 0 || index >= command.size()) {
      return std::unexpected(make_error_code(ClientError::invalid_command));
    }

    const auto current = key_slot(command[index]);
    if (slot && *slot != current) {
      return std::unexpected(make_error_code(ClientError::cross_slot));
    }
    slot = current;
  }

  return slot;
}

} // namespace

u16 key_slot(std::string_view key) noexcept
{
  const auto open = key.find('{');
  if (open != std::string_view::npos) {
    const auto close = key.find('}', open + 1);
    if (close != std::string_view::npos && close != open + 1) {
      key = key.substr(open + 1, close - open - 1);
    }
  }

  u16 crc = 0;
  for (auto letter : key) {
    crc ^= static_cast<u16>(static_cast<unsigned char>(letter)) << 8;
    for (unsigned bit = 0; bit < 8; ++bit) {
      crc = static_cast<u16>((crc & 0x8000) ? (crc << 1) ^ 0x1021 : crc << 1);
    }
  }

  return crc & 16383;
}

struct Cluster::Impl {
  ClusterOptions options;
  Context *context;
  std::atomic<std::size_t> borrowers{0};
  bool busy = false;
  bool closed = false;
  std::optional<Failure> diagnostic;
  detail::RouteTable table;

  struct Node {
    Server server;
    std::optional<Connection> connection;
  };

  // Least recently used first. The heap-allocated Node stays stable while the pointer inventory moves.
  std::vector<std::unique_ptr<Node>> nodes;

  explicit Impl(ClusterOptions configuration)
      : options(std::move(configuration)), context(weave::detail::current_context)
  {
    weave::detail::require(context != nullptr, "redis::Cluster needs a running Context");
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

  Task<Node *> node(const Server &server, Connection::ConnectPhase *phase = nullptr)
  {
    auto found = std::find_if(nodes.begin(), nodes.end(), [&](const auto &item) {
      return item->server == server;
    });
    if (found != nodes.end()) {
      std::rotate(found, found + 1, nodes.end());
    } else {
      if (nodes.size() == options.max_nodes) {
        if (nodes.front()->connection) {
          if (auto result = nodes.front()->connection->close(); !result) {
            co_await fail(result.error());
          }
        }
        nodes.erase(nodes.begin());
      }
      nodes.push_back(std::make_unique<Node>(server));
    }

    auto &selected = *nodes.back();
    if (!selected.connection || !selected.connection->open()) {
      selected.connection.reset();

      auto configuration = options.connection;
      configuration.host = server.host;
      configuration.port = server.port;

      auto connection = co_await timeout(
        options.connection.connect_timeout,
        Connection::establish(std::move(configuration), phase));
      selected.connection.emplace(std::move(connection));
    }

    co_return &selected;
  }

  Task<void> discover()
  {
    std::vector<Server> candidates;
    auto append = [&](const Server &server) {
      if (std::find(candidates.begin(), candidates.end(), server) == candidates.end()) {
        candidates.push_back(server);
      }
    };

    for (auto position = nodes.rbegin(); position != nodes.rend(); ++position) {
      append((*position)->server);
    }
    for (const auto &route : table.routes) {
      if (route.slots != 0) {
        append(route.server);
      }
    }
    for (const auto &seed : options.seeds) {
      append(seed);
    }

    Error last = make_error_code(ClientError::closed);
    for (const auto &server : candidates) {
      co_await cancellation_point();
      Connection::ConnectPhase phase = Connection::ConnectPhase::setup;
      auto selected = co_await as_result(node(server, &phase));
      if (!selected) {
        if (!Connection::retryable_connect_failure(selected.error(), phase)) {
          co_await fail(selected.error());
        }
        last = selected.error();
        continue;
      }

      auto &connection = *(*selected)->connection;
      bool legacy = false;
      auto reply = co_await as_result(connection.execute({"CLUSTER", "SHARDS"}));
      if (!reply && reply.error() == ClientError::server_error) {
        auto failure = connection.last_failure();
        if (failure && *failure && detail::unknown_shards(**failure)) {
          legacy = true;
          reply = co_await as_result(connection.execute({"CLUSTER", "SLOTS"}));
        }
      }

      if (!reply) {
        auto failure = connection.last_failure();
        if (failure) {
          diagnostic = std::move(*failure);
        }

        // Discovery is read-only; unavailable transports can move to another seed, never TLS/auth/protocol errors.
        const bool transport_lost = reply.error() == std::errc::connection_reset ||
          reply.error() == std::errc::connection_aborted || detail::cluster_unavailable(reply.error());
        if (!transport_lost) {
          co_await fail(reply.error());
        }
        last = reply.error();
        continue;
      }

      auto parse_topology = [&]() {
        if (legacy) {
          return detail::cluster_slots(*reply, server, options.max_nodes);
        }

        return detail::cluster_shards(*reply, server, options.max_nodes, options.connection.plaintext);
      };
      auto parsed = parse_topology();
      if (!parsed) {
        static_cast<void>(connection.close());
        co_await fail(parsed.error());
      }

      table = std::move(*parsed);
      diagnostic.reset();
      co_return;
    }

    co_await fail(last);
  }

  Task<Value> request(Node &node, const Command &command, bool asking)
  {
    auto &connection = *node.connection;

    struct AskingGuard {
      Connection &connection;
      bool advanced = false;
      bool completed = false;

      ~AskingGuard()
      {
        if (advanced && !completed) {
          static_cast<void>(connection.close());
        }
      }
    } guard{connection};

    if (asking) {
      guard.advanced = true;

      auto reply = co_await connection.execute({"ASKING"});
      if (auto checked = ok(std::move(reply)); !checked) {
        co_await fail(checked.error());
      }
    }

    auto result = co_await as_result(connection.execute(command));
    guard.completed = result.has_value() || result.error() == ClientError::server_error;
    if (!result) {
      co_await fail(result.error());
    }

    co_return std::move(*result);
  }

  struct Reply {
    Value value;
    Node *source;
  };

  Task<Reply> run(const Command &command, std::optional<u16> slot)
  {
    const auto route = slot ? table.find(*slot) : nullptr;
    Server target = route ? *route : options.seeds.front();
    if (!route) {
      for (auto node = nodes.rbegin(); node != nodes.rend(); ++node) {
        if ((*node)->connection && (*node)->connection->open()) {
          target = (*node)->server;
          break;
        }
      }
    }

    bool asking = false;
    for (std::size_t redirects = 0;; ++redirects) {
      co_await cancellation_point();
      auto selected = co_await node(target);
      auto reply = co_await as_result(request(*selected, command, asking));
      if (reply) {
        diagnostic.reset();
        co_return Reply{std::move(*reply), selected};
      }

      auto failure = selected->connection->last_failure();
      if (failure) {
        diagnostic = std::move(*failure);
      }

      const bool redirected = diagnostic && (diagnostic->code == "MOVED" || diagnostic->code == "ASK");
      if (reply.error() != ClientError::server_error || !redirected) {
        co_await fail(reply.error());
      }

      auto moved = detail::cluster_redirection(*diagnostic, target);
      if (!moved || !slot || moved->slot != *slot) {
        static_cast<void>(selected->connection->close());
        co_await fail(make_error_code(ClientError::protocol));
      }

      if (!moved->asking) {
        if (auto updated = table.assign(*slot, moved->server, options.max_nodes); !updated) {
          co_await fail(updated.error());
        }
      }
      if (redirects == options.max_redirections) {
        co_await fail(make_error_code(ClientError::redirection_limit));
      }

      asking = moved->asking;
      target = std::move(moved->server);
    }
  }

  Result<void> close() noexcept
  {
    closed = true;
    Error error;
    for (auto &node : nodes) {
      if (node->connection) {
        auto result = node->connection->close();
        if (!result && !error) {
          error = result.error();
        }
      }
    }
    if (error) {
      return std::unexpected(error);
    }

    return {};
  }
};

Cluster::Borrow::Borrow(Cluster &cluster) noexcept : impl(cluster.impl_.get())
{
  if (impl) {
    impl->borrowers.fetch_add(1, std::memory_order_relaxed);
  }
}

Cluster::Borrow::Borrow(Borrow &&other) noexcept : impl(std::exchange(other.impl, nullptr))
{
}

Cluster::Borrow::~Borrow()
{
  if (impl) {
    impl->borrowers.fetch_sub(1, std::memory_order_relaxed);
  }
}

Cluster::Cluster(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl))
{
}

Cluster::Cluster(Cluster &&other) noexcept
{
  weave::detail::require(
    !other.impl_ || (!other.impl_->busy && other.impl_->borrowers.load() == 0),
    "a Redis Cluster was moved while a command still uses it");
  impl_ = std::move(other.impl_);
}

Cluster::~Cluster()
{
  weave::detail::require(
    !impl_ || (!impl_->busy && impl_->borrowers.load() == 0),
    "a Redis Cluster was destroyed while a command still uses it");
}

Task<Cluster> Cluster::establish(ClusterOptions options)
{
  const bool invalid_capacity = options.max_nodes == 0 || options.max_nodes > 16384 ||
    options.seeds.size() > options.max_nodes;
  const bool invalid_policy = options.max_redirections > 1024 || options.connection.database != 0;
  if (options.seeds.empty() || invalid_capacity || invalid_policy) {
    co_await fail(make_error_code(ClientError::invalid_options));
  }

  for (const auto &seed : options.seeds) {
    if (!detail::valid_server(seed)) {
      co_await fail(make_error_code(ClientError::invalid_options));
    }
  }

  options.connection.host = options.seeds.front().host;
  options.connection.port = options.seeds.front().port;
  if (auto configured = Connection::configure(options.connection); !configured) {
    co_await fail(configured.error());
  }

  auto impl = std::make_unique<Impl>(std::move(options));
  co_await impl->discover();

  co_return Cluster{std::move(impl)};
}

Task<Cluster> Cluster::connect(ClusterOptions options)
{
  const auto deadline = options.connection.connect_timeout;
  auto task = establish(std::move(options));
  if (deadline.count() <= 0) {
    return task;
  }

  return timeout(deadline, std::move(task));
}

template <class T>
Task<T> Cluster::command_impl(
  Borrow borrow,
  Command command,
  std::vector<std::size_t> key_indexes,
  Result<T> (*decode)(Value))
{
  if (!borrow.impl) {
    co_await fail(make_error_code(ClientError::closed));
  }

  auto &impl = *borrow.impl;
  if (auto checked = impl.check(); !checked) {
    co_await fail(checked.error());
  }

  co_await cancellation_point();
  auto slot = validate_cluster_command(command, key_indexes, impl.options.connection);
  if (!slot) {
    co_await fail(slot.error());
  }

  impl.busy = true;
  Impl::Guard guard{impl};
  impl.diagnostic.reset();

  auto reply = co_await impl.run(command, *slot);
  auto decoded = decode(std::move(reply.value));
  if (!decoded) {
    static_cast<void>(reply.source->connection->close());
    co_await fail(decoded.error());
  }

  if constexpr (std::is_void_v<T>) {
    co_return;
  } else {
    co_return std::move(*decoded);
  }
}

Task<Value> Cluster::execute(Command command, std::vector<std::size_t> key_indexes)
{
  return command_impl<Value>(Borrow{*this}, std::move(command), std::move(key_indexes), raw);
}

Task<std::optional<std::string>> Cluster::get(std::string key)
{
  return command_impl<std::optional<std::string>>(Borrow{*this}, {"GET", std::move(key)}, {1}, optional_text);
}

Task<void> Cluster::set(std::string key, std::string value)
{
  return command_impl<void>(Borrow{*this}, {"SET", std::move(key), std::move(value)}, {1}, ok);
}

Task<void> Cluster::refresh_impl(Borrow borrow)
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

Task<void> Cluster::refresh()
{
  auto task = refresh_impl(Borrow{*this});
  if (!impl_ || impl_->options.connection.connect_timeout.count() <= 0) {
    return task;
  }

  return timeout(impl_->options.connection.connect_timeout, std::move(task));
}

Result<std::vector<SlotRange>> Cluster::topology() const
{
  if (!impl_ || impl_->closed) {
    return std::unexpected(make_error_code(ClientError::closed));
  }
  if (impl_->busy) {
    return std::unexpected(make_error_code(ClientError::busy));
  }

  return impl_->table.snapshot();
}

Task<void> Cluster::disconnect_impl(Borrow borrow)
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
      static_cast<void>(impl.close());
    }
  } close{impl};

  for (auto &node : impl.nodes) {
    if (node->connection) {
      co_await node->connection->disconnect();
    }
  }
}

Task<void> Cluster::disconnect()
{
  return disconnect_impl(Borrow{*this});
}

Result<void> Cluster::close() noexcept
{
  if (!impl_) {
    return {};
  }
  if (impl_->busy) {
    return std::unexpected(make_error_code(ClientError::busy));
  }
  return impl_->close();
}

bool Cluster::open() const noexcept
{
  return impl_ && !impl_->closed;
}

Result<std::optional<Failure>> Cluster::last_failure() const
{
  if (!impl_) {
    return std::optional<Failure>{};
  }
  if (impl_->busy) {
    return std::unexpected(make_error_code(ClientError::busy));
  }
  return impl_->diagnostic;
}

struct BlockingCluster::Driver {
  Result<Context> ctx = Context::create();
  std::optional<Cluster> cluster;
};

BlockingCluster::BlockingCluster(std::unique_ptr<Driver> driver) noexcept : driver_(std::move(driver))
{
}

BlockingCluster::BlockingCluster(BlockingCluster &&) noexcept = default;

BlockingCluster::~BlockingCluster() = default;

Result<BlockingCluster> BlockingCluster::connect(ClusterOptions options)
{
  auto driver = std::make_unique<Driver>();
  if (!driver->ctx) {
    return std::unexpected(driver->ctx.error());
  }

  auto cluster = driver->ctx->run(Cluster::connect(std::move(options)));
  if (!cluster) {
    return std::unexpected(cluster.error());
  }
  driver->cluster.emplace(std::move(*cluster));

  return BlockingCluster{std::move(driver)};
}

Result<Value> BlockingCluster::execute(Command command, std::vector<std::size_t> key_indexes)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->cluster->execute(std::move(command), std::move(key_indexes)));
}

Result<std::optional<std::string>> BlockingCluster::get(std::string key)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->cluster->get(std::move(key)));
}

Result<void> BlockingCluster::set(std::string key, std::string value)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->cluster->set(std::move(key), std::move(value)));
}

Result<void> BlockingCluster::refresh()
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->cluster->refresh());
}

Result<std::vector<SlotRange>> BlockingCluster::topology() const
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->cluster->topology();
}

Result<void> BlockingCluster::disconnect()
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->cluster->disconnect());
}

Result<void> BlockingCluster::close() noexcept
{
  if (!driver_) {
    return {};
  }
  return driver_->cluster->close();
}

bool BlockingCluster::open() const noexcept
{
  return driver_ && driver_->cluster->open();
}

Result<std::optional<Failure>> BlockingCluster::last_failure() const
{
  if (!driver_) {
    return std::optional<Failure>{};
  }
  return driver_->cluster->last_failure();
}

} // namespace weave::redis
