#include <weave>
#include <cstdlib>
#include <utility>

namespace pg = weave::pg;

static weave::Task<void> query(pg::Pool &pool)
{
  // Borrows a connection and returns it.
  auto session = co_await pool.scalar<int>("SELECT pg_backend_pid()");
  WEAVE_LOG_INFO("Session {}", session);
}

static weave::Task<void> example(pg::Options options)
{
  auto pool = co_await pg::Pool::create(std::move(options), {.max_connections = 2, .min_connections = 2});

  // Four concurrent requests share two sessions on the calling Context.
  co_await weave::when_all(query(pool), query(pool), query(pool), query(pool));

  auto stats = pool.stats();
  WEAVE_LOG_INFO("Pool: {} idle, {} borrowed", stats.idle, stats.borrowed);
}

int main(int argc, char **argv)
{
  if (argc > 2) {
    WEAVE_LOG_ERROR("Usage: postgres_pool [connection-string]");
    return EXIT_FAILURE;
  }

  auto options = pg::Options::load(argc == 2 ? argv[1] : "");
  if (!options) {
    return weave::report_error(options);
  }

  return weave::run_main(example(std::move(*options)));
}
