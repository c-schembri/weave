#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "peer.hpp"
#include "memory_stream.hpp"
#include "tls_certificates.hpp"
#include "../src/reader.hpp"
#include "../src/cluster_wire.hpp"
#include <weave/timer.hpp>
#include "scenarios.hpp"
#include <future>
#include <thread>

using weave::redis::ClientError;
using weave::redis::Protocol;
using weave::redis::Server;

static std::string bulk(std::string_view text)
{
  return "$" + std::to_string(text.size()) + "\r\n" + std::string{text} + "\r\n";
}

static std::string integer(weave::i64 value)
{
  return ":" + std::to_string(value) + "\r\n";
}

static std::string array(std::vector<std::string> values)
{
  std::string wire = "*" + std::to_string(values.size()) + "\r\n";
  for (const auto &value : values) {
    wire += value;
  }
  return wire;
}

static std::string map(Protocol protocol, std::vector<std::string> pairs)
{
  auto wire = array(pairs);
  if (protocol == Protocol::resp3) {
    wire = "%" + std::to_string(pairs.size() / 2) + "\r\n";
    for (const auto &pair : pairs) {
      wire += pair;
    }
  }
  return wire;
}

static std::string shard(Protocol protocol, weave::u16 first, weave::u16 last, weave::u16 port, bool tls = false)
{
  const auto node = map(
    protocol,
    {bulk("role"),
      bulk("master"),
      bulk("health"),
      bulk("online"),
      bulk("endpoint"),
      bulk(""),
      bulk("port"),
      integer(tls ? 1 : port),
      bulk("tls-port"),
      integer(tls ? port : 0),
      bulk("future-metadata"),
      array({bulk("ignored")})});
  const auto replica = map(protocol, {bulk("role"), bulk("replica"), bulk("endpoint"), bulk("?")});
  return map(protocol, {bulk("slots"), array({integer(first), integer(last)}), bulk("nodes"), array({node, replica})});
}

static std::string key(bool high)
{
  for (std::size_t index = 0;; ++index) {
    auto candidate = "key" + std::to_string(index);
    if ((weave::redis::key_slot(candidate) >= 8192) == high) {
      return candidate;
    }
  }
}

template <class S>
static weave::Task<void> hello(Peer<S> &peer, Protocol protocol, bool auth)
{
  if (auth) {
    co_await peer.expect({"AUTH", "app", "secret"});
    co_await peer.send("+OK\r\n");
  }
  if (protocol == Protocol::resp3) {
    co_await peer.expect({"HELLO", "3"});
    co_await peer.send("%1\r\n+proto\r\n:3\r\n");
  }
}

