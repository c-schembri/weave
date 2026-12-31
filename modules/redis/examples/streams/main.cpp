#include <weave>
#include <cstdlib>

static weave::Task<void> example()
{
  auto db = co_await weave::redis::connect(std::getenv("REDIS_URL"));

  const std::string key = "weave:example:events";
  auto id = co_await db.xadd(key, {{"recipient", "Ada"}});
  auto entries = co_await db.xrange(key, id, id, 1);
  for (const auto &entry : entries) {
    WEAVE_LOG_INFO("Stream entry {}: {} fields", entry.id, entry.fields.size());
  }
  co_await db.xdel(key, {id});
  co_await db.disconnect();
}

int main()
{
  return weave::run_main(example());
}
