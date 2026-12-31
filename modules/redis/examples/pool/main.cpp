#include <weave>
#include <cstdlib>

static weave::Task<void> borrower(weave::redis::Pool &pool, std::string key, std::string value)
{
  // Each call borrows a connection and returns it.
  co_await pool.set(key, std::move(value));
  auto recipient = co_await pool.get(std::move(key));
  if (recipient) {
    WEAVE_LOG_INFO("Recipient: {}", *recipient);
  }
}

static weave::Task<void> example()
{
  auto pool = co_await weave::redis::Pool::create(std::getenv("REDIS_URL"), {.max_connections = 2});

  co_await weave::when_all(
    borrower(pool, "weave:example:pool:a", "Ada"),
    borrower(pool, "weave:example:pool:b", "Grace"));

  pool.close();
}

int main()
{
  return weave::run_main(weave::timeout(std::chrono::seconds{10}, example()));
}