static weave::Task<void> routing(
  Protocol protocol,
  const weave::TlsContext *server_tls = nullptr,
  const weave::TlsContext *client_tls = nullptr)
{
  auto a = co_await weave::tcp::listen("127.0.0.1", 0);
  auto b = co_await weave::tcp::listen("127.0.0.1", 0);
  auto c = co_await weave::tcp::listen("127.0.0.1", 0);
  const auto low = key(false);
  const auto high = key(true);
  const auto slot = std::to_string(weave::redis::key_slot(low));
  const auto one = "{" + low + "}:one";
  const auto two = "{" + low + "}:two";
  const std::string binary{"a\0b", 3};

  auto serve_a = [&](auto &stream) -> weave::Task<void> {
    Peer peer{stream};
    co_await hello(peer, protocol, client_tls != nullptr);
    co_await peer.expect({"CLUSTER", "SHARDS"});
    co_await peer.send(
      array(
        {shard(protocol, 0, 8191, a.local_port(), client_tls != nullptr),
          shard(protocol, 8192, 16383, b.local_port(), client_tls != nullptr)}),
      true);
    co_await peer.expect({"SET", low, binary});
    co_await peer.send("+OK\r\n");

    co_await peer.expect({"GET", low});
    co_await peer.send(bulk(""));

    co_await peer.expect({"MGET", one, two});
    co_await peer.send(array({bulk(""), protocol == Protocol::resp3 ? "_\r\n" : "$-1\r\n"}));

    co_await peer.expect({"GET", low});
    co_await peer.send("-MOVED " + slot + " :" + std::to_string(b.local_port()) + "\r\n");
    co_await peer.eof();
  };

  auto serve_b = [&](auto &stream) -> weave::Task<void> {
    Peer peer{stream};
    co_await hello(peer, protocol, client_tls != nullptr);
    co_await peer.expect({"GET", high});
    co_await peer.send(bulk(binary));

    co_await peer.expect({"GET", low});
    co_await peer.send(bulk("moved"));

    co_await peer.expect({"GET", low});
    co_await peer.send("-ASK " + slot + " 127.0.0.1:" + std::to_string(c.local_port()) + "\r\n");

    co_await peer.expect({"GET", low});
    co_await peer.send(bulk("still-b"));
    std::vector<std::string> after_ask{"SET", low, "after-ask"};
    co_await peer.expect(std::move(after_ask));
    co_await peer.send("+OK\r\n");

    co_await peer.expect({"CLUSTER", "SHARDS"});
    co_await peer.send(array({shard(protocol, 0, 16383, c.local_port(), client_tls != nullptr)}));
    co_await peer.eof();
  };

  auto serve_c = [&](auto &stream) -> weave::Task<void> {
    Peer peer{stream};
    co_await hello(peer, protocol, client_tls != nullptr);
    co_await peer.expect({"ASKING"});
    co_await peer.send("+OK\r\n");

    co_await peer.expect({"GET", low});
    co_await peer.send(bulk("asked"));

    co_await peer.expect({"GET", high});
    co_await peer.send(bulk("refreshed"));

    co_await peer.expect({"PING"});
    co_await peer.send("+PONG\r\n");

    co_await peer.expect({"GET", "wrongtype"});
    co_await peer.send("-WRONGTYPE fixture\r\n");

    co_await peer.expect({"PING"});
    co_await peer.send("+PONG\r\n");
    co_await peer.eof();
  };

  auto server = [&](weave::TcpListener &listener, auto &body) -> weave::Task<void> {
    auto socket = co_await listener.accept();
    if (server_tls) {
      auto stream = co_await weave::tls::server(std::move(socket), *server_tls);
      co_await body(stream);
    } else {
      co_await body(socket);
    }
  };

  auto client = [&]() -> weave::Task<void> {
    weave::redis::ClusterOptions options{.seeds = {{"127.0.0.1", a.local_port()}}};
    options.connection.plaintext = !client_tls;
    options.connection.protocol = protocol;
    if (client_tls) {
      options.connection.tls = *client_tls;
      options.connection.user = "app";
      options.connection.password = "secret";
    }

    auto cluster = co_await weave::redis::Cluster::connect(std::move(options));
    auto before = cluster.topology();
    REQUIRE((before && before->size() == 2));
    co_await cluster.set(low, binary);
    CHECK(co_await cluster.get(low) == "");
    CHECK(co_await cluster.get(high) == binary);

    auto cross_slot = co_await weave::as_result(cluster.execute({"MGET", low, high}, {1, 2}));
    CHECK_FALSE(cross_slot);
    if (!cross_slot) {
      CHECK(cross_slot.error() == ClientError::cross_slot);
    }

    auto values = co_await cluster.execute({"MGET", one, two}, {1, 2});
    CHECK(values.kind == weave::redis::ValueKind::array);
    CHECK(values.elements.size() == 2);
    CHECK(co_await cluster.get(low) == "moved");
    auto moved = cluster.topology();
    REQUIRE(moved);
    if (moved) {
      bool found = false;
      for (const auto &range : *moved) {
        if (range.first <= weave::redis::key_slot(low) && range.last >= weave::redis::key_slot(low)) {
          found = true;
          CHECK(range.primary.port == b.local_port());
        }
      }
      CHECK(found);
    }
    CHECK(co_await cluster.get(low) == "asked");
    CHECK(co_await cluster.get(low) == "still-b");
    co_await cluster.set(low, "after-ask");
    co_await cluster.refresh();
    auto refreshed = cluster.topology();
    REQUIRE((refreshed && refreshed->size() == 1));
    if (refreshed && refreshed->size() == 1) {
      CHECK(refreshed->front().primary.port == c.local_port());
    }
    CHECK(co_await cluster.get(high) == "refreshed");
    CHECK((co_await cluster.execute({"PING"}, {})).text == "PONG");

    auto error = co_await weave::as_result(cluster.get("wrongtype"));
    CHECK_FALSE(error);
    if (!error) {
      CHECK(error.error() == ClientError::server_error);
    }
    auto diagnostic = cluster.last_failure();
    REQUIRE((diagnostic && *diagnostic));
    if (diagnostic && *diagnostic) {
      CHECK((*diagnostic)->code == "WRONGTYPE");
    }
    CHECK((co_await cluster.execute({"PING"}, {})).text == "PONG");
    co_await cluster.disconnect();
    CHECK_FALSE(cluster.open());
  };

  co_await weave::when_all(server(a, serve_a), server(b, serve_b), server(c, serve_c), client());
}

TEST_CASE("Redis Cluster discovers primary slots and routes binary commands through MOVED, ASK and explicit refresh")
{
  run(routing(Protocol::resp2));
  run(routing(Protocol::resp3));
  fixture::Certificates certificates;
  auto server = weave::TlsContext::server(
    {.certificate_file = certificates.leaf, .private_key_file = certificates.private_key});
  auto client = weave::TlsContext::client({.ca_file = certificates.ca});
  REQUIRE((server && client));
  if (server && client) {
    run(routing(Protocol::resp2, &*server, &*client));
    run(routing(Protocol::resp3, &*server, &*client));
  }
}

static weave::Result<weave::redis::Value> decode(weave::Context &ctx, std::string_view wire)
{
  weave::redis::Options options{.protocol = Protocol::resp3};
  MemoryStream stream{std::as_bytes(std::span{wire}), 3};
  weave::redis::detail::Reader reader{stream, options};
  reader.reset_budget();
  return ctx.run(reader.next());
}

