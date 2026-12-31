#include <weave/mysql.hpp>
#include <weave/scope.hpp>
#include <weave/tcp.hpp>
#include <weave/timer.hpp>
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>
#include <chrono>
#include <algorithm>
#include <cstring>

using namespace std::chrono_literals;
using Bytes = std::vector<std::byte>;
using weave::mysql::ClientError;

struct Item {
  int id;
  std::string name;
  std::optional<int> stock;
};

namespace {

void put(Bytes &bytes, weave::u64 value, std::size_t size)
{
  for (std::size_t index = 0; index < size; ++index) {
    bytes.push_back(std::byte{static_cast<weave::u8>(value >> (8 * index))});
  }
}

void raw(Bytes &bytes, std::string_view value)
{
  const auto data = std::as_bytes(std::span{value});
  bytes.insert(bytes.end(), data.begin(), data.end());
}

void text(Bytes &bytes, std::string_view value)
{
  put(bytes, value.size(), 1);
  raw(bytes, value);
}

Bytes column(std::string_view name, weave::u8 type)
{
  Bytes bytes;
  text(bytes, "def");
  for (int index = 0; index < 3; ++index) {
    text(bytes, "");
  }
  text(bytes, name);
  text(bytes, "");
  put(bytes, 12, 1);
  put(bytes, 45, 2);
  put(bytes, 128, 4);
  put(bytes, type, 1);
  put(bytes, 0, 5);
  return bytes;
}

Bytes failure(weave::u16 number, std::string_view message)
{
  Bytes bytes{std::byte{0xff}};
  put(bytes, number, 2);
  raw(bytes, message);
  return bytes;
}

// A tiny MySQL server: enough protocol for commands, prepared rows and transaction status flags.
struct Server {
  weave::TcpStream stream;
  std::vector<std::string> &log;
  weave::u8 sequence = 0;
  weave::u16 status = 2;
  std::string statement;

  weave::Task<void> send(Bytes bytes)
  {
    Bytes packet;
    put(packet, bytes.size(), 3);
    put(packet, sequence++, 1);
    packet.insert(packet.end(), bytes.begin(), bytes.end());
    co_await stream.write_all(packet);
  }

  weave::Task<Bytes> receive()
  {
    std::array<std::byte, 4> header{};
    co_await stream.read_exactly(header);
    sequence = static_cast<weave::u8>(std::to_integer<unsigned>(header[3]) + 1);
    Bytes bytes(std::to_integer<std::size_t>(header[0]) | (std::to_integer<std::size_t>(header[1]) << 8));
    co_await stream.read_exactly(bytes);
    co_return bytes;
  }

  weave::Task<void> ok()
  {
    Bytes bytes(3);
    put(bytes, status, 2);
    put(bytes, 0, 2);
    co_await send(std::move(bytes));
  }

  weave::Task<void> eof()
  {
    Bytes bytes{std::byte{0xfe}, std::byte{0}, std::byte{0}};
    put(bytes, status, 2);
    co_await send(std::move(bytes));
  }

  weave::Task<void> login()
  {
    const std::string_view nonce = "0123456789abcdefghij";
    const weave::u32 capabilities = 1 | 4 | 8 | 512 | 8192 | 32768 | 524288;
    Bytes bytes{std::byte{10}};
    raw(bytes, "8.4-fixture");
    put(bytes, 0, 1);
    put(bytes, 123, 4);
    raw(bytes, nonce.substr(0, 8));
    put(bytes, 0, 1);
    put(bytes, capabilities, 2);
    put(bytes, 45, 1);
    put(bytes, status, 2);
    put(bytes, capabilities >> 16, 2);
    put(bytes, 21, 1);
    bytes.resize(bytes.size() + 10);
    raw(bytes, nonce.substr(8));
    put(bytes, 0, 1);
    raw(bytes, "caching_sha2_password");
    put(bytes, 0, 1);
    co_await send(std::move(bytes));
    co_await receive();
    co_await send({std::byte{1}, std::byte{3}});
    co_await ok();
  }

  bool rows(std::string_view sql) const
  {
    return sql.starts_with("SELECT");
  }

  static std::vector<Bytes> columns(std::string_view sql)
  {
    if (sql.contains("name")) {
      return {column("name", 253), column("id", 8), column("stock", 8)};
    }
    return {column("value", 8)};
  }

