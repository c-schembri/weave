#include <weave>
#include <cstdlib>
#include <string>
#include <utility>

struct Shipment {
  weave::i64 id;
  std::string recipient;
};

// Only needed for aliases: shipment_id does not match the id member.
template <>
struct weave::db::RowTraits<Shipment> {
  static constexpr auto fields = std::tuple{
    weave::db::field("shipment_id", &Shipment::id),
    weave::db::field("recipient", &Shipment::recipient)};
};

static weave::Task<void> example(weave::pg::Options options)
{
  auto db = co_await weave::pg::connect(std::move(options));
  auto result = co_await db.advanced().execute_borrowed("SELECT 42::bigint AS shipment_id, 'Ada'::text AS recipient");

  for (const auto &row : result.rows) {
    // row.as<Shipment>() also uses the shared mapping.
    auto shipment = co_await weave::unwrap(weave::db::decode<Shipment>(row));

    WEAVE_LOG_INFO("Shipment {} for {}", shipment.id, shipment.recipient);
  }
  co_await db.disconnect();
}

int main(int argc, char **argv)
{
  if (argc > 2) {
    WEAVE_LOG_ERROR("Usage: postgres_shared_mapping [connection-string]");
    return EXIT_FAILURE;
  }

  auto options = weave::pg::Options::load(argc == 2 ? argv[1] : "");
  if (!options) {
    return weave::report_error(options);
  }

  return weave::run_main(example(std::move(*options)));
}
