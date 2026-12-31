#include <weave>
#include <cstdlib>
#include <vector>

static weave::Task<void> query()
{
  auto db = co_await weave::mysql::connect(std::getenv("MYSQL_URL"));
  std::vector<weave::mysql::Command> commands{
    {.sql = "SELECT 1 AS id"},
    {.sql = "SELECT * FROM information_schema.weave_example_missing_table"},
    {.sql = "SELECT ? AS id", .parameters = {42}}};
  auto outcomes = co_await db.batch(std::move(commands));

  // A completed SQL error is an outcome; later commands still run. This is not a transaction.
  for (const auto &outcome : outcomes) {
    if (outcome.failure) {
      WEAVE_LOG_ERROR("SQLSTATE {}: {}", outcome.failure->sqlstate, outcome.failure->message);
    } else {
      WEAVE_LOG_INFO("Results: {}", outcome.results.size());
    }
  }

  co_await db.disconnect();
}

int main()
{
  return weave::run_main(query());
}