  weave::Task<void> prepare()
  {
    const bool selects = rows(statement);
    const auto parameters = static_cast<weave::u64>(std::ranges::count(statement, '?'));
    auto described = columns(statement);
    Bytes bytes{std::byte{0}};
    put(bytes, 7, 4);
    put(bytes, selects ? described.size() : 0, 2);
    put(bytes, parameters, 2);
    put(bytes, 0, 3);
    co_await send(std::move(bytes));
    for (weave::u64 index = 0; index < parameters; ++index) {
      co_await send(column("?", 8));
    }
    if (parameters) {
      co_await eof();
    }
    if (selects) {
      for (auto &item : described) {
        co_await send(std::move(item));
      }
      co_await eof();
    }
  }

  weave::Task<void> execute()
  {
    auto described = columns(statement);
    const bool records = described.size() == 3;
    Bytes count;
    put(count, described.size(), 1);
    co_await send(std::move(count));
    for (auto &item : described) {
      co_await send(std::move(item));
    }
    co_await eof();

    const int total = statement.contains("none") ? 0 : statement.contains("two") ? 2 : 1;
    for (int index = 1; index <= total; ++index) {
      Bytes row{std::byte{0}};
      const bool null = records && index == 1;
      put(row, null ? 1 << 4 : 0, 1);
      if (records) {
        text(row, index == 1 ? "bolt" : "nut");
      }
      put(row, static_cast<weave::u64>(index), 8);
      if (records && !null) {
        put(row, 7, 8);
      }
      co_await send(std::move(row));
    }
    co_await eof();
  }

  // Returns after COM_QUIT or when the client goes away.
  weave::Task<void> run()
  {
    co_await login();
    for (;;) {
      auto packet = co_await receive();
      const auto command = std::to_integer<int>(packet.at(0));
      std::string sql(packet.size() - 1, '\0');
      std::memcpy(sql.data(), packet.data() + 1, sql.size());
      if (command == 1) {
        log.push_back("quit");
        co_return;
      }
      if (command == 25) {
        log.push_back("close");
        continue;
      }
      if (command == 31) {
        log.push_back("reset");
        status = 2;
        co_await ok();
        continue;
      }
      if (command == 22) {
        statement = sql;
        log.push_back(sql);
        co_await prepare();
        continue;
      }
      if (command == 3 && sql.starts_with("SELECT DATABASE()")) {
        // The pool checks the selected database after a reset. 0xfb is a text NULL.
        co_await send({std::byte{1}});
        co_await send(column("current_database", 253));
        co_await eof();
        co_await send({std::byte{0xfb}});
        co_await eof();
        continue;
      }
      if (command == 3) {
        statement = sql;
        log.push_back(sql);
      }

      if (statement.contains("SLEEP")) {
        continue;
      }
      if (statement.contains("DUPLICATE")) {
        co_await send(failure(1062, "#23000Duplicate entry"));
        continue;
      }
      if (statement.contains("DEADLOCK")) {
        status &= static_cast<weave::u16>(~1);
        co_await send(failure(1213, "#40001Deadlock found"));
        continue;
      }
      if (statement.starts_with("START TRANSACTION")) {
        status |= 1;
      }
      if (statement == "COMMIT" || statement == "ROLLBACK" || statement == "CREATE TABLE") {
        status &= static_cast<weave::u16>(~1);
      }
      if (rows(statement)) {
        co_await execute();
      } else {
        co_await ok();
      }
    }
  }
};

using Scenario = weave::Task<void> (*)(weave::mysql::Connection &, std::vector<std::string> &);

weave::Task<void> exercise(Scenario body, std::chrono::milliseconds command_timeout)
{
  auto listener = co_await weave::tcp::listen("127.0.0.1", 0);
  std::vector<std::string> log;
  auto server = [&]() -> weave::Task<void> {
    Server peer{co_await listener.accept(), log};
    static_cast<void>(co_await weave::as_result(peer.run()));
  };
  auto client = [&]() -> weave::Task<void> {
    auto db = co_await weave::mysql::connect(
      {.host = "127.0.0.1",
        .port = listener.local_port(),
        .user = "test",
        .password = "test",
        .plaintext = true,
        .command_timeout = command_timeout});
    co_await body(db, log);
  };
  co_await weave::when_all(server(), client());
}

void run(Scenario body, std::chrono::milliseconds command_timeout = {})
{
  auto ctx = weave::Context::create();
  REQUIRE(ctx);
  if (!ctx) {
    return;
  }
  auto result = ctx->run(weave::timeout(10s, exercise(body, command_timeout)));
  CHECK_MESSAGE(result, (result ? "" : result.error().message()));
}

} // namespace

