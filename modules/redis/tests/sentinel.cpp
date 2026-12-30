#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "commands_fixture.hpp"
#include "tls_certificates.hpp"
#include "../src/sentinel_wire.hpp"
#include <weave/timer.hpp>
#include "scenarios.hpp"
#include <future>
#include <thread>

using weave::redis::Server;

static std::string primary_reply(weave::u16 port)
{
  return array({bulk("127.0.0.1"), bulk(std::to_string(port))});
}

static std::string role_reply(bool primary)
{
  if (primary) {
    return "*3\r\n$6\r\nmaster\r\n:0\r\n*0\r\n";
  }
  return "*5\r\n$5\r\nslave\r\n$9\r\n127.0.0.1\r\n:6379\r\n$9\r\nconnected\r\n:0\r\n";
}

template <class S>
static weave::Task<void> negotiation(Peer<S> &peer, Protocol protocol, std::string user = {}, std::string password = {})
{
  if (!user.empty()) {
    std::vector<std::string> auth{"AUTH", std::move(user), std::move(password)};
    co_await peer.expect(std::move(auth));
    co_await peer.send("+OK\r\n");
  }
  if (protocol == Protocol::resp3) {
    co_await peer.expect({"HELLO", "3"});
    co_await peer.send("%1\r\n+proto\r\n:3\r\n");
  }
}

template <class S>
static weave::Task<void> lookup(Peer<S> &peer, std::string reply)
{
  std::vector<std::string> request{"SENTINEL", "GET-MASTER-ADDR-BY-NAME", "shipping"};
  co_await peer.expect(std::move(request));
  co_await peer.send(reply, true);
}

static weave::Task<void> families(
  Protocol sentinel_protocol,
  Protocol data_protocol,
  const weave::TlsContext *sentinel_server = nullptr,
  const weave::TlsContext *sentinel_client = nullptr,
  const weave::TlsContext *data_server = nullptr,
  const weave::TlsContext *data_client = nullptr)
{
  auto sentinel = co_await weave::tcp::listen("127.0.0.1", 0);
  auto database = co_await weave::tcp::listen("127.0.0.1", 0);

  auto controller = [&](auto &stream) -> weave::Task<void> {
    Peer peer{stream};
    co_await negotiation(
      peer,
      sentinel_protocol,
      sentinel_client ? "sentinel-user" : "",
      sentinel_client ? "sentinel-secret" : "");
    co_await lookup(peer, primary_reply(database.local_port()));
    co_await peer.eof();
  };

  auto data = [&](auto &stream) -> weave::Task<void> {
    if (data_client) {
      Peer peer{stream};
      std::vector<std::string> auth{"AUTH", "data-user", "data-secret"};
      co_await peer.expect(std::move(auth));
      co_await peer.send("+OK\r\n");
    }
    co_await serve(stream, data_protocol, {}, true);
  };

  auto source = [&](weave::TcpListener &listener, const weave::TlsContext *tls, auto &body) -> weave::Task<void> {
    auto socket = co_await listener.accept();
    if (tls) {
      auto stream = co_await weave::tls::server(std::move(socket), *tls);
      co_await body(stream);
    } else {
      co_await body(socket);
    }
  };

  auto client = [&]() -> weave::Task<void> {
    weave::redis::SentinelOptions options{.sentinels = {{"127.0.0.1", sentinel.local_port()}}, .service = "shipping"};
    options.sentinel.plaintext = !sentinel_client;
    options.sentinel.protocol = sentinel_protocol;
    options.connection.plaintext = !data_client;
    options.connection.protocol = data_protocol;
    if (sentinel_client) {
      options.sentinel.tls = *sentinel_client;
      options.sentinel.user = "sentinel-user";
      options.sentinel.password = "sentinel-secret";
    }
    if (data_client) {
      options.connection.tls = *data_client;
      options.connection.user = "data-user";
      options.connection.password = "data-secret";
    }

    auto client = co_await weave::redis::Sentinel::connect(std::move(options));
    auto address = client.primary();
    REQUIRE((address && *address));
    if (address && *address) {
      CHECK((*address)->port == database.local_port());
    }
    co_await exercise(client, data_protocol);
    CHECK_FALSE(client.open());
  };

  co_await weave::when_all(
    source(sentinel, sentinel_server, controller),
    source(database, data_server, data),
    client());
}

TEST_CASE("Redis Sentinel forwards every typed family through independently authenticated RESP2/RESP3 realms")
{
  fixture::Certificates sentinel_identity;
  fixture::Certificates data_identity;
  auto sentinel_server = weave::TlsContext::server(
    {.certificate_file = sentinel_identity.leaf, .private_key_file = sentinel_identity.private_key});
  auto sentinel_client = weave::TlsContext::client({.ca_file = sentinel_identity.ca});
  auto data_server = weave::TlsContext::server(
    {.certificate_file = data_identity.leaf, .private_key_file = data_identity.private_key});
  auto data_client = weave::TlsContext::client({.ca_file = data_identity.ca});
  REQUIRE((sentinel_server && sentinel_client && data_server && data_client));
  if (!sentinel_server || !sentinel_client || !data_server || !data_client) {
    return;
  }
  // The two realms are separate connections, so every pair of protocol and transport choices is enough.
  run(families(Protocol::resp2, Protocol::resp2));
  run(families(Protocol::resp3, Protocol::resp3));
  run(families(Protocol::resp2, Protocol::resp3, &*sentinel_server, &*sentinel_client, &*data_server, &*data_client));
  run(families(Protocol::resp3, Protocol::resp2, &*sentinel_server, &*sentinel_client, &*data_server, &*data_client));
}

