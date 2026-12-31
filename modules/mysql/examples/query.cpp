#include <weave>
#include <cstdlib>
#include <string>

struct Shipment {
  weave::i64 id;
  std::string recipient;
};

static weave::Task<void> example()
{
  auto db = co_await weave::mysql::connect(std::getenv("MYSQL_URL"));
  auto shipments = co_await db.query_all<Shipment>("SELECT 42 AS id, 'Ada' AS recipient");

  for (const auto &shipment : shipments) {
    WEAVE_LOG_INFO("Shipment {} for {}", shipment.id, shipment.recipient);
  }

  co_await db.disconnect();
}

int main()
{
  return weave::run_main(example());
}
