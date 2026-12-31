#include <weave/main.hpp>
#include <weave/port.hpp>
#include <weave/postgres.hpp>
#include <weave/timer.hpp>
#include <chrono>
#ifdef WEAVE_POSTGRES_TEST_RUNTIME
#include <weave/runtime.hpp>
#endif
#include <cstdio>
#include <cstdlib>
#include <source_location>

namespace pg = weave::pg;
using namespace std::chrono_literals;

struct Item {
  int id;
  std::string name;
  std::optional<int> stock;
};

static void check(bool value, std::source_location where = std::source_location::current())
{
  if (!value) {
    std::fprintf(stderr, "Live query check failed: %u\n", where.line());
    std::_Exit(1);
  }
}

static weave::Task<void> queries(pg::Connection &db)
{
  co_await db.query("CREATE TEMP TABLE items(id int PRIMARY KEY, name text NOT NULL, stock int)");
  auto inserted = co_await db.execute("INSERT INTO items VALUES ($1, $2, $3)", 1, "bolt", std::optional<int>{});
  check(inserted.command == "INSERT 0 1");
  co_await db.execute("INSERT INTO items VALUES ($1, $2, $3)", 2, std::string{"nut; DROP TABLE items"}, 7);

  auto items = co_await db.query_all<Item>("SELECT * FROM items ORDER BY id");
  check(items.size() == 2 && items[0].name == "bolt" && !items[0].stock);
  check(items[1].name == "nut; DROP TABLE items" && items[1].stock == 7);
  auto ids = co_await db.query_all<int>("SELECT id FROM items WHERE id > $1", 1);
  check(ids == std::vector<int>{2});
  check((co_await db.query_all<Item>("SELECT * FROM items WHERE false")).empty());

  auto stocks = co_await db.query_all<std::optional<int>>("SELECT stock FROM items ORDER BY id");
  check(stocks.size() == 2 && !stocks[0] && stocks[1] == 7);
  auto null = co_await weave::as_result(db.query_all<int>("SELECT stock FROM items"));
  check(!null && db.open());
  auto wide = co_await weave::as_result(db.query_all<int>("SELECT id, stock FROM items"));
  check(!wide && wide.error() == pg::DecodeError::unexpected_shape);
  auto shapeless = co_await weave::as_result(db.query_all<int>("SET application_name = 'x'"));
  check(!shapeless && shapeless.error() == pg::DecodeError::unexpected_shape);

  auto missing = co_await weave::as_result(db.query("SELECT * FROM no_such_table"));
  check(!missing && missing.error().message() == "PostgreSQL error 42P01: undefined_table");
  check(db.last_error().message().contains("no_such_table"));
  auto custom = co_await weave::as_result(db.query("DO $$BEGIN RAISE SQLSTATE 'ZZ123'; END$$"));
  check(!custom && custom.error().message() == "PostgreSQL error ZZ123");
}