static weave::Task<void> failover(bool readonly)
{
  auto sentinel = co_await weave::tcp::listen("127.0.0.1", 0);
  auto a = co_await weave::tcp::listen("127.0.0.1", 0);
  auto b = co_await weave::tcp::listen("127.0.0.1", 0);

  auto controller = [&]() -> weave::Task<void> {
    const std::array ports{a.local_port(), b.local_port(), b.local_port()};
    for (auto port : ports) {
      auto socket = co_await sentinel.accept();
      Peer peer{socket};
      co_await lookup(peer, primary_reply(port));
      co_await peer.eof();
    }
  };

  auto first = [&]() -> weave::Task<void> {
    auto socket = co_await a.accept();
    Peer peer{socket};
    co_await peer.expect({"ROLE"});
    co_await peer.send(role_reply(true));

    co_await peer.expect({"SET", "key", "uncertain"});
    if (readonly) {
      co_await peer.send("-READONLY replica now\r\n");
      co_await peer.eof();
    } else {
      CHECK(socket.close());
    }
  };

  auto second = [&]() -> weave::Task<void> {
    {
      auto socket = co_await b.accept();
      Peer peer{socket};
      co_await peer.expect({"ROLE"});
      co_await peer.send(role_reply(true));
      // The uncertain command is never retried; only this later explicit operation reaches the new primary.
      co_await peer.expect({"SET", "key", "explicit-next-call"});
      co_await peer.send("+OK\r\n");

      co_await peer.expect({"GET", "key"});
      co_await peer.send(bulk("new-primary"));
      co_await peer.eof();
    }

    auto socket = co_await b.accept();
    Peer peer{socket};
    co_await peer.expect({"ROLE"});
    co_await peer.send(role_reply(true));

    co_await peer.expect({"PING"});
    co_await peer.send("+PONG\r\n");
    co_await peer.eof();
  };

  auto client = [&]() -> weave::Task<void> {
    weave::redis::SentinelOptions options{.sentinels = {{"127.0.0.1", sentinel.local_port()}}, .service = "shipping"};
    options.sentinel.plaintext = true;
    options.connection.plaintext = true;
    auto client = co_await weave::redis::Sentinel::connect(options);
    auto failed = co_await weave::as_result(client.set("key", "uncertain"));
    CHECK_FALSE(failed);
    if (readonly && !failed) {
      CHECK(failed.error() == ClientError::server_error);
    }
    auto address = client.primary();
    CHECK((address && *address && (*address)->port == a.local_port()));

    auto forbidden = co_await weave::as_result(client.execute({"MULTI"}));
    CHECK_FALSE(forbidden);
    if (!forbidden) {
      CHECK(forbidden.error() == ClientError::unsupported);
    }
    co_await client.set("key", "explicit-next-call");
    CHECK(co_await client.get("key") == "new-primary");
    co_await client.refresh();
    co_await client.ping();
    co_await client.disconnect();
  };

  co_await weave::when_all(controller(), first(), second(), client());
}

TEST_CASE("Redis Sentinel re-resolves only for a later explicit call after transport loss or READONLY")
{
  run(failover(false));
  run(failover(true));
}

static weave::Task<void> stale_primary(bool later_round)
{
  auto s1 = co_await weave::tcp::listen("127.0.0.1", 0);
  auto s2 = co_await weave::tcp::listen("127.0.0.1", 0);
  auto old = co_await weave::tcp::listen("127.0.0.1", 0);
  auto fresh = co_await weave::tcp::listen("127.0.0.1", 0);

  auto first = [&]() -> weave::Task<void> {
    {
      auto socket = co_await s1.accept();
      Peer peer{socket};
      co_await lookup(peer, primary_reply(old.local_port()));
      co_await peer.eof();
    }
    if (later_round) {
      auto socket = co_await s1.accept();
      Peer peer{socket};
      co_await lookup(peer, primary_reply(fresh.local_port()));
      co_await peer.eof();
    }
  };

  auto second = [&]() -> weave::Task<void> {
    if (later_round) {
      co_return;
    }
    auto socket = co_await s2.accept();
    Peer peer{socket};
    co_await lookup(peer, primary_reply(fresh.local_port()));
    co_await peer.eof();
  };

  auto stale = [&]() -> weave::Task<void> {
    auto socket = co_await old.accept();
    Peer peer{socket};
    co_await peer.expect({"ROLE"});
    co_await peer.send(role_reply(false));
    co_await peer.eof();
  };

  auto primary = [&]() -> weave::Task<void> {
    auto socket = co_await fresh.accept();
    Peer peer{socket};
    co_await peer.expect({"ROLE"});
    co_await peer.send(role_reply(true));

    co_await peer.expect({"PING"});
    co_await peer.send("+PONG\r\n");
    co_await peer.eof();
  };

  auto client = [&]() -> weave::Task<void> {
    weave::redis::SentinelOptions options{.sentinels = {{"127.0.0.1", s1.local_port()}}, .service = "shipping"};
    if (!later_round) {
      options.sentinels.push_back({"127.0.0.1", s2.local_port()});
    }
    options.sentinel.plaintext = true;
    options.connection.plaintext = true;
    options.retry_interval = 1ms;
    auto client = co_await weave::redis::Sentinel::connect(options);
    auto address = client.primary();
    CHECK((address && *address && (*address)->port == fresh.local_port()));
    auto sources = client.sentinels();
    REQUIRE(sources);
    if (sources) {
      CHECK(sources->front().port == (later_round ? s1.local_port() : s2.local_port()));
    }
    co_await client.ping();
    co_await client.disconnect();
  };

  co_await weave::when_all(first(), second(), stale(), primary(), client());
}

