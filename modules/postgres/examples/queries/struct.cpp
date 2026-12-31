#include <weave>
#include <array>
#include <cstdlib>
#include <optional>
#include <string>

namespace pg = weave::pg;

struct Shipment {
  weave::i64 id;
  double weight;
  bool delivered;
  std::string recipient;
  std::optional<std::string> notes;
};

static weave::Task<void> example(pg::Options options)
{
  auto db = co_await pg::connect(std::move(options));
  const std::array formats{pg::Format::text, pg::Format::binary};

  for (auto format : formats) {
    auto result = co_await db.advanced().execute_borrowed(
      "SELECT 'Ada'::text AS recipient, true AS delivered, "
      "42::bigint AS id, NULL::text AS notes, 1.25::double precision AS weight",
      {},
      format);

    // Bind once for repeated rows; row.as<Shipment>() also works directly.
    auto decoder = co_await weave::unwrap(result.decoder<Shipment>());

    for (const auto &row : result.rows) {
      auto shipment = co_await weave::unwrap(decoder.decode(row));

      WEAVE_LOG_INFO(
        "{}: shipment {}, {:.2f} kg, delivered={}, recipient={}, notes={}",
        format == pg::Format::text ? "text" : "binary",
        shipment.id,
        shipment.weight,
        shipment.delivered,
        shipment.recipient,
        shipment.notes ? shipment.notes->c_str() : "NULL");
    }
  }

  co_await db.disconnect();
}

int main(int argc, char **argv)
{
  if (argc > 2) {
    WEAVE_LOG_ERROR("Usage: postgres_struct [connection-string]");
    return EXIT_FAILURE;
  }

  auto options = pg::Options::load(argc == 2 ? argv[1] : "");
  if (!options) {
    return weave::report_error(options);
  }

  return weave::run_main(example(std::move(*options)));
}
