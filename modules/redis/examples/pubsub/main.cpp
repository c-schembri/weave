#include <weave/redis.hpp>
#include <weave/io.hpp>
#include <weave/log.hpp>
#include <weave/port.hpp>
#include <weave/scope.hpp>
#include <weave/timer.hpp>
#include <cstdlib>
#include <string_view>

static weave::Task<void> example(weave::redis::Options options)
{
  auto subscription = co_await weave::redis::subscribe(options, {"weave:example:messages"});
  auto publisher = co_await weave::redis::connect(std::move(options));

  auto receive = [&]() -> weave::Task<void> {
    auto message = co_await subscription.next();
    if (message) {
      WEAVE_LOG_INFO("%s: %s", message->channel.c_str(), message->payload.c_str());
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

int main(int argc, char **argv)
{
  auto port = weave::parse_port(argc >= 2 ? argv[1] : "6379");
  const bool plaintext = argc == 3 && std::string_view{argv[2]} == "--plaintext";
  if (!port || argc > 3 || (argc == 3 && !plaintext)) {
    WEAVE_LOG_ERROR("Usage: redis_pubsub [port] [--plaintext]");
    return EXIT_FAILURE;
  }

  weave::redis::Options options{.port = *port, .plaintext = plaintext};
  options.password = std::getenv("REDIS_PASSWORD");
  if (const auto *user = std::getenv("REDIS_USER")) {
    options.user = user;
  }

  auto ctx = weave::Context::create();
  if (!ctx) {
    return weave::report_error(ctx.error());
  }
  auto completed = ctx->run(weave::timeout(std::chrono::seconds{10}, example(std::move(options))));
  if (!completed) {
    return weave::report_error(completed.error());
  }
}