TEST_CASE("Redis Cluster slot hashing preserves native hash-tag edge cases and binary input")
{
  using weave::redis::key_slot;
  CHECK(key_slot("123456789") == (0x31c3 & 16383));
  CHECK(key_slot("") == 0);
  CHECK(key_slot("{user1000}.following") == key_slot("user1000"));
  CHECK(key_slot("foo{{bar}}zap") == key_slot("{bar"));
  CHECK(key_slot("foo{bar}{zap}") == key_slot("bar"));
  CHECK(key_slot("{}later{tag}") != key_slot("tag"));
  CHECK(key_slot(std::string_view{"{a\0b}:x", 7}) == key_slot(std::string_view{"a\0b", 3}));
  weave::redis::detail::RouteTable table;
  for (weave::u16 slot = 0; slot < 16384; ++slot) {
    CHECK(table.assign(slot, {"node-a", 6379}, 2));
  }
  CHECK(table.assign(1, {"node-b", 6379}, 2));
  CHECK(table.assign(1, {"node-c", 6379}, 2));
  CHECK(table.routes.size() == 2);
  CHECK(table.find(1)->host == "node-c");
  CHECK(table.find(0)->host == "node-a");
}

TEST_CASE("Redis Cluster discovery validates duplicate maps, slot overlaps, endpoint bounds and TLS-only ports")
{
  auto ctx = weave::Context::create();
  REQUIRE(ctx);
  if (!ctx) {
    return;
  }
  const Server source{"source.example", 6379};
  auto modern = decode(*ctx, array({shard(Protocol::resp3, 0, 16383, 6380, true)}));
  REQUIRE(modern);
  if (!modern) {
    return;
  }
  auto table = weave::redis::detail::cluster_shards(*modern, source, 2, false);
  REQUIRE(table);
  if (table) {
    CHECK(table->find(0)->host == source.host);
    CHECK(table->find(0)->port == 6380);
  }
  auto overlap = decode(
    *ctx,
    array({shard(Protocol::resp2, 0, 8192, 6379), shard(Protocol::resp2, 8192, 16383, 6380)}));
  REQUIRE(overlap);
  if (overlap) {
    CHECK_FALSE(weave::redis::detail::cluster_shards(*overlap, source, 2, true));
  }
  auto legacy = decode(*ctx, array({array({integer(0), integer(16383), array({"_\r\n", integer(6380), bulk("id")})})}));
  REQUIRE(legacy);
  if (legacy) {
    auto result = weave::redis::detail::cluster_slots(*legacy, source, 1);
    REQUIRE(result);
    if (result) {
      CHECK(result->find(16383)->host == source.host);
    }
    legacy->elements[0].elements[2].elements[0] = {.kind = weave::redis::ValueKind::bulk_string, .text = "?"};
    CHECK_FALSE(weave::redis::detail::cluster_slots(*legacy, source, 1));
  }
  const auto duplicate = map(
    Protocol::resp3,
    {bulk("slots"), array({integer(0), integer(1)}), bulk("slots"), array({}), bulk("nodes"), array({})});
  auto malformed = decode(*ctx, array({duplicate}));
  REQUIRE(malformed);
  if (malformed) {
    CHECK_FALSE(weave::redis::detail::cluster_shards(*malformed, source, 2, true));
  }
  auto too_many = decode(
    *ctx,
    array({shard(Protocol::resp3, 0, 8191, 6379), shard(Protocol::resp3, 8192, 16383, 6380)}));
  REQUIRE(too_many);
  if (too_many) {
    auto result = weave::redis::detail::cluster_shards(*too_many, source, 1, true);
    CHECK_FALSE(result);
    if (!result) {
      CHECK(result.error() == ClientError::resource_limit);
    }
  }
}

TEST_CASE("Redis Cluster parses exact redirection slots and IPv4, IPv6 or inherited endpoints")
{
  const Server source{"source.example", 6379};
  const std::array<std::string, 4> endpoints{"127.0.0.1:6380", "[::1]:6380", "::1:6380", ":6380"};
  for (const auto &endpoint : endpoints) {
    auto moved = weave::redis::detail::cluster_redirection({"MOVED", "MOVED 42 " + endpoint}, source);
    REQUIRE(moved);
    if (moved) {
      CHECK(moved->slot == 42);
      CHECK(moved->server.port == 6380);
    }
  }
  const std::array<std::string, 10> malformed{
    "MOVED -1 host:6379",
    "MOVED +1 host:6379",
    "MOVED 16384 host:6379",
    "MOVED 1 host:0",
    "MOVED 1 host:65536",
    "MOVED 1 host:6379 extra",
    "MOVED 1 ?:6379",
    "MOVED 1 [::1:6379",
    "MOVED 1 /path:6379",
    "MOVED  1 host:6379"};
  for (const auto &message : malformed) {
    CHECK_FALSE(weave::redis::detail::cluster_redirection({"MOVED", message}, source));
  }
}

