#include <weave>
#include <cstdlib>
#include <string>

static weave::Task<void> query()
{
  auto pool = co_await weave::mysql::Pool::create(std::getenv("MYSQL_URL"), {.max_connections = 8});

  // Each call borrows a connection and returns it.
  auto id = co_await pool.scalar<int>("SELECT ?", 42);
  WEAVE_LOG_INFO("ID: {}", id);

  // Acquire one yourself for several statements on the same session.
  auto db = co_await pool.acquire();
  co_await db->execute("SET @recipient = 'Ada'");
  auto recipient = co_await db->scalar<std::string>("SELECT @recipient");
  WEAVE_LOG_INFO("Recipient: {}", recipient);
}

int main()
{
  return weave::run_main(query());
}
