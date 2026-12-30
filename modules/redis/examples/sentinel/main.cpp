#include <weave/redis.hpp>
#include <weave/io.hpp>
#include <weave/log.hpp>
#include <weave/port.hpp>
#include <weave/timer.hpp>
#include <cstdlib>
#include <string_view>

static weave::Task<void> example(weave::redis::SentinelOptions options)
{
  auto db = co_await weave::redis::Sentinel::connect(std::move(options));
  const std::string key = "weave:example:sentinel:recipient";
  co_await db.set(key, "Ada");
  auto recipient = co_await db.get(key);
  if (recipient) {
    WEAVE_LOG_INFO("Recipient: %s", recipient->c_str());
  }

  co_await db.disconnect();
}

int main(int argc, char **argv)
{
  auto port = weave::parse_port(argc >= 2 ? argv[1] : "26379");
  const bool plaintext = argc == 4 && std::string_view{argv[3]} == "--plaintext";
  if (!port || argc > 4 || (argc == 4 && !plaintext)) {
    WEAVE_LOG_ERROR("Usage: redis_sentinel [sentinel-port] [service] [--plaintext]");
    return EXIT_FAILURE;
  }

  weave::redis::SentinelOptions options{
    .sentinels = {{"127.0.0.1", *port}},
    .service = argc >= 3 ? argv[2] : "shipping"};
  options.sentinel.plaintext = plaintext;
  options.connection.plaintext = plaintext;
  options.sentinel.password = std::getenv("REDIS_SENTINEL_PASSWORD");
  options.connection.password = std::getenv("REDIS_PASSWORD");
  if (const auto *user = std::getenv("REDIS_SENTINEL_USER")) {
    options.sentinel.user = user;
  }
  if (const auto *user = std::getenv("REDIS_USER")) {
    options.connection.user = user;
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
