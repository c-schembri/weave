#include <weave/main.hpp>
#include <weave/postgres.hpp>
#include <weave/log.hpp>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <utility>

namespace pg = weave::pg;

static weave::Task<void> example(pg::Options options)
{
  auto db = co_await pg::connect(std::move(options));
  const std::array formats{pg::Format::text, pg::Format::binary};

  for (auto format : formats) {
    auto result = co_await db.execute_borrowed(
      "SELECT 42::bigint AS id, 3::integer AS quantity, "
      "1.25::double precision AS weight, true AS delivered, "
      "'Ada'::text AS recipient, NULL::text AS notes",
      {},
      format);

    // Resolve once, then reuse the handle without column-name searches.
    auto weight_column = co_await weave::unwrap(result.column("weight"));

    for (const auto &row : result.rows) {
      auto id = co_await weave::unwrap(row[0].as<weave::i64>());
      auto weight = co_await weave::unwrap(row[weight_column].floating());
      auto delivered = co_await weave::unwrap(row["delivered"].boolean());
      auto recipient = co_await weave::unwrap(row.get<std::string>("recipient"));
      auto notes = co_await weave::unwrap(row["notes"].optional<std::string_view>());

      // Each reader has its own position. Both sequential styles work together.
      auto fields = row.reader();
      co_await weave::unwrap(fields.skip(1));
      auto quantity = co_await weave::unwrap(fields.next<int>());
      co_await weave::unwrap(fields.next().as<double>());

      std::printf(
        "%s: shipment %lld, %d packages, %.2f kg, delivered=%s, recipient=%s, notes=%s\n",
        format == pg::Format::text ? "text" : "binary",
        static_cast<long long>(id),
        quantity,
        weight,
        delivered ? "true" : "false",
        recipient.c_str(),
        notes ? "present" : "NULL");
    }
  }

  co_await db.disconnect();
}

int main(int argc, char **argv)
{
  if (argc > 2) {
    WEAVE_LOG_ERROR("Usage: postgres_primitives [connection-string]");
    return EXIT_FAILURE;
  }

  auto options = pg::Options::load(argc == 2 ? argv[1] : "");
  if (!options) {
    return weave::report_error(options.error());
  }

  return weave::run_main(example(std::move(*options)));
}
