#include <weave/postgres.hpp>
#include <weave/port.hpp>
#include "wire.hpp"
#include <libpq-fe.h>
#include <atomic>
#include <clocale>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <source_location>
#include <thread>

namespace pg = weave::pg;
static unsigned checks = 0;

static void check(bool value, std::source_location location = std::source_location::current())
{
  ++checks;
  if (!value) {
    std::fprintf(stderr, "diagnostic check %u failed at %u\n", checks, location.line());
    std::exit(EXIT_FAILURE);
  }
}

struct Case {
  pg::Encoding encoding;
  bool fatal;
  std::string query;
  pg::Diagnostic diagnostic;
};

static std::vector<Case> cases(const char *path)
{
  std::ifstream stream(path, std::ios::binary | std::ios::ate);
  check(stream.good());
  auto size = stream.tellg();
  check(size >= 0 && size <= 1024 * 1024);
  std::vector<std::byte> bytes(static_cast<std::size_t>(size));
  stream.seekg(0);
  stream.read(reinterpret_cast<char *>(bytes.data()), size);
  check(stream.good());
  pg::detail::Reader reader{bytes};
  const auto count = reader.integer();
  check(count > 100 && count <= 2048);
  std::vector<Case> result;
  for (unsigned index = 0; index < count; ++index) {
    auto encoding = static_cast<pg::Encoding>(reader.integer(1));
    bool fatal = reader.integer(1) != 0;
    auto query = reader.string();
    auto body_size = reader.integer();
    auto diagnostic = pg::detail::diagnostic(reader.take(body_size));
    check(diagnostic.has_value());
    result.push_back({encoding, fatal, std::move(query), std::move(*diagnostic)});
  }
  check(reader.empty());
  return result;
}

static std::vector<std::string> native_format(const PGresult *result)
{
  const std::array verbosity{PQERRORS_TERSE, PQERRORS_DEFAULT, PQERRORS_VERBOSE, PQERRORS_SQLSTATE};
  const std::array context{PQSHOW_CONTEXT_NEVER, PQSHOW_CONTEXT_ERRORS, PQSHOW_CONTEXT_ALWAYS};
  std::vector<std::string> formatted;
  for (auto mode : verbosity) {
    for (auto visibility : context) {
      auto message = PQresultVerboseErrorMessage(result, mode, visibility);
      check(message != nullptr);
      formatted.emplace_back(message);
      PQfreemem(message);
    }
  }
  return formatted;
}

static void native_notice(void *state, const PGresult *result)
{
  *static_cast<std::vector<std::string> *>(state) = native_format(result);
}

int main(int argc, char **argv)
{
  check(argc == 4);
  check(std::setlocale(LC_ALL, "C") != nullptr);
  check(PQlibVersion() == std::atoi(argv[3]));
  auto samples = cases(argv[2]);
  auto port = weave::parse_port(argv[1]);
  check(port.has_value());
  pg::Options options;
  options.host = "127.0.0.1";
  options.port = *port;
  options.user = "probe";
  options.plaintext = true;
  pg::Diagnostic notice;
  auto database = pg::BlockingConnection::connect(std::move(options), [&](const pg::Diagnostic &value) noexcept {
    notice = value;
  });
  check(database.has_value());

  const std::array<const char *, 8>
    keys{"host", "port", "user", "dbname", "sslmode", "gssencmode", "connect_timeout", nullptr};
  const std::array<const char *, 8> values{"127.0.0.1", argv[1], "probe", "probe", "disable", "disable", "10", nullptr};
  std::unique_ptr<PGconn, decltype(&PQfinish)> connection{PQconnectdbParams(keys.data(), values.data(), 0), &PQfinish};
  check(connection && PQstatus(connection.get()) == CONNECTION_OK);
  std::vector<std::string> received_notice;
  PQsetNoticeReceiver(connection.get(), &native_notice, &received_notice);
  const std::array verbosity{
    pg::DiagnosticVerbosity::terse,
    pg::DiagnosticVerbosity::standard,
    pg::DiagnosticVerbosity::verbose,
    pg::DiagnosticVerbosity::sqlstate};
  const std::array visibility{
    pg::DiagnosticContext::never,
    pg::DiagnosticContext::errors,
    pg::DiagnosticContext::always};

  for (std::size_t index = 0; index < samples.size(); ++index) {
    const auto &sample = samples[index];
    auto result = database->query_outcomes(sample.query);
    check(result && result->size() == 1);
    auto error = sample.fatal ? (*result)[0].error : notice;
    check(error.fields == sample.diagnostic.fields);
    received_notice.clear();
    std::unique_ptr<PGresult, decltype(&PQclear)> native{PQexec(connection.get(), sample.query.c_str()), &PQclear};
    check(native && PQresultStatus(native.get()) == (sample.fatal ? PGRES_FATAL_ERROR : PGRES_COMMAND_OK));
    auto formatted = sample.fatal ? native_format(native.get()) : received_notice;
    check(formatted.size() == 12);
    unsigned offset = 0;
    for (auto mode : verbosity) {
      for (auto context : visibility) {
        auto message = error.format(
          {.verbosity = mode, .context = context, .encoding = sample.encoding, .query = sample.query});
        if (!message || *message != formatted[offset]) {
          std::fprintf(
            stderr,
            "case %zu, mode %u, context %u mismatch\n",
            index,
            static_cast<unsigned>(mode),
            static_cast<unsigned>(context));
          std::fprintf(
            stderr,
            "weave: %s\nnative: %s\n",
            message ? message->c_str() : "<format failure>",
            formatted[offset].c_str());
        }
        check(message && *message == formatted[offset]);
        ++offset;
      }
    }
    auto retained = error;
    auto copied = retained.format(
      {.verbosity = pg::DiagnosticVerbosity::verbose,
        .context = pg::DiagnosticContext::always,
        .encoding = sample.encoding,
        .query = sample.query});
    check(copied && *copied == formatted[8]);
  }
  std::printf("%u checks; %zu wire cases x 12 formats; native libpq %d\n", checks, samples.size(), PQlibVersion());
}
