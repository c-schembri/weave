#include <weave>
#include <cstdlib>

static weave::Task<void> example(std::string service)
{
  // Sentinel and the data server have separate logins. The data server's address comes from Sentinel.
  auto sentinel = co_await weave::unwrap(weave::redis::Options::parse(std::getenv("REDIS_SENTINEL_URL")));
  auto connection = co_await weave::unwrap(weave::redis::Options::parse(std::getenv("REDIS_URL")));
  weave::redis::SentinelOptions options{
    .sentinels = {{sentinel.host, sentinel.port}},
    .service = std::move(service),
    .sentinel = sentinel,
    .connection = connection};
  auto db = co_await weave::redis::Sentinel::connect(std::move(options));
  const std::string key = "weave:example:sentinel:recipient";
  co_await db.set(key, "Ada");
  auto recipient = co_await db.get(key);
  if (recipient) {
    WEAVE_LOG_INFO("Recipient: {}", *recipient);
  }

  co_await db.disconnect();
}

int main(int argc, char **argv)
{
  const std::string service = argc == 2 ? argv[1] : "shipping";
  return weave::run_main(weave::timeout(std::chrono::seconds{10}, example(service)));
}
