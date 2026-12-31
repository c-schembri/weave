#include <weave>
#include <cstdlib>

static weave::Task<void> example()
{
  // Any node of the cluster will do. The rest are found from it.
  auto seed = co_await weave::unwrap(weave::redis::Options::parse(std::getenv("REDIS_URL")));
  weave::redis::ClusterOptions options{.seeds = {{seed.host, seed.port}}, .connection = seed};
  auto cluster = co_await weave::redis::Cluster::connect(std::move(options));

  const std::string key = "weave:example:{cluster}:recipient";
  co_await cluster.set(key, "Ada");
  auto recipient = co_await cluster.get(key);
  if (recipient) {
    WEAVE_LOG_INFO("Recipient: {}", *recipient);
  }

  co_await cluster.disconnect();
}

int main()
{
  return weave::run_main(weave::timeout(std::chrono::seconds{10}, example()));
}
