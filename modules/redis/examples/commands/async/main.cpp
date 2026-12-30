#include <weave/redis.hpp>
#include <weave/io.hpp>
#include <weave/log.hpp>
#include <weave/port.hpp>
#include <cstdlib>
#include <string_view>

static weave::Task<void> example(weave::redis::Options options)
{
  auto db = co_await weave::redis::connect(std::move(options));
  co_await db.set("weave:example:recipient", "Ada");
  auto recipient = co_await db.get("weave:example:recipient");
  if (recipient) {
    WEAVE_LOG_INFO("Recipient: %s", recipient->c_str());
  }

  co_await db.disconnect();
}

int main(int argc, char **argv)
{
  auto port = weave::parse_port(argc >= 2 ? argv[1] : "6379");
  const bool plaintext = argc == 3 && std::string_view{argv[2]} == "--plaintext";
  if (!port || argc > 3 || (argc == 3 && !plaintext)) {
    WEAVE_LOG_ERROR("Usage: redis_key_value [port] [--plaintext]");
    return EXIT_FAILURE;
  }

  weave::redis::Options options{.port = *port, .plaintext = plaintext};
  if (const auto *password = std::getenv("REDIS_PASSWORD")) {
    options.password = password;
  }
  if (const auto *user = std::getenv("REDIS_USER")) {
    options.user = user;
  }

  auto ctx = weave::Context::create();
  if (!ctx) {
    return weave::report_error(ctx.error());
  }
  auto result = ctx->run(example(std::move(options)));
  if (!result) {
    return weave::report_error(result.error());
  }
}