static weave::Task<void> legacy_and_preflight(std::string unsupported)
{
  auto listener = co_await weave::tcp::listen("127.0.0.1", 0);

  auto server = [&]() -> weave::Task<void> {
    auto socket = co_await listener.accept();
    Peer peer{socket};
    co_await peer.expect({"CLUSTER", "SHARDS"});
    co_await peer.send(unsupported);

    co_await peer.expect({"CLUSTER", "SLOTS"});
    co_await peer.send(array({array({integer(0), integer(16383), array({bulk(""), integer(listener.local_port())})})}));

    co_await peer.expect({"GET", "original"});
    co_await peer.send("$-1\r\n");

    co_await peer.expect({"PING"});
    co_await peer.send("+PONG\r\n");
    co_await peer.eof();
  };

  auto client = [&]() -> weave::Task<void> {
    weave::redis::ClusterOptions options{.seeds = {{"127.0.0.1", listener.local_port()}}};
    options.connection.plaintext = true;
    auto cluster = co_await weave::redis::Cluster::connect(options);
    const std::vector<weave::redis::Command> blocked{
      {"AUTH", "secret"},
      {"HELLO", "3"},
      {"SUBSCRIBE", "a"},
      {"SELECT", "1"},
      {"MULTI"},
      {"EXEC"},
      {"WATCH", "a"},
      {"DISCARD"},
      {"ASKING"},
      {"READONLY"},
      {"RESET"}};
    for (const auto &command : blocked) {
      auto result = co_await weave::as_result(cluster.execute(command, {}));
      CHECK_FALSE(result);
      if (!result) {
        CHECK(result.error() == ClientError::unsupported);
      }
    }
    const std::vector<std::vector<std::size_t>> indexes{{0}, {2}, {999}};
    for (const auto &keys : indexes) {
      auto result = co_await weave::as_result(cluster.execute({"GET", "a"}, keys));
      CHECK_FALSE(result);
      if (!result) {
        CHECK(result.error() == ClientError::invalid_command);
      }
    }

    auto oversized = co_await weave::as_result(
      cluster.set("a", std::string(options.connection.max_request_bytes, 'x')));
    CHECK_FALSE(oversized);
    if (!oversized) {
      CHECK(oversized.error() == ClientError::resource_limit);
    }
    weave::redis::Command input{"GET", "original"};
    auto deferred = cluster.execute(input, {1});
    input[1] = "mutated";
    CHECK((co_await std::move(deferred)).kind == weave::redis::ValueKind::null_bulk);
    CHECK((co_await cluster.execute({"PING"}, {})).text == "PONG");
    auto closed = cluster.get("deferred");
    CHECK(cluster.close());

    auto result = co_await weave::as_result(std::move(closed));
    CHECK_FALSE(result);
    if (!result) {
      CHECK(result.error() == ClientError::closed);
    }
  };

  co_await weave::when_all(server(), client());
}

TEST_CASE("Redis Cluster falls back only for known unsupported SHARDS replies and preflights without network writes")
{
  run(legacy_and_preflight("-ERR Unknown subcommand or wrong number of arguments for 'SHARDS'. Try CLUSTER HELP.\r\n"));
  run(legacy_and_preflight("-ERR unknown subcommand 'SHARDS'. Try CLUSTER HELP.\r\n"));
  run(legacy_and_preflight("-ERR Wrong CLUSTER subcommand or number of arguments\r\n"));
}

static weave::Task<void> lost_write()
{
  auto listener = co_await weave::tcp::listen("127.0.0.1", 0);

  auto server = [&]() -> weave::Task<void> {
    {
      auto socket = co_await listener.accept();
      Peer peer{socket};
      co_await peer.expect({"CLUSTER", "SHARDS"});
      co_await peer.send(array({shard(Protocol::resp2, 0, 16383, listener.local_port())}));

      co_await peer.expect({"SET", "key", "uncertain"});
      CHECK(socket.close());
    }

    auto socket = co_await listener.accept();
    Peer peer{socket};
    co_await peer.expect({"SET", "key", "explicit-next-call"});
    co_await peer.send("+OK\r\n");
    const std::array errors{"TRYAGAIN", "CLUSTERDOWN", "READONLY"};
    for (auto error : errors) {
      co_await peer.expect({"SET", "key", "not-retried"});
      co_await peer.send("-" + std::string{error} + " fixture\r\n");
    }
    co_await peer.eof();
  };

  auto client = [&]() -> weave::Task<void> {
    weave::redis::ClusterOptions options{.seeds = {{"127.0.0.1", listener.local_port()}}};
    options.connection.plaintext = true;
    auto cluster = co_await weave::redis::Cluster::connect(options);
    auto result = co_await weave::as_result(cluster.set("key", "uncertain"));
    CHECK_FALSE(result);
    co_await cluster.set("key", "explicit-next-call");
    const std::array errors{"TRYAGAIN", "CLUSTERDOWN", "READONLY"};
    for (auto error : errors) {
      auto failed = co_await weave::as_result(cluster.set("key", "not-retried"));
      CHECK_FALSE(failed);
      if (!failed) {
        CHECK(failed.error() == ClientError::server_error);
      }
      auto diagnostic = cluster.last_failure();
      REQUIRE((diagnostic && *diagnostic));
      if (diagnostic && *diagnostic) {
        CHECK((*diagnostic)->code == error);
      }
    }
    co_await cluster.disconnect();
  };

  co_await weave::when_all(server(), client());
}

