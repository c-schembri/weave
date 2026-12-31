#include <weave>
#include <cstdlib>

int main()
{
  auto db = weave::mysql::BlockingConnection::connect(std::getenv("MYSQL_URL"));
  if (!db) {
    return weave::report_error(db);
  }

  auto result = db->execute("SELECT 42 AS id");
  if (!result) {
    return weave::report_error(result);
  }

  for (const auto &row : result->rows) {
    auto id = row["id"].as<int>();
    if (!id) {
      return weave::report_error(id);
    }
    WEAVE_LOG_INFO("ID: {}", *id);
  }

  if (auto closed = db->disconnect(); !closed) {
    return weave::report_error(closed);
  }
}
