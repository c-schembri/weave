#include <weave>
#include "mysql_migrations.hpp"
#include <cstdlib>

static weave::Task<void> migrate()
{
  auto db = co_await weave::mysql::connect(std::getenv("MYSQL_URL"));
  const auto manifest = mysql_migrations();
  auto report = co_await weave::db::migrate(db, manifest);
  WEAVE_LOG_INFO("Applied: {}", report.applied);
  co_await db.disconnect();
}

int main()
{
  return weave::run_main(migrate());
}