TEST_CASE("Redis Sentinel rejects stale replicas before application commands and waits cooperatively for promotion")
{
  run(stale_primary(false));
  run(stale_primary(true));
}

TEST_CASE("Redis Sentinel validates addresses, role shapes, peer maps and duplicate or down metadata")
{
  weave::redis::Value null{.kind = weave::redis::ValueKind::null};
  auto unknown = weave::redis::detail::sentinel_primary(null);
  CHECK((unknown && !*unknown));
  weave::redis::Value port{.kind = weave::redis::ValueKind::bulk_string, .text = "+6379"};
  CHECK_FALSE(weave::redis::detail::sentinel_port(port));
  port.text = "65536";
  CHECK_FALSE(weave::redis::detail::sentinel_port(port));
  port.text = "0";
  CHECK_FALSE(weave::redis::detail::sentinel_port(port));
  port.text = "6379";
  CHECK(weave::redis::detail::sentinel_port(port) == 6379);
  CHECK_FALSE(weave::redis::detail::sentinel_role(port));
  CHECK(weave::redis::detail::sentinel_down("sentinel,s_down"));
  CHECK_FALSE(weave::redis::detail::sentinel_down("sentinel,not_s_down"));
}

static std::string metadata(Protocol protocol, std::vector<std::string> pairs)
{
  const auto count = protocol == Protocol::resp3 ? pairs.size() / 2 : pairs.size();
  std::string wire = (protocol == Protocol::resp3 ? "%" : "*") + std::to_string(count) + "\r\n";
  for (const auto &pair : pairs) {
    wire += pair;
  }
  return wire;
}

static std::string peer_info(Protocol protocol, weave::u16 port, std::string flags = "sentinel")
{
  return metadata(
    protocol,
    {bulk("ip"), bulk("127.0.0.1"), bulk("port"), bulk(std::to_string(port)), bulk("flags"), bulk(flags)});
}

template <class S>
static weave::Task<void> peer_list(Peer<S> &peer, std::string reply)
{
  std::vector<std::string> request{"SENTINEL", "SENTINELS", "shipping"};
  co_await peer.expect(std::move(request));
  co_await peer.send(reply);
}

static weave::Task<void> discovered_peers(Protocol protocol)
{
  auto s1 = co_await weave::tcp::listen("127.0.0.1", 0);
  auto s2 = co_await weave::tcp::listen("127.0.0.1", 0);
  auto stale = co_await weave::tcp::listen("127.0.0.1", 0);
  auto primary = co_await weave::tcp::listen("127.0.0.1", 0);

  auto first = [&]() -> weave::Task<void> {
    {
      auto socket = co_await s1.accept();
      Peer peer{socket};
      co_await negotiation(peer, protocol);
      co_await lookup(peer, primary_reply(stale.local_port()));
      const auto list = array(
        {peer_info(protocol, s2.local_port()),
          peer_info(protocol, s1.local_port()),
          peer_info(protocol, stale.local_port(), "sentinel,s_down")});
      co_await peer_list(peer, list);
      co_await peer.eof();
    }

    auto socket = co_await s1.accept();
    Peer peer{socket};
    co_await negotiation(peer, protocol);
    co_await lookup(peer, protocol == Protocol::resp3 ? "_\r\n" : "*-1\r\n");
    co_await peer.eof();
  };

  auto second = [&]() -> weave::Task<void> {
    auto socket = co_await s2.accept();
    Peer peer{socket};
    co_await negotiation(peer, protocol);
    co_await lookup(peer, primary_reply(primary.local_port()));
    co_await peer_list(peer, "*0\r\n");
    co_await peer.eof();
  };

  auto old = [&]() -> weave::Task<void> {
    auto socket = co_await stale.accept();
    Peer peer{socket};
    co_await peer.expect({"ROLE"});
    co_await peer.send(role_reply(false));
    co_await peer.eof();
  };

  auto data = [&]() -> weave::Task<void> {
    auto socket = co_await primary.accept();
    Peer peer{socket};
    co_await peer.expect({"ROLE"});
    co_await peer.send(role_reply(true));

    co_await peer.expect({"PING"});
    co_await peer.send("+PONG\r\n");
    co_await peer.eof();
  };

  auto client = [&]() -> weave::Task<void> {
    weave::redis::SentinelOptions options{.sentinels = {{"127.0.0.1", s1.local_port()}}, .service = "shipping"};
    options.sentinel.plaintext = true;
    options.sentinel.protocol = protocol;
    options.connection.plaintext = true;
    options.max_sentinels = 2;
    options.discover_sentinels = true;
    options.retry_interval = 1ms;
    auto client = co_await weave::redis::Sentinel::connect(options);
    auto sources = client.sentinels();
    REQUIRE((sources && sources->size() == 2));
    if (sources && sources->size() == 2) {
      CHECK(sources->front().port == s2.local_port());
      CHECK(sources->back().port == s1.local_port());
    }
    co_await client.ping();
    co_await client.disconnect();
  };

  co_await weave::when_all(first(), second(), old(), data(), client());
}