TEST_CASE("Redis Cluster never retries an uncertain mutation or generic availability server errors")
{
  run(lost_write());
}

static weave::Task<void> redirects(std::string reply, ClientError expected, std::size_t hops = 8)
{
  auto listener = co_await weave::tcp::listen("127.0.0.1", 0);

  auto server = [&]() -> weave::Task<void> {
    auto socket = co_await listener.accept();
    Peer peer{socket};
    co_await peer.expect({"CLUSTER", "SHARDS"});
    co_await peer.send(array({shard(Protocol::resp2, 0, 16383, listener.local_port())}));
    const auto generated = "-MOVED " + std::to_string(weave::redis::key_slot("key")) + " :" +
      std::to_string(listener.local_port()) + "\r\n";
    for (std::size_t index = 0; index <= hops; ++index) {
      co_await peer.expect({"GET", "key"});
      co_await peer.send(reply.empty() ? generated : reply);
      if (expected == ClientError::protocol) {
        break;
      }
    }
    co_await peer.eof();
  };

  auto client = [&]() -> weave::Task<void> {
    weave::redis::ClusterOptions options{.seeds = {{"127.0.0.1", listener.local_port()}}, .max_redirections = hops};
    options.connection.plaintext = true;
    auto cluster = co_await weave::redis::Cluster::connect(options);
    auto result = co_await weave::as_result(cluster.get("key"));
    CHECK_FALSE(result);
    if (!result) {
      CHECK(result.error() == expected);
    }
    CHECK(cluster.close());
  };

  co_await weave::when_all(server(), client());
}

TEST_CASE("Redis Cluster bounds redirection loops and rejects slot mismatch or malformed endpoints")
{
  run(redirects({}, ClientError::redirection_limit, 2));
  run(redirects({}, ClientError::redirection_limit, 0));
  const auto wrong = (weave::redis::key_slot("key") + 1) % 16384;
  run(redirects("-MOVED " + std::to_string(wrong) + " :6379\r\n", ClientError::protocol));
  const auto own = weave::redis::key_slot("key");
  run(redirects("-MOVED " + std::to_string(own) + " host:0\r\n", ClientError::protocol));
}

static weave::Task<void> cache_eviction()
{
  auto a = co_await weave::tcp::listen("127.0.0.1", 0);
  auto b = co_await weave::tcp::listen("127.0.0.1", 0);

  auto server_a = [&]() -> weave::Task<void> {
    {
      auto socket = co_await a.accept();
      Peer peer{socket};
      co_await peer.expect({"CLUSTER", "SHARDS"});
      co_await peer.send(array({shard(Protocol::resp2, 0, 16383, b.local_port())}));
      co_await peer.eof();
    }

    auto socket = co_await a.accept();
    Peer peer{socket};
    co_await peer.expect({"GET", "key"});
    co_await peer.send(bulk("back-to-a"));
    co_await peer.eof();
  };

  auto server_b = [&]() -> weave::Task<void> {
    auto socket = co_await b.accept();
    Peer peer{socket};
    co_await peer.expect({"GET", "key"});
    co_await peer.send(bulk("b"));

    co_await peer.expect({"CLUSTER", "SHARDS"});
    co_await peer.send(array({shard(Protocol::resp2, 0, 16383, a.local_port())}));
    co_await peer.eof();
  };

  auto client = [&]() -> weave::Task<void> {
    weave::redis::ClusterOptions options{.seeds = {{"127.0.0.1", a.local_port()}}, .max_nodes = 1};
    options.connection.plaintext = true;
    auto cluster = co_await weave::redis::Cluster::connect(options);
    CHECK(co_await cluster.get("key") == "b");
    co_await cluster.refresh();
    CHECK(co_await cluster.get("key") == "back-to-a");
    co_await cluster.disconnect();
  };

  co_await weave::when_all(server_a(), server_b(), client());
}

TEST_CASE("Redis Cluster closes evicted idle connections before admitting another endpoint")
{
  run(cache_eviction());
}

static weave::Task<void> seed_fallback()
{
  auto unavailable = co_await weave::tcp::listen("127.0.0.1", 0);
  const auto refused = unavailable.local_port();
  CHECK(unavailable.close());

  auto listener = co_await weave::tcp::listen("127.0.0.1", 0);

  auto server = [&]() -> weave::Task<void> {
    auto socket = co_await listener.accept();
    Peer peer{socket};
    co_await peer.expect({"CLUSTER", "SHARDS"});
    co_await peer.send(array({shard(Protocol::resp2, 0, 16383, listener.local_port())}));

    co_await peer.expect({"PING"});
    co_await peer.send("+PONG\r\n");
    co_await peer.eof();
  };

  auto client = [&]() -> weave::Task<void> {
    // Windows takes about two seconds to refuse a loopback connect, but rejects this destination at once.
    weave::redis::ClusterOptions options{
      .seeds = {{"0.0.0.0", refused}, {"127.0.0.1", listener.local_port()}},
      .max_nodes = 2};
    options.connection.plaintext = true;
    auto cluster = co_await weave::redis::Cluster::connect(options);
    CHECK((co_await cluster.execute({"PING"}, {})).text == "PONG");
    co_await cluster.disconnect();
  };

  co_await weave::when_all(server(), client());
}