TEST_CASE("MySQL parameters copy text, move owners and bind every form of NULL")
{
  auto values = weave::mysql::params(1, "text", std::optional<int>{}, nullptr, std::optional<std::string>{"set"}, true);
  REQUIRE(values.size() == 6);
  CHECK(weave::mysql::params().empty());

  static_assert(weave::mysql::detail::Bindable<const char (&)[4]>);
  static_assert(weave::mysql::detail::Bindable<std::optional<double>>);
  static_assert(!weave::mysql::detail::Bindable<std::vector<weave::mysql::Parameter>>);
}

TEST_CASE("MySQL server errors name the condition")
{
  CHECK(weave::mysql::server_error(1146).message() == "MySQL error 1146: ER_NO_SUCH_TABLE");
  CHECK(weave::mysql::server_error(1).message() == "MySQL error 1");
  CHECK(weave::mysql::server_error(65535).message() == "MySQL error 65535");
}

TEST_CASE("MySQL query helpers decode one, optional, all and scalar results")
{
  run([](weave::mysql::Connection &db, std::vector<std::string> &) -> weave::Task<void> {
    auto item = co_await db.query_one<Item>("SELECT name one WHERE id = ?", 1);
    CHECK(item.id == 1);
    CHECK(item.name == "bolt");
    CHECK_FALSE(item.stock);

    auto items = co_await db.query_all<Item>("SELECT name two WHERE id < ?", 9);
    REQUIRE(items.size() == 2);
    if (items.size() == 2) {
      CHECK(items[1].name == "nut");
      CHECK(items[1].stock == 7);
    }
    CHECK((co_await db.query_all<Item>("SELECT name none WHERE id = ?", 9)).empty());
    CHECK(co_await db.query_all<int>("SELECT two WHERE id < ?", 9) == std::vector{1, 2});
    CHECK(co_await db.scalar<int>("SELECT one WHERE id = ?", 9) == 1);
    CHECK_FALSE(co_await db.query_optional<Item>("SELECT name none WHERE id = ?", 9));

    auto none = co_await weave::as_result(db.query_one<Item>("SELECT name none WHERE id = ?", 9));
    CHECK((!none && none.error() == ClientError::no_rows));
    auto many = co_await weave::as_result(db.query_optional<Item>("SELECT name two WHERE id = ?", 9));
    CHECK((!many && many.error() == ClientError::too_many_rows));
    auto wide = co_await weave::as_result(db.scalar<int>("SELECT name one WHERE id = ?", 9));
    CHECK((!wide && wide.error() == ClientError::unexpected_shape));
    auto command = co_await weave::as_result(db.query_all<int>("UPDATE items SET id = ?", 9));
    CHECK((!command && command.error() == ClientError::unexpected_shape));

    auto convert = [&]() -> weave::Task<int> {
      auto result = co_await db.execute("SELECT name one WHERE id = ?", 1);
      co_return co_await result.rows.front()["stock"].unwrap_as<int>();
    };
    auto null = co_await weave::as_result(convert());
    CHECK((!null && null.error() == ClientError::null_value));

    co_await db.execute("DELETE FROM items WHERE id = ?", 1);
    CHECK(db.open());
    co_await db.disconnect();
  });
}

TEST_CASE("MySQL pools run queries and transactions directly on a reset connection")
{
  auto exercise = []() -> weave::Task<void> {
    auto listener = co_await weave::tcp::listen("127.0.0.1", 0);
    std::vector<std::string> log;
    auto server = [&]() -> weave::Task<void> {
      Server peer{co_await listener.accept(), log};
      static_cast<void>(co_await weave::as_result(peer.run()));
    };
    auto client = [&]() -> weave::Task<void> {
      const auto url = "mysql://test:test@127.0.0.1:" + std::to_string(listener.local_port()) + "?ssl-mode=disabled";
      auto pool = co_await weave::mysql::Pool::create(url, {.max_connections = 1});
      CHECK(co_await pool.scalar<int>("SELECT one WHERE id = ?", 9) == 1);
      CHECK(std::ranges::count(log, "reset") == 0);
      CHECK(co_await pool.query_all<int>("SELECT two WHERE id < ?", 9) == std::vector{1, 2});
      CHECK(std::ranges::count(log, "reset") == 1);
      CHECK_FALSE(co_await pool.query_optional<Item>("SELECT name none WHERE id = ?", 9));
      auto item = co_await pool.query_one<Item>("SELECT name one WHERE id = ?", 1);
      CHECK(item.name == "bolt");
      co_await pool.execute("UPDATE items");

      auto duplicate = co_await weave::as_result(pool.execute("DUPLICATE"));
      CHECK((!duplicate && duplicate.error() == weave::mysql::server_error(1062)));

      auto value = co_await weave::mysql::transaction(pool, [](weave::mysql::Connection &tx) {
        return tx.scalar<int>("SELECT one WHERE id = ?", 1);
      });
      CHECK(value == 1);
      CHECK(std::ranges::count(log, "COMMIT") == 1);
      CHECK(pool.stats().created == 1);
      CHECK(pool.stats().borrowed == 0);
    };
    co_await weave::when_all(server(), client());
  };

  auto ctx = weave::Context::create();
  REQUIRE(ctx);
  if (!ctx) {
    return;
  }
  auto result = ctx->run(weave::timeout(10s, exercise()));
  CHECK_MESSAGE(result, (result ? "" : result.error().message()));
}

