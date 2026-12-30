#include "client.hpp"

namespace live {

static bool eviction_error(weave::Error error)
{
  return error == std::errc::connection_reset || error == std::errc::connection_aborted ||
    error == std::errc::broken_pipe || error == weave::TlsError::truncated;
}

weave::Task<void> sentinel(std::array<weave::u16, 3> ports, redis::Options source, redis::Options data)
{
  source.port = ports[0];
  redis::SentinelOptions policy{
    .service = "shipping",
    .sentinel = source,
    .connection = data,
    .discovery_timeout = 10000ms,
    .max_sentinels = 4,
    .discover_sentinels = true};
  policy.sentinels.clear();
  for (auto port : ports) {
    policy.sentinels.push_back({"127.0.0.1", port});
  }
  auto db = co_await redis::Sentinel::connect(policy);
  auto first = db.primary();
  verify(first && *first, "Sentinel exposes verified primary history");
  const auto original_port = (*first)->port;
  auto peers = db.sentinels();
  verify(peers && peers->size() == 3, "native peer metadata with separate Sentinel credentials");
  co_await db.set("weave:live:sentinel:key", "replicated-original");
  redis::Command wait{"WAIT", "1", "10000"};
  auto replicated = co_await db.execute(std::move(wait));
  verify(replicated.kind == redis::ValueKind::integer && replicated.integer == 1, "replica caught up before failover");
  auto admin = co_await redis::connect(source);
  co_await execute(admin, "SENTINEL", "FAILOVER", "shipping");
  std::optional<redis::Server> promoted;
  for (std::size_t attempt = 0; attempt < 200; ++attempt) {
    auto address = co_await execute(admin, "SENTINEL", "GET-MASTER-ADDR-BY-NAME", "shipping");
    verify(address.kind == redis::ValueKind::array && address.elements.size() == 2, "native Sentinel address shape");
    auto port = weave::parse_port(address.elements[1].text);
    if (port && *port != original_port) {
      promoted = redis::Server{address.elements[0].text, *port};
      break;
    }
    co_await weave::sleep_for(50ms);
  }
  verify(promoted, "Sentinel publishes the promoted replica");
  auto old_options = data;
  old_options.port = original_port;
  std::optional<redis::Connection> old;
  bool replica = false;
  // Healthy old-primary repair follows Sentinel's normal ten-second INFO cadence.
  for (std::size_t attempt = 0; attempt < 400; ++attempt) {
    if (!old) {
      old.emplace(co_await redis::connect(old_options));
    }
    auto role = co_await weave::as_result(execute(*old, "ROLE"));
    if (!role) {
      // Sentinel's reconfiguration transaction explicitly kills existing normal/pubsub clients.
      verify(!old->open() && eviction_error(role.error()), "read-only role probe observed native client eviction");
      old.reset();
      continue;
    }
    if (role->kind == redis::ValueKind::array && !role->elements.empty() && role->elements[0].text == "slave") {
      replica = true;
      break;
    }
    co_await weave::sleep_for(50ms);
  }
  verify(replica, "old primary became a replica");
  auto failed = co_await weave::as_result(db.set("weave:live:sentinel:key", "must-not-replay"));
  auto diagnostic = db.last_failure();
  verify(!failed, "failed application write is returned, not replayed");
  const bool readonly = failed.error() == redis::ClientError::server_error && diagnostic && *diagnostic &&
    (*diagnostic)->code == "READONLY";
  const bool evicted = eviction_error(failed.error());
  verify(readonly || evicted, "failover reports READONLY or native client eviction, not a hidden retry");
  auto target_options = data;
  target_options.host = promoted->host;
  target_options.port = promoted->port;
  auto target = co_await redis::connect(target_options);
  verify(co_await target.get("weave:live:sentinel:key") == "replicated-original", "new primary did not see replay");
  co_await db.set("weave:live:sentinel:key", "explicit-next-call");
  verify(co_await db.get("weave:live:sentinel:key") == "explicit-next-call", "later explicit call rediscovers");
  auto current = db.primary();
  verify(current && *current && **current == *promoted, "new verified primary snapshot");
  co_await db.refresh();
  co_await db.ping();
  co_await db.disconnect();
  co_await target.disconnect();
  co_await old->disconnect();
  co_await admin.disconnect();
}

void blocking_sentinel(redis::SentinelOptions options)
{
  auto db = redis::BlockingSentinel::connect(std::move(options));
  verify(db, "blocking Sentinel connect");
  auto value = db->get("weave:live:sentinel:key");
  verify(value && *value == "explicit-next-call", "blocking Sentinel discovered promoted primary");
  verify(db->refresh(), "blocking Sentinel refresh");
  verify(db->disconnect(), "blocking Sentinel disconnect");
}

} // namespace live
