#include <weave/redis/pubsub.hpp>
#include <weave/io.hpp>
#include <weave/timer.hpp>

namespace weave::redis {

Subscription::Subscription(Connection connection, SubscriptionMode mode) noexcept
    : connection_(std::move(connection)), mode_(mode)
{
}

Subscription::Subscription(Subscription &&) noexcept = default;

Subscription::~Subscription() = default;

Task<Subscription> Subscription::establish(Options options, std::vector<std::string> names, SubscriptionMode mode)
{
  const bool valid_mode = mode == SubscriptionMode::channels || mode == SubscriptionMode::patterns ||
    mode == SubscriptionMode::sharded;
  if (names.empty() || !valid_mode) {
    co_await fail(make_error_code(ClientError::invalid_command));
  }

  auto connection = co_await redis::connect(std::move(options));
  co_await Connection::subscription_update_impl(Connection::Borrow{connection}, std::move(names), mode, false);

  co_return Subscription{std::move(connection), mode};
}

Task<Subscription> subscribe(Options options, std::vector<std::string> names, SubscriptionMode mode)
{
  const auto deadline = options.connect_timeout;
  auto task = Subscription::establish(std::move(options), std::move(names), mode);
  if (deadline.count() <= 0) {
    return task;
  }

  return timeout(deadline, std::move(task));
}

Task<void> Subscription::subscribe(std::vector<std::string> names)
{
  return Connection::subscription_update_impl(Connection::Borrow{connection_}, std::move(names), mode_, false);
}

Task<void> Subscription::unsubscribe(std::vector<std::string> names)
{
  return Connection::subscription_update_impl(Connection::Borrow{connection_}, std::move(names), mode_, true);
}

Task<std::optional<Message>> Subscription::next()
{
  return Connection::subscription_next_impl(Connection::Borrow{connection_});
}

Result<std::optional<Message>> Subscription::take_message()
{
  return connection_.take_message();
}

Task<void> Subscription::disconnect()
{
  return connection_.disconnect();
}

Result<void> Subscription::close() noexcept
{
  return connection_.close();
}

bool Subscription::open() const noexcept
{
  return connection_.open();
}

Result<std::optional<Failure>> Subscription::last_failure() const
{
  return connection_.last_failure();
}

struct BlockingSubscription::Driver {
  Result<Context> ctx = Context::create();
  std::optional<Subscription> subscription;
};

BlockingSubscription::BlockingSubscription(std::unique_ptr<Driver> driver) noexcept : driver_(std::move(driver))
{
}

BlockingSubscription::BlockingSubscription(BlockingSubscription &&) noexcept = default;

BlockingSubscription::~BlockingSubscription() = default;

Result<BlockingSubscription> BlockingSubscription::subscribe(
  Options options,
  std::vector<std::string> names,
  SubscriptionMode mode)
{
  auto driver = std::make_unique<Driver>();
  if (!driver->ctx) {
    return std::unexpected(driver->ctx.error());
  }

  auto subscription = driver->ctx->run(redis::subscribe(std::move(options), std::move(names), mode));
  if (!subscription) {
    return std::unexpected(subscription.error());
  }
  driver->subscription.emplace(std::move(*subscription));

  return BlockingSubscription{std::move(driver)};
}

Result<void> BlockingSubscription::subscribe(std::vector<std::string> names)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->subscription->subscribe(std::move(names)));
}

Result<void> BlockingSubscription::unsubscribe(std::vector<std::string> names)
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->subscription->unsubscribe(std::move(names)));
}

Result<std::optional<Message>> BlockingSubscription::next()
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->subscription->next());
}

Result<std::optional<Message>> BlockingSubscription::take_message()
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->subscription->take_message();
}

Result<void> BlockingSubscription::disconnect()
{
  weave::detail::require(driver_ != nullptr, "this blocking Redis object was moved from");
  return driver_->ctx->run(driver_->subscription->disconnect());
}

Result<void> BlockingSubscription::close() noexcept
{
  if (!driver_) {
    return {};
  }
  return driver_->subscription->close();
}

bool BlockingSubscription::open() const noexcept
{
  return driver_ && driver_->subscription->open();
}

Result<std::optional<Failure>> BlockingSubscription::last_failure() const
{
  if (!driver_) {
    return std::optional<Failure>{};
  }
  return driver_->subscription->last_failure();
}

} // namespace weave::redis