TEST_CASE("Redis Cluster falls through refused seeds and keyless calls retain the reachable discovered connection")
{
  run(seed_fallback());
}

static weave::Task<void> failed_refresh()
{
  auto listener = co_await weave::tcp::listen("127.0.0.1", 0);

  auto server = [&]() -> weave::Task<void> {
    {
      auto socket = co_await listener.accept();
      Peer peer{socket};
      co_await peer.expect({"CLUSTER", "SHARDS"});
      co_await peer.send(array({shard(Protocol::resp2, 0, 16383, listener.local_port())}));

      co_await peer.expect({"CLUSTER", "SHARDS"});
      co_await peer.send("-NOPERM discovery denied\r\n");

      co_await peer.expect({"CLUSTER", "SHARDS"});
      co_await peer.send(array(
        {shard(Protocol::resp2, 0, 8192, listener.local_port()),
          shard(Protocol::resp2, 8192, 16383, listener.local_port())}));
      co_await peer.eof();
    }

    auto socket = co_await listener.accept();
    Peer peer{socket};
    co_await peer.expect({"GET", "key"});
    co_await peer.send(bulk("old-map"));
    co_await peer.eof();
  };

  auto client = [&]() -> weave::Task<void> {
    weave::redis::ClusterOptions options{.seeds = {{"127.0.0.1", listener.local_port()}}};
    options.connection.plaintext = true;
    auto cluster = co_await weave::redis::Cluster::connect(options);
    const std::array errors{ClientError::server_error, ClientError::protocol};
    for (auto error : errors) {
      auto failed = co_await weave::as_result(cluster.refresh());
      CHECK_FALSE(failed);
      if (!failed) {
        CHECK(failed.error() == error);
      }
      auto topology = cluster.topology();
      REQUIRE((topology && topology->size() == 1));
      if (topology && topology->size() == 1) {
        CHECK(topology->front().first == 0);
        CHECK(topology->front().last == 16383);
        CHECK(topology->front().primary.port == listener.local_port());
      }
    }
    CHECK(co_await cluster.get("key") == "old-map");
    co_await cluster.disconnect();
  };

  co_await weave::when_all(server(), client());
}

TEST_CASE("Redis Cluster discovery errors do not downgrade permissions or partially replace the last good map")
{
  run(failed_refresh());
}

static weave::Task<void> cancelled(bool refresh)
{
  auto listener = co_await weave::tcp::listen("127.0.0.1", 0);
  weave::Channel<int> ready{1};

  auto server = [&]() -> weave::Task<void> {
    auto socket = co_await listener.accept();
    Peer peer{socket};
    co_await peer.expect({"CLUSTER", "SHARDS"});
    co_await peer.send(array({shard(Protocol::resp2, 0, 16383, listener.local_port())}));
    if (refresh) {
      co_await peer.expect({"CLUSTER", "SHARDS"});
    } else {
      co_await peer.expect({"SET", "key", "pending"});
    }
    co_await ready.send(1);
    co_await peer.eof();
  };

  auto client = [&]() -> weave::Task<void> {
    weave::redis::ClusterOptions options{.seeds = {{"127.0.0.1", listener.local_port()}}};
    options.connection.plaintext = true;
    auto cluster = co_await weave::redis::Cluster::connect(options);
    auto deferred = cluster.set("key", "never-sent");

    auto unstarted = [&](weave::TaskScope &children) -> weave::Task<void> {
      children.cancel();
      auto job = children.spawn(std::move(deferred));
      REQUIRE(job);
      if (job) {
        static_cast<void>(co_await weave::as_result(children.join()));
      }
    };

    auto precancelled = co_await weave::as_result(weave::scope(unstarted));
    CHECK_FALSE(precancelled);
    if (!precancelled) {
      CHECK(precancelled.error() == std::errc::operation_canceled);
    }

    auto body = [&](weave::TaskScope &children) -> weave::Task<void> {
      auto operation = [&]() -> weave::Task<void> {
        if (refresh) {
          co_await cluster.refresh();
        } else {
          co_await cluster.set("key", "pending");
        }
      };

      auto cancel = [&]() -> weave::Task<void> {
        co_await ready.receive();
        CHECK_FALSE(cluster.topology());

        auto busy = co_await weave::as_result(cluster.get("busy"));
        CHECK_FALSE(busy);
        if (!busy) {
          CHECK(busy.error() == ClientError::busy);
        }
        children.cancel();
      };

      co_await weave::when_all(operation(), cancel());
    };

    auto stopped = co_await weave::as_result(weave::scope(body));
    CHECK_FALSE(stopped);
    if (!stopped) {
      CHECK(stopped.error() == std::errc::operation_canceled);
    }
    auto topology = cluster.topology();
    CHECK((topology && topology->size() == 1));
    CHECK(cluster.close());
  };

  co_await weave::when_all(server(), client());
}

