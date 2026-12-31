#include <weave>
#include <cstdlib>

static weave::Task<void> example()
{
  auto options = co_await weave::unwrap(weave::redis::Options::parse(std::getenv("REDIS_URL")));
  auto subscription = co_await weave::redis::subscribe(options, {"weave:example:messages"});
  auto publisher = co_await weave::redis::connect(std::move(options));

  auto receive = [&]() -> weave::Task<void> {
    auto message = co_await subscription.next();
    if (message) {
      WEAVE_LOG_INFO("{}: {}", message->channel, message->payload);
    }
  };
  auto publish = [&]() -> weave::Task<void> {
    co_await publisher.publish("weave:example:messages", "Hello from Weave");
  };

  co_await weave::when_all(receive(), publish());

  co_await subscription.unsubscribe();
  co_await subscription.disconnect();
  co_await publisher.disconnect();
}

int main()
{
  return weave::run_main(weave::timeout(std::chrono::seconds{10}, example()));
}