TEST_CASE("Redis Sentinel optionally merges bounded peer lists, ignores down peers and prefers the reachable source")
{
  run(discovered_peers(Protocol::resp2));
  run(discovered_peers(Protocol::resp3));
}

static weave::Task<void> pipeline_and_pushes()
{
  auto sentinel = co_await weave::tcp::listen("127.0.0.1", 0);
  auto a = co_await weave::tcp::listen("127.0.0.1", 0);
  auto b = co_await weave::tcp::listen("127.0.0.1", 0);

  auto controller = [&]() -> weave::Task<void> {
    const std::array ports{a.local_port(), b.local_port()};
    for (auto port : ports) {
      auto socket = co_await sentinel.accept();
      Peer peer{socket};
      co_await lookup(peer, primary_reply(port));
      co_await peer.eof();
    }
  };

  auto first = [&]() -> weave::Task<void> {
    auto socket = co_await a.accept();
    Peer peer{socket};
    co_await negotiation(peer, Protocol::resp3);
    co_await peer.expect({"ROLE"});
    co_await peer.send(role_reply(true));

    co_await peer.expect({"PING"});
    co_await peer.expect({"PING"});
    co_await peer.send("+PONG\r\n-READONLY switched\r\n");
    co_await peer.eof();
  };

  auto second = [&]() -> weave::Task<void> {
    auto socket = co_await b.accept();
    Peer peer{socket};
    co_await negotiation(peer, Protocol::resp3);
    co_await peer.expect({"ROLE"});
    co_await peer.send(role_reply(true));

    co_await peer.expect({"MULTI"});
    co_await peer.send("+OK\r\n");

    co_await peer.expect({"SET", "key", "value"});
    co_await peer.expect({"EXEC"});
    co_await peer.send("+QUEUED\r\n*1\r\n+OK\r\n");

    co_await peer.expect({"PING"});
    co_await peer.send(">2\r\n+notice\r\n$3\r\none\r\n+PONG\r\n>2\r\n+notice\r\n$3\r\ntwo\r\n");
    co_await peer.eof();
  };

  auto client = [&]() -> weave::Task<void> {
    weave::redis::SentinelOptions options{.sentinels = {{"127.0.0.1", sentinel.local_port()}}, .service = "shipping"};
    options.sentinel.plaintext = true;
    options.connection.plaintext = true;
    options.connection.protocol = Protocol::resp3;
    auto client = co_await weave::redis::Sentinel::connect(options);
    std::vector<weave::redis::Command> commands{{"PING"}, {"PING"}};
    auto results = co_await client.pipeline(std::move(commands));
    REQUIRE(results.size() == 2);
    if (results.size() == 2) {
      CHECK(results[0].text == "PONG");
      CHECK(results[1].kind == weave::redis::ValueKind::error);
    }
    std::vector<weave::redis::Command> forbidden{{"SELECT", "1"}};
    auto blocked = co_await weave::as_result(client.pipeline(std::move(forbidden)));
    CHECK_FALSE(blocked);
    if (!blocked) {
      CHECK(blocked.error() == ClientError::unsupported);
    }
    std::vector<weave::redis::Command> body{{"SET", "key", "value"}};
    CHECK((co_await client.transaction(std::move(body))).kind == weave::redis::ValueKind::array);
    co_await client.ping();
    auto queued = client.take_push();
    REQUIRE((queued && *queued));
    if (queued && *queued) {
      CHECK((*queued)->elements.back().text == "one");
    }

    auto next = co_await client.next_push();
    CHECK(next.elements.back().text == "two");
    co_await client.disconnect();
  };

  co_await weave::when_all(controller(), first(), second(), client());
}

TEST_CASE("Redis Sentinel preserves pipeline outcomes, explicit transaction scope and bounded RESP3 push delivery")
{
  run(pipeline_and_pushes());
}

