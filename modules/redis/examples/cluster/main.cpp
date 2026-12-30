#include <weave/redis.hpp>
#include <weave/io.hpp>
#include <weave/log.hpp>
#include <weave/port.hpp>
#include <weave/timer.hpp>
#include <cstdlib>
#include <string_view>

static weave::Task<void> example(weave::redis::ClusterOptions options)
{
  auto cluster = co_await weave::redis::Cluster::connect(std::move(options));

  const std::string key = "weave:example:{cluster}:recipient";
  co_await cluster.set(key, "Ada");
  auto recipient = co_await cluster.get(key);
  if (recipient) {
    WEAVE_LOG_INFO("Recipient: %s", recipient->c_str());
  }

  co_await cluster.disconnect();
}

int main(int argc, char **argv)
{
  auto port = weave::parse_port(argc >= 2 ? argv[1] : "6379");
  const bool plaintext = argc == 3 && std::string_view{argv[2]} == "--plaintext";
  if (!port || argc > 3 || (argc == 3 && !plaintext)) {
    WEAVE_LOG_ERROR("Usage: redis_cluster [seed-port] [--plaintext]");
    return EXIT_FAILURE;
  }
  weave::redis::ClusterOptions options{.seeds = {{"127.0.0.1", *port}}};
  options.connection.plaintext = plaintext;
  options.connection.password = std::getenv("REDIS_PASSWORD");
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
