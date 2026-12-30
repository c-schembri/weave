#include "client.hpp"

namespace live {

weave::Task<void> subscriptions(redis::Options options)
{
  const std::array modes{
    redis::SubscriptionMode::channels,
    redis::SubscriptionMode::patterns,
    redis::SubscriptionMode::sharded};
  const std::string payload{"message\0bytes", 13};
  for (auto mode : modes) {
    const bool pattern = mode == redis::SubscriptionMode::patterns;
    const auto name = pattern ? "weave:live:channel:*" : "weave:live:channel:one";
    std::vector<std::string> names{name, name};
    auto subscription = co_await redis::subscribe(options, names, mode);
    auto publisher = co_await redis::connect(options);
    // GCC 15 runs both arms of a conditional expression when each contains co_await.
    weave::i64 received = 0;
    if (mode == redis::SubscriptionMode::sharded) {
      received = co_await publisher.spublish("weave:live:channel:one", payload);
    } else {
      received = co_await publisher.publish("weave:live:channel:one", payload);
    }
    verify(received == 1, "duplicate subscriptions do not duplicate delivery");
    auto message = co_await subscription.next();
    verify(
      message && message->channel == "weave:live:channel:one" && message->payload == payload,
      "owning native subscription delivery");
    verify(message->pattern.has_value() == pattern, "pattern metadata");
    co_await subscription.unsubscribe();
    verify(!co_await subscription.next(), "unsubscribe drains to EOF");
    co_await subscription.disconnect();
    co_await publisher.disconnect();
  }
}

weave::Task<void> pooling(redis::Options options)
{
  options.database = 5;
  auto seed = co_await redis::connect(options);
  co_await seed.set("weave:live:pool", "original");
  auto pool = co_await redis::Pool::create(options, {.max_connections = 1});
  {
    auto db = co_await pool.acquire();
    redis::Command watch{"WATCH", "weave:live:pool"};
    co_await db->execute(std::move(watch));
    redis::Command select{"SELECT", "9"};
    co_await db->execute(std::move(select));
    redis::Command multi{"MULTI"};
    co_await db->execute(std::move(multi));
    redis::Command queued{"SET", "weave:live:pool", "must-not-leak"};
    auto response = co_await db->execute(std::move(queued));
    verify(response.text == "QUEUED", "lease can hold explicit transaction state");
  }

  auto restored = co_await pool.acquire();
  verify(co_await restored->get("weave:live:pool") == "original", "RESET restores database and authentication");
  redis::Command exec{"EXEC"};
  auto no_transaction = co_await weave::as_result(restored->execute(std::move(exec)));
  verify(
    !no_transaction && no_transaction.error() == redis::ClientError::server_error,
    "RESET discarded the open MULTI");
  co_await restored->ping();
  verify(pool.stats().created == 1, "physical connection reused after RESET");
  restored.release();
  pool.close();
  verify(pool.stats().idle == 0 && pool.stats().borrowed == 0 && pool.stats().discarded == 1, "pool close drains idle");
  co_await seed.disconnect();
  options.database = 9;
  auto other = co_await redis::connect(options);
  verify(!co_await other.get("weave:live:pool"), "queued mutation was never committed");
  co_await other.disconnect();
}

void blocking(redis::Options options)
{
  auto db = redis::BlockingConnection::connect(options);
  verify(db, "blocking connect");
  verify(db->set("weave:live:blocking", "value"), "blocking SET");
  auto value = db->get("weave:live:blocking");
  verify(value && *value == "value", "blocking GET");
  redis::Fields fields{{"field", "value"}};
  auto added = db->hset("weave:live:blocking-hash", fields);
  verify(added, "blocking typed hash");
  auto hash = db->hgetall("weave:live:blocking-hash");
  verify(hash && *hash == fields, "blocking owning fields");
  std::vector<redis::Command> batch{{"PING"}, {"GET", "weave:live:blocking"}};
  auto results = db->pipeline(batch);
  verify(results && results->size() == 2 && (*results)[1].text == "value", "blocking pipeline");
  std::vector<redis::Command> body{{"SET", "weave:live:blocking-tx", "value"}};
  auto committed = db->transaction(body);
  verify(committed && committed->kind == redis::ValueKind::array, "blocking transaction");
  const std::array modes{
    redis::SubscriptionMode::channels,
    redis::SubscriptionMode::patterns,
    redis::SubscriptionMode::sharded};
  for (auto mode : modes) {
    const bool pattern = mode == redis::SubscriptionMode::patterns;
    std::vector<std::string> names{pattern ? "weave:live:blocking:*" : "weave:live:blocking:channel"};
    auto subscription = redis::BlockingSubscription::subscribe(options, names, mode);
    verify(subscription, "blocking subscription");
    auto count = mode == redis::SubscriptionMode::sharded ? db->spublish("weave:live:blocking:channel", "payload")
                                                          : db->publish("weave:live:blocking:channel", "payload");
    verify(count && *count == 1, "blocking publish");
    auto received = subscription->next();
    verify(received && *received && (*received)->payload == "payload", "blocking delivery");
    verify(subscription->unsubscribe(), "blocking unsubscribe");
    auto ended = subscription->next();
    verify(ended && !*ended, "blocking unsubscribed EOF");
    verify(subscription->disconnect(), "blocking subscription disconnect");
  }
  verify(db->disconnect(), "blocking disconnect");
}

} // namespace live
