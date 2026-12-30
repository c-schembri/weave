#include <weave/redis.hpp>
#include <weave/log.hpp>
#include <weave/port.hpp>
#include <cstdlib>
#include <string_view>

int main(int argc, char **argv)
{
  auto port = weave::parse_port(argc >= 2 ? argv[1] : "6379");
  const bool plaintext = argc == 3 && std::string_view{argv[2]} == "--plaintext";
  if (!port || argc > 3 || (argc == 3 && !plaintext)) {
    WEAVE_LOG_ERROR("Usage: redis_batch [port] [--plaintext]");
    return EXIT_FAILURE;
  }

  weave::redis::Options options{.port = *port, .plaintext = plaintext, .protocol = weave::redis::Protocol::resp3};
  options.password = std::getenv("REDIS_PASSWORD");
  if (const auto *user = std::getenv("REDIS_USER")) {
    options.user = user;
  }

  auto db = weave::redis::BlockingConnection::connect(std::move(options));
  if (!db) {
    return weave::report_error(db.error());
  }
  if (auto initialized = db->set("weave:example:counter", "0"); !initialized) {
    return weave::report_error(initialized.error());
  }

  auto replies = db->pipeline({{"INCR", "weave:example:counter"}, {"GET", "weave:example:counter"}});
  if (!replies) {
    return weave::report_error(replies.error());
  }
  for (const auto &reply : *replies) {
    if (reply.kind == weave::redis::ValueKind::error || reply.kind == weave::redis::ValueKind::bulk_error) {
      WEAVE_LOG_ERROR("Redis: %s", reply.text.c_str());
      return EXIT_FAILURE;
    }
  }

  auto committed = db->transaction({{"INCR", "weave:example:counter"}, {"GET", "weave:example:counter"}});
  if (!committed) {
    return weave::report_error(committed.error());
  }
  if (committed->kind != weave::redis::ValueKind::array) {
    return weave::report_error(std::make_error_code(std::errc::operation_canceled));
  }
  for (const auto &reply : committed->elements) {
    if (reply.kind == weave::redis::ValueKind::error || reply.kind == weave::redis::ValueKind::bulk_error) {
      WEAVE_LOG_ERROR("Redis transaction command: %s", reply.text.c_str());
      return EXIT_FAILURE;
    }
  }

  WEAVE_LOG_INFO("Pipeline: %zu replies; transaction: %zu replies", replies->size(), committed->elements.size());
  if (auto closed = db->disconnect(); !closed) {
    return weave::report_error(closed.error());
  }
}
