#include <weave>
#include <cstdlib>

static weave::Task<void> query()
{
  auto db = co_await weave::mysql::connect(std::getenv("MYSQL_URL"));
  auto stream = co_await db.stream("SELECT 1 AS id UNION ALL SELECT 2");

  while (auto row = co_await stream.next()) {
    auto id = co_await row["id"].unwrap_as<int>();
    WEAVE_LOG_INFO("ID: {}", id);
  }

  co_await stream.finish();
  co_await db.disconnect();
}

int main()
{
  return weave::run_main(query());
}
