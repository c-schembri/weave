#include <weave>
#include <array>
#include <cstdlib>

static weave::Task<void> query()
{
  auto db = co_await weave::mysql::connect(std::getenv("MYSQL_URL"));
  auto statement = co_await db.prepare("SELECT CAST(? AS SIGNED) AS id, CAST(? AS CHAR) AS recipient");
  const std::array<weave::mysql::ParameterView, 2> parameters{42, "Alex"};
  auto result = co_await statement.execute_borrowed(parameters);

  for (const auto &row : result.rows) {
    auto recipient = co_await row["recipient"].unwrap_as<std::string_view>();
    WEAVE_LOG_INFO("Recipient: {}", recipient);
  }

  co_await statement.close();
  co_await db.disconnect();
}

int main()
{
  return weave::run_main(query());
}