static weave::Task<void> recovery_boundary(bool failed_refresh)
{
  auto sentinel = co_await weave::tcp::listen("127.0.0.1", 0);
  auto database = co_await weave::tcp::listen("127.0.0.1", 0);

  auto controller = [&]() -> weave::Task<void> {
    const std::vector replies = failed_refresh
      ? std::vector{primary_reply(database.local_port()), std::string{"*-1\r\n"}, primary_reply(database.local_port())}
      : std::vector{primary_reply(database.local_port()), primary_reply(database.local_port())};
    for (const auto &reply : replies) {
      auto socket = co_await sentinel.accept();
      Peer peer{socket};
      co_await lookup(peer, reply);
      co_await peer.eof();
    }
  };

  auto data = [&]() -> weave::Task<void> {
    {
      auto socket = co_await database.accept();
      Peer peer{socket};
      co_await peer.expect({"ROLE"});
      co_await peer.send(role_reply(true));
      if (!failed_refresh) {
        co_await peer.expect({"MULTI"});
        co_await peer.send("+OK\r\n");

        co_await peer.expect({"SET", "key", "never-replay"});
        co_await peer.expect({"EXEC"});
        co_await peer.send("-READONLY became replica\r\n-EXECABORT transaction discarded\r\n");
      }
      co_await peer.eof();
    }

    auto socket = co_await database.accept();
    Peer peer{socket};
    co_await peer.expect({"ROLE"});
    co_await peer.send(role_reply(true));

    co_await peer.expect({"PING"});
    co_await peer.send("+PONG\r\n");
    co_await peer.eof();
  };

  auto client = [&]() -> weave::Task<void> {
    weave::redis::SentinelOptions options{.sentinels = {{"127.0.0.1", sentinel.local_port()}}, .service = "shipping"};
    options.sentinel.plaintext = true;
    options.connection.plaintext = true;
    auto client = co_await weave::redis::Sentinel::connect(options);
    if (failed_refresh) {
      auto refreshed = co_await weave::as_result(client.refresh());
      CHECK_FALSE(refreshed);
      if (!refreshed) {
        CHECK(refreshed.error() == ClientError::unknown_service);
      }
    } else {
      std::vector<weave::redis::Command> commands{{"SET", "key", "never-replay"}};
      auto outcome = co_await weave::as_result(client.transaction(std::move(commands)));
      CHECK_FALSE(outcome);
      if (!outcome) {
        CHECK(outcome.error() == ClientError::server_error);
      }
      auto failure = client.last_failure();
      CHECK((failure && *failure && (*failure)->code == "EXECABORT"));
    }
    CHECK(client.open());
    auto previous = client.primary();
    CHECK((previous && *previous && (*previous)->port == database.local_port()));
    co_await client.ping();
    co_await client.disconnect();
  };

  co_await weave::when_all(controller(), data(), client());
}

TEST_CASE("Redis Sentinel retires failed refreshes and EXECABORT before a later explicit operation")
{
  run(recovery_boundary(true));
  run(recovery_boundary(false));
}

static weave::Task<void> discovery_error(std::string reply, ClientError error, bool peers = false)
{
  auto listener = co_await weave::tcp::listen("127.0.0.1", 0);

  auto server = [&]() -> weave::Task<void> {
    auto socket = co_await listener.accept();
    Peer peer{socket};
    if (peers) {
      co_await lookup(peer, primary_reply(listener.local_port()));
      co_await peer_list(peer, reply);
    } else {
      co_await lookup(peer, reply);
    }
    co_await peer.eof();
  };

  auto client = [&]() -> weave::Task<void> {
    weave::redis::SentinelOptions options{.sentinels = {{"127.0.0.1", listener.local_port()}}, .service = "shipping"};
    options.sentinel.plaintext = true;
    options.connection.plaintext = true;
    options.discover_sentinels = peers;
    options.max_sentinels = 1;
    auto result = co_await weave::as_result(weave::redis::Sentinel::connect(options));
    CHECK_FALSE(result);
    if (!result) {
      CHECK(result.error() == error);
    }
  };

  co_await weave::when_all(server(), client());
}

TEST_CASE("Redis Sentinel distinguishes unknown services and rejects malformed or over-budget discovery metadata")
{
  run(discovery_error("*-1\r\n", ClientError::unknown_service));
  run(discovery_error("-NOPERM no discovery\r\n", ClientError::server_error));
  run(discovery_error(array({bulk("127.0.0.1"), bulk("0")}), ClientError::protocol));
  const auto too_many = array({peer_info(Protocol::resp2, 1), peer_info(Protocol::resp2, 2)});
  run(discovery_error(too_many, ClientError::resource_limit, true));
  const auto duplicate = array({metadata(
    Protocol::resp2,
    {bulk("ip"), bulk("127.0.0.1"), bulk("ip"), bulk("other.example"), bulk("port"), bulk("6379")})});
  run(discovery_error(duplicate, ClientError::protocol, true));
}

static weave::Task<void> unreachable()
{
  auto listener = co_await weave::tcp::listen("127.0.0.1", 0);
  const auto port = listener.local_port();
  CHECK(listener.close());
  // Windows takes about two seconds to refuse a loopback connect, but rejects this destination at once.
  weave::redis::SentinelOptions options{.sentinels = {{"0.0.0.0", port}}, .service = "shipping"};
  options.sentinel.plaintext = true;
  options.connection.plaintext = true;
  auto result = co_await weave::as_result(weave::redis::Sentinel::connect(options));
  CHECK_FALSE(result);
  if (!result) {
    CHECK(result.error() == ClientError::sentinel_unreachable);
  }
}

TEST_CASE("Redis Sentinel reports when no configured Sentinel is reachable")
{
  run(unreachable());
}

