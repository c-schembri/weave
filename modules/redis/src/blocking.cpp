#include <weave/redis/blocking.hpp>
#include <weave/io.hpp>

namespace weave::redis {

struct BlockingConnection::Driver {
  Result<Context> ctx = Context::create();
  std::optional<Connection> connection;
};

BlockingConnection::BlockingConnection(std::shared_ptr<Driver> driver) noexcept : driver_(std::move(driver))
{
}

BlockingConnection::BlockingConnection(BlockingConnection &&) noexcept = default;

BlockingConnection::~BlockingConnection() = default;

Result<BlockingConnection> BlockingConnection::connect(db::ConnectionUrl url)
{
  auto options = Options::parse(url.text());
  if (!options) {
    return std::unexpected(options.error());
  }
  return connect(std::move(*options));
}

Result<BlockingConnection> BlockingConnection::connect(Options options)
{
  auto driver = std::make_shared<Driver>();
  if (!driver->ctx) {
    return std::unexpected(driver->ctx.error());
  }

  auto connection = driver->ctx->run(redis::connect(std::move(options)));
  if (!connection) {
    return std::unexpected(connection.error());
  }
  driver->connection.emplace(std::move(*connection));

  return BlockingConnection{std::move(driver)};
}

Result<Value> BlockingConnection::execute(Command arguments)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->connection->execute(std::move(arguments)));
}

Result<std::vector<Value>> BlockingConnection::pipeline(std::vector<Command> commands)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->connection->pipeline(std::move(commands)));
}

Result<Value> BlockingConnection::transaction(std::vector<Command> commands)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->connection->transaction(std::move(commands)));
}

Result<void> BlockingConnection::ping()
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->connection->ping());
}

Result<std::optional<std::string>> BlockingConnection::get(std::string key)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->connection->get(std::move(key)));
}

Result<void> BlockingConnection::set(std::string key, std::string value)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->connection->set(std::move(key), std::move(value)));
}

Result<bool> BlockingConnection::set(std::string key, std::string value, SetOptions options)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->connection->set(std::move(key), std::move(value), options));
}

Result<i64> BlockingConnection::del(std::vector<std::string> keys)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->connection->del(std::move(keys)));
}

Result<i64> BlockingConnection::exists(std::vector<std::string> keys)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->connection->exists(std::move(keys)));
}

Result<i64> BlockingConnection::increment(std::string key, i64 amount)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->connection->increment(std::move(key), amount));
}

Result<bool> BlockingConnection::expire(std::string key, std::chrono::seconds lifetime)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->connection->expire(std::move(key), lifetime));
}

Result<i64> BlockingConnection::ttl(std::string key)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->connection->ttl(std::move(key)));
}

Result<std::vector<std::optional<std::string>>> BlockingConnection::mget(std::vector<std::string> keys)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->connection->mget(std::move(keys)));
}

Result<void> BlockingConnection::mset(Fields values)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->connection->mset(std::move(values)));
}

Result<std::optional<std::string>> BlockingConnection::hget(std::string key, std::string field)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->connection->hget(std::move(key), std::move(field)));
}

Result<i64> BlockingConnection::hset(std::string key, Fields fields)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->connection->hset(std::move(key), std::move(fields)));
}

Result<Fields> BlockingConnection::hgetall(std::string key)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->connection->hgetall(std::move(key)));
}

Result<i64> BlockingConnection::hdel(std::string key, std::vector<std::string> fields)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->connection->hdel(std::move(key), std::move(fields)));
}

Result<i64> BlockingConnection::lpush(std::string key, std::vector<std::string> values)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->connection->lpush(std::move(key), std::move(values)));
}

Result<i64> BlockingConnection::rpush(std::string key, std::vector<std::string> values)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->connection->rpush(std::move(key), std::move(values)));
}

Result<std::vector<std::string>> BlockingConnection::lrange(std::string key, i64 first, i64 last)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->connection->lrange(std::move(key), first, last));
}