TEST_CASE("Redis Cluster pre-cancellation preserves sessions and pending command/discovery cancellation drains")
{
  run(cancelled(false));
  run(cancelled(true));
}

static weave::Task<void> asking_failure(bool cancel)
{
  auto a = co_await weave::tcp::listen("127.0.0.1", 0);
  auto b = co_await weave::tcp::listen("127.0.0.1", 0);
  weave::Channel<int> ready{1};

  auto server_a = [&]() -> weave::Task<void> {
    auto socket = co_await a.accept();
    Peer peer{socket};
    co_await peer.expect({"CLUSTER", "SHARDS"});
    co_await peer.send(array({shard(Protocol::resp2, 0, 16383, a.local_port())}));

    co_await peer.expect({"GET", "key"});
    co_await peer.send(
      "-ASK " + std::to_string(weave::redis::key_slot("key")) + " :" + std::to_string(b.local_port()) + "\r\n");
    co_await peer.expect({"GET", "key"});
    co_await peer.send(bulk("original-route"));
    co_await peer.eof();
  };

  auto server_b = [&]() -> weave::Task<void> {
    auto socket = co_await b.accept();
    Peer peer{socket};
    co_await peer.expect({"ASKING"});
    if (cancel) {
      co_await ready.send(1);
    } else {
      co_await peer.send("+NOT-OK\r\n");
    }
    // No application command can follow a failed or cancelled ASKING exchange.
    co_await peer.eof();
  };

  auto client = [&]() -> weave::Task<void> {
    weave::redis::ClusterOptions options{.seeds = {{"127.0.0.1", a.local_port()}}};
    options.connection.plaintext = true;
    auto cluster = co_await weave::redis::Cluster::connect(options);
    if (cancel) {

      auto body = [&](weave::TaskScope &children) -> weave::Task<void> {
        auto operation = [&]() -> weave::Task<void> {
          static_cast<void>(co_await cluster.get("key"));
        };

        auto stop = [&]() -> weave::Task<void> {
          co_await ready.receive();
          children.cancel();
        };

        co_await weave::when_all(operation(), stop());
      };

      auto stopped = co_await weave::as_result(weave::scope(body));
      CHECK_FALSE(stopped);
      if (!stopped) {
        CHECK(stopped.error() == std::errc::operation_canceled);
      }
    } else {
      auto failed = co_await weave::as_result(cluster.get("key"));
      CHECK_FALSE(failed);
      if (!failed) {
        CHECK(failed.error() == ClientError::protocol);
      }
    }
    CHECK(co_await cluster.get("key") == "original-route");
    co_await cluster.disconnect();
  };

  co_await weave::when_all(server_a(), server_b(), client());
}

TEST_CASE("Redis Cluster failed ASKING exchanges retire the target and never send the application command")
{
  run(asking_failure(false));
  run(asking_failure(true));
}

TEST_CASE("Redis Cluster rejects invalid seeds, nonzero databases and resource configuration before I/O")
{
  auto ctx = weave::Context::create();
  REQUIRE(ctx);
  if (!ctx) {
    return;
  }
  std::vector<weave::redis::ClusterOptions> cases(7);
  cases[0].seeds.clear();
  cases[1].connection.database = 1;
  cases[2].max_nodes = 0;
  cases[3].max_nodes = 16385;
  cases[4].max_redirections = 1025;
  cases[5].seeds[0].host = "http://localhost";
  cases[6].seeds[0].port = 0;
  for (auto &options : cases) {
    auto result = ctx->run(weave::redis::Cluster::connect(std::move(options)));
    CHECK_FALSE(result);
    if (!result) {
      CHECK(result.error() == ClientError::invalid_options);
    }
  }
  CHECK(ctx->metrics().submitted == 0);
}

static weave::Task<void> setup_deadline()
{
  auto listener = co_await weave::tcp::listen("127.0.0.1", 0);

  auto server = [&]() -> weave::Task<void> {
    auto socket = co_await listener.accept();
    Peer peer{socket};
    co_await peer.expect({"CLUSTER", "SHARDS"});
    co_await peer.eof();
  };

  auto client = [&]() -> weave::Task<void> {
    weave::redis::ClusterOptions options{.seeds = {{"127.0.0.1", listener.local_port()}}};
    options.connection.plaintext = true;
    options.connection.connect_timeout = 50ms;
    auto result = co_await weave::as_result(weave::redis::Cluster::connect(options));
    CHECK_FALSE(result);
    if (!result) {
      CHECK(result.error() == std::errc::timed_out);
    }
  };

  co_await weave::when_all(server(), client());
}

TEST_CASE("Redis Cluster setup deadline includes discovery and drains its pending read")
{
  run(setup_deadline());
}