static weave::Task<void> cancellation(unsigned phase)
{
  auto sentinel = co_await weave::tcp::listen("127.0.0.1", 0);
  auto data = co_await weave::tcp::listen("127.0.0.1", 0);
  weave::Channel<int> ready{1};

  auto controller = [&]() -> weave::Task<void> {
    auto socket = co_await sentinel.accept();
    Peer peer{socket};
    std::vector<std::string> request{"SENTINEL", "GET-MASTER-ADDR-BY-NAME", "shipping"};
    co_await peer.expect(std::move(request));
    if (phase == 0) {
      co_await ready.send(1);
    } else {
      co_await peer.send(primary_reply(data.local_port()));
    }
    co_await peer.eof();
  };

  auto database = [&]() -> weave::Task<void> {
    if (phase == 0) {
      co_return;
    }
    auto socket = co_await data.accept();
    Peer peer{socket};
    co_await peer.expect({"ROLE"});
    if (phase == 1) {
      co_await ready.send(1);
    } else {
      co_await peer.send(role_reply(true));

      co_await peer.expect({"SET", "key", "pending"});
      co_await ready.send(1);
    }
    co_await peer.eof();
  };

  auto client = [&]() -> weave::Task<void> {
    weave::redis::SentinelOptions options{.sentinels = {{"127.0.0.1", sentinel.local_port()}}, .service = "shipping"};
    options.sentinel.plaintext = true;
    options.connection.plaintext = true;
    std::optional<weave::redis::Sentinel> client;
    if (phase == 2) {
      client.emplace(co_await weave::redis::Sentinel::connect(options));
      auto deferred = client->set("key", "not-sent");

      auto unstarted = [&](weave::TaskScope &children) -> weave::Task<void> {
        children.cancel();
        auto job = children.spawn(std::move(deferred));
        REQUIRE(job);
        if (job) {
          static_cast<void>(co_await weave::as_result(children.join()));
        }
      };

      auto cancelled = co_await weave::as_result(weave::scope(unstarted));
      CHECK_FALSE(cancelled);
      if (!cancelled) {
        CHECK(cancelled.error() == std::errc::operation_canceled);
      }
    }

    auto body = [&](weave::TaskScope &children) -> weave::Task<void> {
      auto operation = [&]() -> weave::Task<void> {
        if (client) {
          co_await client->set("key", "pending");
        } else {
          client.emplace(co_await weave::redis::Sentinel::connect(options));
        }
      };

      auto cancel = [&]() -> weave::Task<void> {
        co_await ready.receive();
        if (client) {
          CHECK_FALSE(client->primary());

          auto busy = co_await weave::as_result(client->refresh());
          CHECK_FALSE(busy);
          if (!busy) {
            CHECK(busy.error() == ClientError::busy);
          }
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
    if (client) {
      {
        auto dropped = client->refresh();
      }
      auto deferred = client->get("closed");
      CHECK(client->close());

      auto closed = co_await weave::as_result(std::move(deferred));
      CHECK_FALSE(closed);
      if (!closed) {
        CHECK(closed.error() == ClientError::closed);
      }
      auto moved = std::move(*client);
      CHECK_FALSE(moved.open());
    }
  };

  co_await weave::when_all(controller(), database(), client());
}

TEST_CASE("Redis Sentinel retains deferred ownership and drains cancellation in discovery, ROLE and application I/O")
{
  run(cancellation(0));
  run(cancellation(1));
  run(cancellation(2));
}

enum class AuthFailure {
  rejected,
  dropped,
  timeout,
  untrusted
};

static weave::Task<void> credential_failure(
  bool data_realm,
  AuthFailure failure,
  const weave::TlsContext &server_tls,
  const weave::TlsContext &client_tls)
{
  auto s1 = co_await weave::tcp::listen("127.0.0.1", 0);
  auto s2 = co_await weave::tcp::listen("127.0.0.1", 0);
  auto data = co_await weave::tcp::listen("127.0.0.1", 0);
  bool contacted_second = false;

  auto reject = [&](weave::TcpStream socket) -> weave::Task<void> {
    auto stream = co_await weave::as_result(weave::tls::server(std::move(socket), server_tls));
    if (!stream) {
      co_return;
    }
    Peer peer{*stream};
    if (failure == AuthFailure::untrusted) {
      co_await peer.eof();
      co_return;
    }
    std::vector<std::string> auth{"AUTH", data_realm ? "data-user" : "sentinel-user", "synthetic-secret"};
    co_await peer.expect(std::move(auth));
    if (failure == AuthFailure::rejected) {
      co_await peer.send("-WRONGPASS fixture\r\n");
    }
    if (failure == AuthFailure::dropped) {
      CHECK(stream->close());
      co_return;
    }
    co_await peer.eof();
  };

  auto controller = [&]() -> weave::Task<void> {
    auto socket = co_await s1.accept();
    if (data_realm) {
      Peer peer{socket};
      co_await lookup(peer, primary_reply(data.local_port()));
      co_await peer.eof();
    } else {
      co_await reject(std::move(socket));
    }
  };

  auto database = [&]() -> weave::Task<void> {
    if (data_realm) {
      co_await reject(co_await data.accept());
    }
  };

  auto body = [&](weave::TaskScope &children) -> weave::Task<void> {
    auto observe = [&]() -> weave::Task<void> {
      auto socket = co_await s2.accept();
      contacted_second = true;
    };

    auto client = [&]() -> weave::Task<void> {
      weave::redis::SentinelOptions options{
        .sentinels = {{"127.0.0.1", s1.local_port()}, {"127.0.0.1", s2.local_port()}},
        .service = "shipping"};
      options.sentinel.plaintext = data_realm;
      options.connection.plaintext = !data_realm;
      auto &realm = data_realm ? options.connection : options.sentinel;
      realm.tls = client_tls;
      realm.user = data_realm ? "data-user" : "sentinel-user";
      realm.password = "synthetic-secret";
      realm.connect_timeout = 500ms;
      auto result = co_await weave::as_result(weave::redis::Sentinel::connect(options));
      CHECK_FALSE(result);
      if (!result) {
        CHECK(result.error() != ClientError::sentinel_unreachable);
        if (failure == AuthFailure::rejected) {
          CHECK(result.error() == ClientError::server_error);
        }
        if (failure == AuthFailure::timeout) {
          CHECK(result.error() == std::errc::timed_out);
        }
      }
      children.cancel();
    };

    co_await weave::when_all(observe(), client());
  };

  auto stopped = [&]() -> weave::Task<void> {
    static_cast<void>(co_await weave::as_result(weave::scope(body)));
  };

  co_await weave::when_all(controller(), database(), stopped());
  CHECK_FALSE(contacted_second);
}

TEST_CASE("Redis Sentinel never fails through authentication rejection, ambiguous AUTH loss or certificate failure")
{
  fixture::Certificates trusted;
  fixture::Certificates untrusted;
  auto server = weave::TlsContext::server({.certificate_file = trusted.leaf, .private_key_file = trusted.private_key});
  auto client = weave::TlsContext::client({.ca_file = trusted.ca});
  auto wrong_trust = weave::TlsContext::client({.ca_file = untrusted.ca});
  REQUIRE((server && client && wrong_trust));
  if (!server || !client || !wrong_trust) {
    return;
  }
  const std::array realms{false, true};
  const std::array failures{AuthFailure::rejected, AuthFailure::dropped, AuthFailure::timeout};
  for (auto data_realm : realms) {
    for (auto failure : failures) {
      run(credential_failure(data_realm, failure, *server, *client));
    }
    run(credential_failure(data_realm, AuthFailure::untrusted, *server, *wrong_trust));
  }
}

TEST_CASE("Redis Sentinel validates both credential policies before contacting any endpoint")
{
  auto ctx = weave::Context::create();
  REQUIRE(ctx);
  if (!ctx) {
    return;
  }
  std::vector<weave::redis::SentinelOptions> cases(7);
  for (auto &options : cases) {
    options.service = "shipping";
    options.sentinel.plaintext = true;
    options.connection.plaintext = true;
  }
  cases[0].service.clear();
  cases[1].sentinels.clear();
  cases[2].sentinel.database = 1;
  cases[3].max_sentinels = 0;
  cases[4].retry_interval = 0ms;
  cases[5].sentinel.password = "private";
  cases[6].connection.password = "private";
  for (std::size_t index = 0; index < cases.size(); ++index) {
    auto result = ctx->run(weave::redis::Sentinel::connect(std::move(cases[index])));
    CHECK_FALSE(result);
    if (!result) {
      CHECK(result.error() == (index < 5 ? ClientError::invalid_options : ClientError::tls_required));
    }
  }
  CHECK(ctx->metrics().submitted == 0);
}

static weave::Task<void> slow_source()
{
  auto slow = co_await weave::tcp::listen("127.0.0.1", 0);
  auto fast = co_await weave::tcp::listen("127.0.0.1", 0);
  auto data = co_await weave::tcp::listen("127.0.0.1", 0);

  auto first = [&]() -> weave::Task<void> {
    auto socket = co_await slow.accept();
    Peer peer{socket};
    std::vector<std::string> request{"SENTINEL", "GET-MASTER-ADDR-BY-NAME", "shipping"};
    co_await peer.expect(std::move(request));
    co_await peer.eof();
  };

  auto second = [&]() -> weave::Task<void> {
    auto socket = co_await fast.accept();
    Peer peer{socket};
    co_await lookup(peer, primary_reply(data.local_port()));
    co_await peer.eof();
  };

  auto database = [&]() -> weave::Task<void> {
    auto socket = co_await data.accept();
    Peer peer{socket};
    co_await peer.expect({"SELECT", "5"});
    co_await peer.send("+OK\r\n");

    co_await peer.expect({"ROLE"});
    co_await peer.send(role_reply(true));

    co_await peer.expect({"GET", "key"});
    co_await peer.send(bulk("database-five"));
    co_await peer.eof();
  };

  auto client = [&]() -> weave::Task<void> {
    weave::redis::SentinelOptions options{
      .sentinels = {{"127.0.0.1", slow.local_port()}, {"127.0.0.1", fast.local_port()}},
      .service = "shipping"};
    options.sentinel.plaintext = true;
    options.sentinel.connect_timeout = 100ms;
    options.connection.plaintext = true;
    options.connection.database = 5;
    auto client = co_await weave::redis::Sentinel::connect(options);
    auto sources = client.sentinels();
    REQUIRE(sources);
    if (sources) {
      CHECK(sources->front().port == fast.local_port());
    }
    CHECK(co_await client.get("key") == "database-five");
    co_await client.disconnect();
  };

  co_await weave::when_all(first(), second(), database(), client());
}

TEST_CASE("Redis Sentinel skips a timed-out read-only lookup and applies the selected data database before ROLE")
{
  run(slow_source());
}

static weave::Task<void> stale_deadline()
{
  auto sentinel = co_await weave::tcp::listen("127.0.0.1", 0);
  auto data = co_await weave::tcp::listen("127.0.0.1", 0);
  unsigned queries = 0;

  auto body = [&](weave::TaskScope &children) -> weave::Task<void> {
    auto controller = [&]() -> weave::Task<void> {
      for (;;) {
        auto socket = co_await sentinel.accept();
        Peer peer{socket};
        co_await lookup(peer, primary_reply(data.local_port()));
        ++queries;
        co_await peer.eof();
      }
    };

    auto replica = [&]() -> weave::Task<void> {
      for (;;) {
        auto socket = co_await data.accept();
        Peer peer{socket};
        co_await peer.expect({"ROLE"});
        co_await peer.send(role_reply(false));
        co_await peer.eof();
      }
    };

    auto client = [&]() -> weave::Task<void> {
      weave::redis::SentinelOptions options{.sentinels = {{"127.0.0.1", sentinel.local_port()}}, .service = "shipping"};
      options.sentinel.plaintext = true;
      options.connection.plaintext = true;
      options.discovery_timeout = 100ms;
      options.retry_interval = 10ms;
      auto result = co_await weave::as_result(weave::redis::Sentinel::connect(options));
      CHECK_FALSE(result);
      if (!result) {
        CHECK(result.error() == std::errc::timed_out);
      }
      children.cancel();
    };

    co_await weave::when_all(controller(), replica(), client());
  };
  static_cast<void>(co_await weave::as_result(weave::scope(body)));
  CHECK(queries != 0);
}

TEST_CASE("Redis Sentinel's global discovery deadline bounds repeated stale-primary rounds")
{
  run(stale_deadline());
}

TEST_CASE("Redis blocking Sentinel uses the same verified-primary engine without a helper thread")
{
  std::promise<std::pair<weave::u16, weave::u16>> ready;
  auto ports = ready.get_future();
  std::optional<weave::Error> error;
  std::jthread server([&] {
    auto ctx = weave::Context::create();
    if (!ctx) {
      ready.set_value({0, 0});
      return;
    }
    auto sentinel = weave::tcp::listen(*ctx, "127.0.0.1", 0);
    auto database = weave::tcp::listen(*ctx, "127.0.0.1", 0);
    if (!sentinel || !database) {
      ready.set_value({0, 0});
      return;
    }
    ready.set_value({sentinel->local_port(), database->local_port()});

    auto controller = [&]() -> weave::Task<void> {
      for (unsigned attempt = 0; attempt < 2; ++attempt) {
        auto socket = co_await sentinel->accept();
        Peer peer{socket};
        co_await lookup(peer, primary_reply(database->local_port()));
        co_await peer.eof();
      }
    };

    auto data = [&]() -> weave::Task<void> {
      {
        auto socket = co_await database->accept();
        Peer peer{socket};
        co_await peer.expect({"ROLE"});
        co_await peer.send(role_reply(true));

        co_await peer.expect({"SET", "key", "value"});
        co_await peer.send("+OK\r\n");

        co_await peer.expect({"GET", "key"});
        co_await peer.send(bulk("value"));

        co_await peer.expect({"HGETALL", "hash"});
        co_await peer.send(array({bulk("field"), bulk("value")}));
        co_await peer.eof();
      }

      auto socket = co_await database->accept();
      Peer peer{socket};
      co_await peer.expect({"ROLE"});
      co_await peer.send(role_reply(true));

      co_await peer.expect({"PING"});
      co_await peer.send("+PONG\r\n");
      co_await peer.eof();
    };

    auto result = ctx->run(weave::timeout(10s, weave::when_all(controller(), data())));
    if (!result) {
      error = result.error();
    }
  });
  const auto selected = ports.get();
  REQUIRE((selected.first && selected.second));
  if (!selected.first || !selected.second) {
    return;
  }
  weave::redis::SentinelOptions options{.sentinels = {{"127.0.0.1", selected.first}}, .service = "shipping"};
  options.sentinel.plaintext = true;
  options.connection.plaintext = true;
  auto client = weave::redis::BlockingSentinel::connect(options);
  REQUIRE(client);
  if (!client) {
    return;
  }
  CHECK(client->set("key", "value"));
  auto value = client->get("key");
  CHECK((value && *value == "value"));
  auto fields = client->hgetall("hash");
  REQUIRE((fields && fields->size() == 1));
  if (fields && fields->size() == 1) {
    CHECK(fields->front().second == "value");
  }
  auto primary = client->primary();
  CHECK((primary && *primary && (*primary)->port == selected.second));
  auto sources = client->sentinels();
  CHECK((sources && sources->size() == 1));
  auto pushes = client->take_push();
  CHECK((pushes && !*pushes));
  CHECK(client->refresh());
  CHECK(client->ping());
  auto diagnostic = client->last_failure();
  CHECK((diagnostic && !*diagnostic));
  CHECK(client->disconnect());
  CHECK_FALSE(client->open());
  CHECK(client->close());
  server.join();
  CHECK_FALSE(error);
}

std::vector<weave::Task<void>> redis_test::sentinel_scenarios()
{
  std::vector<weave::Task<void>> tasks;
  tasks.reserve(6);
  tasks.push_back(families(Protocol::resp2, Protocol::resp3));
  tasks.push_back(failover(false));
  tasks.push_back(stale_primary(true));
  tasks.push_back(cancellation(0));
  tasks.push_back(cancellation(1));
  tasks.push_back(cancellation(2));

  return tasks;
}