Result<i64> BlockingConnection::sadd(std::string key, std::vector<std::string> members)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->connection->sadd(std::move(key), std::move(members)));
}

Result<i64> BlockingConnection::srem(std::string key, std::vector<std::string> members)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->connection->srem(std::move(key), std::move(members)));
}

Result<std::vector<std::string>> BlockingConnection::smembers(std::string key)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->connection->smembers(std::move(key)));
}

Result<i64> BlockingConnection::zadd(std::string key, std::vector<ScoredMember> members)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->connection->zadd(std::move(key), std::move(members)));
}

Result<std::vector<std::string>> BlockingConnection::zrange(std::string key, i64 first, i64 last)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->connection->zrange(std::move(key), first, last));
}

Result<std::optional<f64>> BlockingConnection::zscore(std::string key, std::string member)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->connection->zscore(std::move(key), std::move(member)));
}

Result<ScanPage> BlockingConnection::scan(std::string cursor, ScanOptions options)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->connection->scan(std::move(cursor), std::move(options)));
}

Result<i64> BlockingConnection::publish(std::string channel, std::string payload)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->connection->publish(std::move(channel), std::move(payload)));
}

Result<i64> BlockingConnection::spublish(std::string channel, std::string payload)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->connection->spublish(std::move(channel), std::move(payload)));
}

Result<std::string> BlockingConnection::xadd(std::string key, Fields fields, StreamAddOptions options)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->connection->xadd(std::move(key), std::move(fields), std::move(options)));
}

Result<std::vector<StreamEntry>> BlockingConnection::xrange(
  std::string key,
  std::string first,
  std::string last,
  u64 count)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->connection->xrange(std::move(key), std::move(first), std::move(last), count));
}

Result<std::vector<StreamRead>> BlockingConnection::xread(std::vector<StreamOffset> streams, StreamReadOptions options)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->connection->xread(std::move(streams), options));
}

Result<void> BlockingConnection::xgroup_create(std::string key, std::string group, std::string id, bool make_stream)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(
    driver_->connection->xgroup_create(std::move(key), std::move(group), std::move(id), make_stream));
}

Result<std::vector<StreamRead>> BlockingConnection::xreadgroup(
  std::string group,
  std::string consumer,
  std::vector<StreamOffset> streams,
  StreamReadOptions options)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(
    driver_->connection->xreadgroup(std::move(group), std::move(consumer), std::move(streams), options));
}

Result<i64> BlockingConnection::xack(std::string key, std::string group, std::vector<std::string> ids)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->connection->xack(std::move(key), std::move(group), std::move(ids)));
}

Result<i64> BlockingConnection::xdel(std::string key, std::vector<std::string> ids)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->connection->xdel(std::move(key), std::move(ids)));
}

Result<i64> BlockingConnection::xlen(std::string key)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->connection->xlen(std::move(key)));
}

Result<PendingSummary> BlockingConnection::xpending(std::string key, std::string group)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->connection->xpending(std::move(key), std::move(group)));
}

Result<AutoClaim> BlockingConnection::xautoclaim(
  std::string key,
  std::string group,
  std::string consumer,
  std::chrono::milliseconds minimum_idle,
  std::string start,
  u64 count)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->connection
      ->xautoclaim(std::move(key), std::move(group), std::move(consumer), minimum_idle, std::move(start), count));
}

Result<Value> BlockingConnection::next_push()
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->connection->next_push());
}

Result<std::optional<Value>> BlockingConnection::take_push()
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->connection->take_push();
}

Result<void> BlockingConnection::disconnect()
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->connection->disconnect());
}

Result<void> BlockingConnection::close() noexcept
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->connection->close();
}

bool BlockingConnection::open() const noexcept
{
  return driver_ && driver_->connection->open();
}

Result<std::optional<Failure>> BlockingConnection::last_failure() const
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->connection->last_failure();
}

} // namespace weave::redis
