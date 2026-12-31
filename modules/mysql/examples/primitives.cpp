#include <weave>
#include <cstdlib>
#include <optional>
#include <string_view>

static weave::Task<void> query()
{
  auto db = co_await weave::mysql::connect(std::getenv("MYSQL_URL"));
  auto result = co_await db.execute(
    "SELECT 42 AS id, 12.5e0 AS weight, TRUE AS delivered, 'Alex' AS recipient, NULL AS notes");

  for (const auto &row : result.rows) {
    auto id = co_await row["id"].unwrap_as<weave::i64>();
    auto weight = co_await row["weight"].unwrap_as<double>();
    auto delivered = co_await row["delivered"].unwrap_as<bool>();
    auto recipient = co_await row["recipient"].unwrap_as<std::string_view>();
    auto notes = co_await row["notes"].unwrap_as<std::optional<std::string_view>>();

    WEAVE_LOG_INFO("{}: {:.1f} kg, delivered={}", id, weight, delivered);
    WEAVE_LOG_INFO("Recipient: {}, notes present={}", recipient, notes.has_value());
  }

  co_await db.disconnect();
}

int main()
{
  return weave::run_main(query());
}