TEST_CASE("MySQL parameterized streams close their statement and free the session")
{
  run([](weave::mysql::Connection &db, std::vector<std::string> &log) -> weave::Task<void> {
    auto rows = co_await db.stream("SELECT name two WHERE id < ?", 9);
    int count = 0;
    while (auto row = co_await rows.next()) {
      ++count;
      CHECK(co_await row["id"].unwrap_as<int>() == count);
      auto item = co_await row.unwrap_as<Item>();
      CHECK(item.id == count);
    }
    CHECK(count == 2);
    CHECK(co_await db.scalar<int>("SELECT one WHERE id = ?", 1) == 1);
    CHECK(std::ranges::count(log, "close") >= 1);
    co_await db.disconnect();
  });
}

TEST_CASE("MySQL transactions commit on success and roll back every failure")
{
  run([](weave::mysql::Connection &db, std::vector<std::string> &log) -> weave::Task<void> {
    using weave::mysql::Connection;
    const int value = co_await weave::mysql::transaction(db, [](Connection &tx) {
      return tx.scalar<int>("SELECT one WHERE id = ?", 1);
    });
    CHECK(value == 1);
    CHECK(log.back() == "COMMIT");

    auto duplicate = co_await weave::as_result(weave::mysql::transaction(db, [](Connection &tx) -> weave::Task<void> {
      co_await tx.execute("INSERT DUPLICATE");
    }));
    CHECK((!duplicate && duplicate.error().message() == "MySQL error 1062: ER_DUP_ENTRY"));
    CHECK(log.back() == "ROLLBACK");
    auto details = db.last_failure();
    CHECK((details && *details && (*details)->message == "Duplicate entry"));

    auto deadlock = co_await weave::as_result(weave::mysql::transaction(db, [](Connection &tx) -> weave::Task<void> {
      static_cast<void>(co_await weave::as_result(tx.execute("UPDATE DEADLOCK")));
    }));
    CHECK((!deadlock && deadlock.error() == ClientError::transaction_state));

    auto implicit = co_await weave::as_result(weave::mysql::transaction(db, [](Connection &tx) -> weave::Task<void> {
      co_await tx.execute("CREATE TABLE");
    }));
    CHECK((!implicit && implicit.error() == ClientError::transaction_state));

    auto nested = co_await weave::as_result(weave::mysql::transaction(db, [](Connection &tx) -> weave::Task<void> {
      co_await weave::mysql::transaction(tx, [](Connection &) -> weave::Task<void> {
        co_return;
      });
    }));
    CHECK((!nested && nested.error() == ClientError::transaction_state));

    auto cancelled = co_await weave::as_result(
      weave::timeout(20ms, weave::mysql::transaction(db, [](Connection &) -> weave::Task<void> {
        co_await weave::sleep_for(10s);
      })));
    CHECK((!cancelled && cancelled.error() == std::errc::timed_out));
    CHECK(log.back() == "ROLLBACK");
    CHECK(db.open());

    log.clear();
    co_await weave::mysql::transaction(
      db,
      [](Connection &) -> weave::Task<void> {
        co_return;
      },
      {.isolation = weave::mysql::Isolation::serializable, .read_only = true});
    CHECK(
      log ==
      std::vector<std::string>{
        "SET TRANSACTION ISOLATION LEVEL SERIALIZABLE",
        "START TRANSACTION READ ONLY",
        "COMMIT"});
    co_await db.disconnect();
  });
}

TEST_CASE("MySQL command timeouts fail with timed_out and close the session")
{
  run(
    [](weave::mysql::Connection &db, std::vector<std::string> &) -> weave::Task<void> {
      CHECK(co_await db.scalar<int>("SELECT one WHERE id = ?", 1) == 1);
      auto slow = co_await weave::as_result(db.execute("DO SLEEP(30)"));
      CHECK((!slow && slow.error() == std::errc::timed_out));
      CHECK_FALSE(db.open());
    },
    200ms);
}
