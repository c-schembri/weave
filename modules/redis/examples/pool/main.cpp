#include <weave/redis.hpp>
#include <weave/io.hpp>
#include <weave/log.hpp>
#include <weave/port.hpp>
#include <weave/timer.hpp>
#include <cstdlib>
#include <string_view>

static weave::Task<void> borrower(weave::redis::Pool &pool, std::string key, std::string value)
{
  auto db = co_await pool.acquire();
  co_await db->set(key, std::move(value));
  auto recipient = co_await db->get(std::move(key));
  if (recipient) {
    WEAVE_LOG_INFO("Recipient: %s", recipient->c_str());
  }
}

static weave::Task<void> example(weave::redis::Options options)
{
  auto pool = co_await weave::redis::Pool::create(std::move(options), {.max_connections = 2});

  co_await weave::when_all(
    borrower(pool, "weave:example:pool:a", "Ada"),
    borrower(pool, "weave:example:pool:b", "Grace"));

  pool.close();
}

int main(int argc, char **argv)
{
  auto port = weave::parse_port(argc >= 2 ? argv[1] : "6379");
  const bool plaintext = argc == 3 && std::string_view{argv[2]} == "--plaintext";
  if (!port || argc > 3 || (argc == 3 && !plaintext)) {
    WEAVE_LOG_ERROR("Usage: redis_pool [port] [--plaintext]");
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
