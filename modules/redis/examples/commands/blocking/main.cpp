#include <weave>
#include <cstdlib>

int main()
{
  auto db = weave::redis::BlockingConnection::connect(std::getenv("REDIS_URL"));
  if (!db) {
    return weave::report_error(db);
  }
  if (auto initialized = db->set("weave:example:counter", "0"); !initialized) {
    return weave::report_error(initialized);
  }

  auto replies = db->pipeline({{"INCR", "weave:example:counter"}, {"GET", "weave:example:counter"}});
  if (!replies) {
    return weave::report_error(replies);
  }
  for (const auto &reply : *replies) {
    if (reply.kind == weave::redis::ValueKind::error || reply.kind == weave::redis::ValueKind::bulk_error) {
      WEAVE_LOG_ERROR("Redis: {}", reply.text);
      return EXIT_FAILURE;
    }
  }

  auto committed = db->transaction({{"INCR", "weave:example:counter"}, {"GET", "weave:example:counter"}});
  if (!committed) {
    return weave::report_error(committed);
  }
  if (committed->kind != weave::redis::ValueKind::array) {
    return weave::report_error(std::make_error_code(std::errc::operation_canceled));
  }
  for (const auto &reply : committed->elements) {
    if (reply.kind == weave::redis::ValueKind::error || reply.kind == weave::redis::ValueKind::bulk_error) {
      WEAVE_LOG_ERROR("Redis transaction command: {}", reply.text);
      return EXIT_FAILURE;
    }
  }

  WEAVE_LOG_INFO("Pipeline: {} replies; transaction: {} replies", replies->size(), committed->elements.size());
  if (auto closed = db->disconnect(); !closed) {
    return weave::report_error(closed);
  }
}