static weave::Task<void> streams(pg::Connection &db)
{
  auto rows = co_await db.stream("SELECT n FROM generate_series(1, $1::int) n", 20'000);
  check(rows.columns().size() == 1 && rows.columns()[0].name == "n" && !rows.done());
  auto busy = co_await weave::as_result(db.query("SELECT 1"));
  check(!busy && db.open());
  weave::i64 total = 0;
  while (auto row = co_await rows.next()) {
    total += co_await row[0].unwrap_as<int>();
  }
  check(total == 200'010'000 && rows.done() && db.transaction() == pg::Transaction::idle);
  check(!(co_await rows.next()));
  check(co_await db.scalar<int>("SELECT 1") == 1);

  auto skipped = co_await db.stream("SELECT generate_series(1, 1000)");
  check((co_await skipped.next()).has_value());
  co_await skipped.finish();
  check(skipped.done());

  auto empty = co_await db.stream("SELECT 1 WHERE false");
  check(empty.columns().size() == 1 && !(co_await empty.next()));
  auto command = co_await db.stream("UPDATE items SET stock = 1 WHERE id = $1", 1);
  check(command.columns().empty() && !(co_await command.next()));

  auto invalid = co_await weave::as_result(db.stream("SELECT * FROM no_such_table"));
  check(!invalid && pg::sqlstate(invalid.error()) == "42P01" && db.open());
  auto several = co_await weave::as_result(db.stream("SELECT 1; SELECT 2"));
  check(!several && pg::sqlstate(several.error()) == "42601" && db.open());

  auto failing = co_await db.stream("SELECT 1 / (3 - n) FROM generate_series(1, 5) n");
  weave::Result<void> outcome;
  while (outcome) {
    auto row = co_await weave::as_result(failing.next());
    if (!row) {
      outcome = std::unexpected(row.error());
    } else {
      check(row->has_value());
    }
  }
  check(pg::sqlstate(outcome.error()) == "22012" && failing.done() && db.open());
  auto again = co_await weave::as_result(failing.next());
  check(!again && again.error() == outcome.error());
  check(co_await db.scalar<int>("SELECT 1") == 1);
}

static weave::Task<int> count(pg::Connection &db)
{
  return db.scalar<int>("SELECT count(*)::int FROM items");
}

static weave::Task<void> transactions(pg::Connection &db)
{
  const int before = co_await count(db);
  const int added = co_await pg::transaction(db, [](pg::Connection &tx) -> weave::Task<int> {
    co_await tx.execute("INSERT INTO items VALUES ($1, $2)", 10, "committed");
    co_return 10;
  });
  check(added == 10 && db.transaction() == pg::Transaction::idle && co_await count(db) == before + 1);

  auto failed = co_await weave::as_result(pg::transaction(db, [](pg::Connection &tx) -> weave::Task<void> {
    co_await tx.execute("INSERT INTO items VALUES ($1, $2)", 11, "rolled back");
    co_await tx.execute("INSERT INTO items VALUES ($1, $2)", 10, "duplicate");
  }));
  check(!failed && failed.error().message() == "PostgreSQL error 23505: unique_violation");
  check(db.last_error().message().contains("duplicate key"));
  check(db.last_failure()->error == failed.error());
  check(db.transaction() == pg::Transaction::idle && co_await count(db) == before + 1);

  // Application failures without any SQL error roll back too.
  auto rejected = co_await weave::as_result(pg::transaction(db, [](pg::Connection &tx) -> weave::Task<void> {
    co_await tx.execute("DELETE FROM items");
    co_await weave::fail(std::errc::permission_denied);
  }));
  check(!rejected && rejected.error() == std::errc::permission_denied && co_await count(db) == before + 1);

  auto swallowed = co_await weave::as_result(pg::transaction(db, [](pg::Connection &tx) -> weave::Task<void> {
    co_await tx.execute("DELETE FROM items");
    static_cast<void>(co_await weave::as_result(tx.query("SELECT 1 / 0")));
  }));
  check(!swallowed && pg::sqlstate(swallowed.error()) == "25P02" && co_await count(db) == before + 1);

  auto nested = co_await weave::as_result(pg::transaction(db, [](pg::Connection &tx) -> weave::Task<void> {
    co_await pg::transaction(tx, [](pg::Connection &) -> weave::Task<void> {
      co_return;
    });
  }));
  check(!nested && nested.error() == pg::Error::transaction_state && db.transaction() == pg::Transaction::idle);
  auto ended = co_await weave::as_result(pg::transaction(db, [](pg::Connection &tx) -> weave::Task<void> {
    co_await tx.query("COMMIT");
  }));
  check(!ended && ended.error() == pg::Error::transaction_state && db.open());

  // A deferred constraint fails at COMMIT itself.
  co_await db.query("CREATE TEMP TABLE late(id int UNIQUE DEFERRABLE INITIALLY DEFERRED)");
  auto deferred = co_await weave::as_result(pg::transaction(db, [](pg::Connection &tx) -> weave::Task<void> {
    co_await tx.query("INSERT INTO late VALUES (1), (1)");
  }));
  check(!deferred && pg::sqlstate(deferred.error()) == "23505" && db.transaction() == pg::Transaction::idle);

  auto isolation = co_await pg::transaction(
    db,
    [](pg::Connection &tx) {
      return tx.scalar<std::string>("SHOW transaction_isolation");
    },
    {.isolation = pg::Isolation::serializable, .read_only = true});
  check(isolation == "serializable");
  auto written = co_await weave::as_result(
    pg::transaction(
      db,
      [](pg::Connection &tx) -> weave::Task<void> {
        co_await tx.query("CREATE TABLE never(id int)");
      },
      {.read_only = true}));
  check(!written && pg::sqlstate(written.error()) == "25006");

  // Cancelling between statements keeps the session; cancelling a statement closes it.
  auto idle = co_await weave::as_result(
    weave::timeout(50ms, pg::transaction(db, [](pg::Connection &tx) -> weave::Task<void> {
      co_await tx.execute("DELETE FROM items");
      co_await weave::sleep_for(30s);
    })));
  check(!idle && idle.error() == std::errc::timed_out);
  check(db.transaction() == pg::Transaction::idle && co_await count(db) == before + 1);

  {
    auto unstarted = pg::transaction(db, [](pg::Connection &) -> weave::Task<void> {
      co_return;
    });
  }
  check(co_await count(db) == before + 1);
}

static weave::Task<void> timeouts(pg::Options options)
{
  options.command_timeout = 200ms;
  auto db = co_await pg::connect(options);
  check(db.advanced().configuration()->command_timeout == 200ms);
  check(co_await db.scalar<int>("SELECT 1") == 1);

  // Streams are not limited.
  auto rows = co_await db.stream("SELECT pg_sleep(0.1) FROM generate_series(1, 4)");
  co_await rows.finish();

  auto slow = co_await weave::as_result(db.query("SELECT pg_sleep(30)"));
  check(!slow && slow.error() == std::errc::timed_out && !db.open());
  check(db.last_failure()->error == std::errc::timed_out);

  co_await db.advanced().reset(options);
  auto aborted = co_await weave::as_result(pg::transaction(db, [](pg::Connection &tx) -> weave::Task<void> {
    co_await tx.query("SELECT pg_sleep(30)");
  }));
  check(!aborted && aborted.error() == std::errc::timed_out && !db.open());

  options.command_timeout = {};
  options.settings = {{"statement_timeout", "100ms"}};
  auto limited = co_await pg::connect(options);
  auto stopped = co_await weave::as_result(limited.query("SELECT pg_sleep(30)"));
  check(!stopped && pg::sqlstate(stopped.error()) == "57014" && limited.open());
  options.settings.clear();

  auto dropped = co_await pg::connect(options);
  {
    auto unfinished = co_await dropped.stream("SELECT generate_series(1, 100000)");
    check((co_await unfinished.next()).has_value());
  }
  check(!dropped.open());

  options.command_timeout = -1ms;
  auto invalid = co_await weave::as_result(pg::connect(options));
  check(!invalid && invalid.error() == std::errc::invalid_argument);
}

static weave::Task<void> pooled(pg::Options options)
{
  auto pool = co_await pg::Pool::create(std::move(options), {.max_connections = 1});
  auto process = co_await pool.scalar<int>("SELECT pg_backend_pid()");
  co_await pool.execute("SET application_name = 'left over'");
  check(co_await pool.scalar<std::string>("SHOW application_name") != "left over");
  check(co_await pool.query_all<int>("SELECT generate_series(1, $1::int)", 3) == std::vector{1, 2, 3});
  check(!(co_await pool.query_optional<int>("SELECT 1 WHERE false")));

  auto failed = co_await weave::as_result(pool.execute("SELECT 1/0"));
  check(!failed && pg::sqlstate(failed.error()) == "22012");

  auto inside = co_await pg::transaction(pool, [](pg::Connection &tx) -> weave::Task<int> {
    co_await tx.execute("CREATE TEMPORARY TABLE kept (id int) ON COMMIT DROP");
    co_await tx.execute("INSERT INTO kept VALUES ($1)", 7);
    co_return co_await tx.scalar<int>("SELECT id FROM kept");
  });
  check(inside == 7);
  auto aborted = co_await weave::as_result(pg::transaction(pool, [](pg::Connection &tx) -> weave::Task<void> {
    co_await tx.execute("SELECT 1");
    co_await weave::fail(std::errc::io_error);
  }));
  check(!aborted && aborted.error() == std::errc::io_error);

  // Everything ran on one healthy connection.
  check(co_await pool.scalar<int>("SELECT pg_backend_pid()") == process);
  check(pool.stats().created == 1 && pool.stats().borrowed == 0);
}

static weave::Task<void> session(pg::Options options)
{
  {
    auto db = co_await pg::connect(options);
    co_await queries(db);
    co_await streams(db);
    co_await transactions(db);
    co_await db.disconnect();
  }
  co_await pooled(options);
  co_await timeouts(std::move(options));
}

int main(int argc, char **argv)
{
  auto port = argc == 3 ? weave::parse_port(argv[1]) : weave::Result<weave::u16>{weave::u16{0}};
  if (!port || *port == 0) {
    std::fputs("usage: weave_postgres_queries_live PORT USER (plaintext, trusted loopback server)\n", stderr);
    return 1;
  }

  pg::Options options{.host = "127.0.0.1", .port = *port, .user = argv[2], .database = "postgres", .plaintext = true};
#ifdef WEAVE_POSTGRES_TEST_RUNTIME
  auto runtime = weave::Runtime::create({.workers = 4, .scheduler = weave::Scheduler::work_stealing});
  check(runtime.has_value());
  std::vector<weave::JoinHandle<void>> jobs;
  for (int index = 0; index < 8; ++index) {
    auto job = runtime->spawn(session(options));
    check(job.has_value());
    jobs.push_back(std::move(*job));
  }
  for (auto &job : jobs) {
    if (auto result = std::move(job).get(); !result) {
      return weave::report_error(result);
    }
  }
#endif
  const int code = weave::run_main(session(options));
  if (code == 0) {
    std::puts("Live queries, streams, transactions, pools and timeouts passed");
  }
  return code;
}
