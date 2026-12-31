#include "client.hpp"
#include <algorithm>

namespace live {

weave::Task<void> cluster(std::array<weave::u16, 3> ports, redis::Options options)
{
  redis::ClusterOptions policy{.connection = options};
  policy.seeds = {{"127.0.0.1", ports[0]}};
  auto db = co_await redis::Cluster::connect(policy);
  auto routes = db.topology();
  verify(routes, "native SHARDS topology");
  std::size_t coverage = 0;
  for (const auto &route : *routes) {
    coverage += route.last - route.first + 1;
  }
  verify(coverage == 16384, "native topology covers every slot");
  const std::string key = options.protocol == redis::Protocol::resp2 ? "weave:live:{migration-2}:key"
                                                                     : "weave:live:{migration-3}:key";
  const auto slot = redis::key_slot(key);
  weave::u16 owner = 0;
  for (const auto &route : *routes) {
    if (route.first <= slot && route.last >= slot) {
      owner = route.primary.port;
    }
  }
  auto source = std::find(ports.begin(), ports.end(), owner);
  verify(source != ports.end(), "secure topology uses advertised TLS ports");
  const auto index = static_cast<std::size_t>(source - ports.begin());
  const auto target_port = ports[(index + 1) % ports.size()];
  auto source_options = options;
  source_options.port = owner;
  auto target_options = options;
  target_options.port = target_port;
  auto old = co_await redis::connect(source_options);
  auto target = co_await redis::connect(target_options);
  auto source_id = co_await execute(old, "CLUSTER", "MYID");
  auto target_id = co_await execute(target, "CLUSTER", "MYID");
  verify(!source_id.text.empty() && !target_id.text.empty(), "native node identities");
  auto absent = co_await db.get(key);
  verify(!absent, "fresh migration key absent");
  const auto number = std::to_string(slot);
  co_await execute(target, "CLUSTER", "SETSLOT", number, "IMPORTING", source_id.text);
  co_await execute(old, "CLUSTER", "SETSLOT", number, "MIGRATING", target_id.text);
  auto ask = co_await weave::as_result(execute(old, "GET", key));
  auto diagnostic = old.last_failure();
  verify(!ask && diagnostic && *diagnostic && (*diagnostic)->code == "ASK", "native ASK during slot migration");
  co_await db.set(key, "via-ask");
  verify(co_await db.get(key) == "via-ask", "ASKING applies to one routed command");
  auto unchanged = db.topology();
  verify(unchanged, "owning topology after ASK");
  bool source_retained = false;
  for (const auto &route : *unchanged) {
    source_retained = source_retained || (route.first <= slot && route.last >= slot && route.primary.port == owner);
  }
  verify(source_retained, "ASK does not remap the slot");
  co_await execute(target, "CLUSTER", "SETSLOT", number, "NODE", target_id.text);
  co_await execute(old, "CLUSTER", "SETSLOT", number, "NODE", target_id.text);
  const auto third_port = ports[(index + 2) % ports.size()];
  auto third_options = options;
  third_options.port = third_port;
  auto third = co_await redis::connect(third_options);
  co_await execute(third, "CLUSTER", "SETSLOT", number, "NODE", target_id.text);
  auto moved = co_await weave::as_result(execute(old, "GET", key));
  diagnostic = old.last_failure();
  verify(!moved && diagnostic && *diagnostic && (*diagnostic)->code == "MOVED", "native MOVED after migration");
  verify(co_await db.get(key) == "via-ask", "MOVED updates and routes a later request");
  co_await db.set(key, "via-moved");
  verify(co_await db.get(key) == "via-moved", "new primary owns the key");
  redis::Command cross{"MGET", "{one}:key", "{two}:key"};
  std::vector<std::size_t> indexes{1, 2};
  auto rejected = co_await weave::as_result(db.execute(std::move(cross), std::move(indexes)));
  verify(!rejected && rejected.error() == redis::ClientError::cross_slot, "cross-slot operation rejected");
  co_await db.refresh();
  verify(co_await db.get(key) == "via-moved", "explicit native topology refresh");
  co_await db.disconnect();
  co_await old.disconnect();
  co_await target.disconnect();
  co_await third.disconnect();
}

void blocking_cluster(redis::ClusterOptions options)
{
  auto db = redis::BlockingCluster::connect(std::move(options));
  verify(db, "blocking Cluster connect");
  verify(db->set("weave:live:{blocking}:key", "value"), "blocking routed SET");
  auto value = db->get("weave:live:{blocking}:key");
  verify(value && *value == "value", "blocking routed GET");
  verify(db->refresh(), "blocking Cluster refresh");
  verify(db->disconnect(), "blocking Cluster disconnect");
}

} // namespace live
