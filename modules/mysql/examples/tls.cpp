#include <weave>
#include <cstdlib>

static weave::Task<void> query(weave::mysql::Options options)
{
  auto db = co_await weave::mysql::connect(std::move(options));
  auto result = co_await db.execute("SELECT 42 AS id");
  WEAVE_LOG_INFO("Rows over verified TLS: {}", result.rows.size());
  co_await db.disconnect();
}

int main(int argc, char **argv)
{
  if (argc != 2) {
    WEAVE_LOG_ERROR("Usage: mysql_tls <ca.pem>");
    return EXIT_FAILURE;
  }

  auto options = weave::mysql::Options::parse(std::getenv("MYSQL_URL"));
  if (!options) {
    return weave::report_error(options);
  }
  auto tls = weave::TlsContext::client({.ca_file = argv[1]});
  if (!tls) {
    return weave::report_error(tls);
  }
  options->tls = std::move(*tls);

  return weave::run_main(query(std::move(*options)));
}