static weave::Task<void> terminal_seed_error(const weave::TlsContext *server_tls, const weave::TlsContext *client_tls)
{
  auto a = co_await weave::tcp::listen("127.0.0.1", 0);
  auto b = co_await weave::tcp::listen("127.0.0.1", 0);
  bool contacted_b = false;

  auto server_a = [&]() -> weave::Task<void> {
    auto socket = co_await a.accept();
    if (server_tls) {
      auto stream = co_await weave::as_result(weave::tls::server(std::move(socket), *server_tls));
      if (stream) {
        Peer peer{*stream};
        co_await peer.eof();
      }
    } else {
      Peer peer{socket};
      co_await peer.expect({"CLUSTER", "SHARDS"});
      co_await peer.send("-NOPERM fixture\r\n");
      co_await peer.eof();
    }
  };

  auto body = [&](weave::TaskScope &children) -> weave::Task<void> {
    auto observe_b = [&]() -> weave::Task<void> {
      auto socket = co_await b.accept();
      contacted_b = true;
    };

    auto client = [&]() -> weave::Task<void> {
      weave::redis::ClusterOptions options{.seeds = {{"127.0.0.1", a.local_port()}, {"127.0.0.1", b.local_port()}}};
      options.connection.plaintext = server_tls == nullptr;
      if (client_tls) {
        options.connection.tls = *client_tls;
      }
      auto result = co_await weave::as_result(weave::redis::Cluster::connect(options));
      CHECK_FALSE(result);
      if (!result && !server_tls) {
        CHECK(result.error() == ClientError::server_error);
      }
      children.cancel();
    };

    co_await weave::when_all(observe_b(), client());
  };

  auto stopped = [&]() -> weave::Task<void> {
    static_cast<void>(co_await weave::as_result(weave::scope(body)));
  };

  co_await weave::when_all(server_a(), stopped());
  CHECK_FALSE(contacted_b);
}

TEST_CASE("Redis Cluster never fails through permissions or certificate validation to another seed")
{
  run(terminal_seed_error(nullptr, nullptr));
  fixture::Certificates trusted;
  fixture::Certificates untrusted;
  auto server = weave::TlsContext::server(
    {.certificate_file = untrusted.leaf, .private_key_file = untrusted.private_key});
  auto client = weave::TlsContext::client({.ca_file = trusted.ca});
  REQUIRE((server && client));
  if (server && client) {
    run(terminal_seed_error(&*server, &*client));
    run(terminal_seed_error(&*server, nullptr));
  }
}

TEST_CASE("Redis blocking Cluster drives the same routing engine on the calling thread")
{
  std::promise<weave::u16> ready;
  auto port = ready.get_future();
  std::optional<weave::Error> error;
  std::jthread server([&] {
    auto ctx = weave::Context::create();
    if (!ctx) {
      ready.set_value(0);
      return;
    }
    auto listener = weave::tcp::listen(*ctx, "127.0.0.1", 0);
    if (!listener) {
      ready.set_value(0);
      return;
    }
    ready.set_value(listener->local_port());

    auto body = [&]() -> weave::Task<void> {
      auto socket = co_await listener->accept();
      Peer peer{socket};
      co_await peer.expect({"CLUSTER", "SHARDS"});
      co_await peer.send(array({shard(Protocol::resp2, 0, 16383, listener->local_port())}));

      co_await peer.expect({"GET", "key"});
      co_await peer.send("$-1\r\n");

      co_await peer.expect({"SET", "key", "value"});
      co_await peer.send("+OK\r\n");

      co_await peer.expect({"PING"});
      co_await peer.send("+PONG\r\n");

      co_await peer.expect({"CLUSTER", "SHARDS"});
      co_await peer.send(array({shard(Protocol::resp2, 0, 16383, listener->local_port())}));
      co_await peer.eof();
    };

    auto result = ctx->run(weave::timeout(5s, body()));
    if (!result) {
      error = result.error();
    }
  });
  const auto selected = port.get();
  REQUIRE(selected != 0);
  if (!selected) {
    return;
  }
  weave::redis::ClusterOptions options{.seeds = {{"127.0.0.1", selected}}};
  options.connection.plaintext = true;
  auto cluster = weave::redis::BlockingCluster::connect(options);
  REQUIRE(cluster);
  if (!cluster) {
    return;
  }
  auto value = cluster->get("key");
  CHECK((value && !*value));
  CHECK(cluster->set("key", "value"));
  auto ping = cluster->execute({"PING"}, {});
  CHECK((ping && ping->text == "PONG"));
  CHECK(cluster->refresh());
  auto topology = cluster->topology();
  CHECK((topology && topology->size() == 1));
  auto diagnostic = cluster->last_failure();
  CHECK((diagnostic && !*diagnostic));
  CHECK(cluster->disconnect());
  CHECK_FALSE(cluster->open());
  CHECK(cluster->close());
  server.join();
  CHECK_FALSE(error);
}

std::vector<weave::Task<void>> redis_test::cluster_scenarios()
{
  std::vector<weave::Task<void>> tasks;
  tasks.reserve(3);
  tasks.push_back(routing(Protocol::resp3));
  tasks.push_back(cancelled(false));
  tasks.push_back(cancelled(true));

  return tasks;
}
