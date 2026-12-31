#define DOCTEST_CONFIG_IMPLEMENT
#include "peer.hpp"
#include "tls_certificates.hpp"
#include "scenarios.hpp"
#include <cstdlib>

using weave::redis::ClientError;
using weave::redis::Pool;
using weave::redis::Protocol;

template <class S>
static weave::Task<void> setup(Peer<S> &peer, Protocol protocol, bool authenticate = false, bool select = false)
{
  if (authenticate) {
    std::vector<std::string> auth{"AUTH", "app", "owned-secret"};
    co_await peer.expect(std::move(auth));
    co_await peer.send("+OK\r\n");
  }
  if (protocol == Protocol::resp3) {
    co_await peer.expect({"HELLO", "3"});
    co_await peer.send("%1\r\n+proto\r\n:3\r\n");
  }
  if (select) {
    co_await peer.expect({"SELECT", "5"});
    co_await peer.send("+OK\r\n");
  }
}

static weave::Task<void> reuse(
  Protocol protocol,
  const weave::TlsContext *server_tls = nullptr,
  const weave::TlsContext *client_tls = nullptr)
{
  auto listener = co_await weave::tcp::listen("127.0.0.1", 0);

  auto transcript = [&](auto &stream) -> weave::Task<void> {
    Peer peer{stream};
    co_await setup(peer, protocol, client_tls != nullptr, true);
    co_await peer.expect({"SELECT", "9"});
    if (protocol == Protocol::resp3) {
      co_await peer.send(">2\r\n+notice\r\n+old-tenant\r\n+OK\r\n");
    } else {
      co_await peer.send("+OK\r\n");
    }

    co_await peer.expect({"WATCH", "key"});
    co_await peer.send("+OK\r\n");

    co_await peer.expect({"MULTI"});
    co_await peer.send("+OK\r\n");

    co_await peer.expect({"SET", "key", "discarded-transaction"});
    co_await peer.send("+QUEUED\r\n");

    co_await peer.expect({"RESET"});
    co_await peer.send("+RESET\r\n", true);
    co_await setup(peer, protocol, client_tls != nullptr, true);
    co_await peer.expect({"PING"});
    co_await peer.send("+PONG\r\n");

    co_await peer.expect({"HGETALL", "hash"});
    co_await peer.send(
      protocol == Protocol::resp3 ? "%1\r\n+field\r\n+fresh\r\n" : "*2\r\n$5\r\nfield\r\n$5\r\nfresh\r\n");
    co_await peer.eof();
  };

  auto server = [&]() -> weave::Task<void> {
    auto socket = co_await listener.accept();
    if (server_tls) {
      auto stream = co_await weave::tls::server(std::move(socket), *server_tls);
      co_await transcript(stream);
    } else {
      co_await transcript(socket);
    }
  };

  auto client = [&]() -> weave::Task<void> {
    weave::redis::Options options{
      .port = listener.local_port(),
      .database = 5,
      .plaintext = !client_tls,
      .protocol = protocol};
    if (client_tls) {
      options.tls = *client_tls;
      options.user = "app";
      options.password = "owned-secret";
    }
    auto deferred = Pool::create(options, {.max_connections = 1});
    options.host = "invalid.example";
    options.user = "changed";
    options.password = "changed";
    auto pool = co_await std::move(deferred);
    CHECK(pool.stats().idle == 1);
    {
      auto lease = co_await pool.acquire();
      CHECK(pool.stats().borrowed == 1);

      auto blocked = co_await weave::as_result(lease->execute({"RESET"}));
      CHECK_FALSE(blocked);
      if (!blocked) {
        CHECK(blocked.error() == ClientError::unsupported);
      }
      co_await lease->execute({"SELECT", "9"});
      co_await lease->execute({"WATCH", "key"});
      co_await lease->execute({"MULTI"});
      co_await lease->execute({"SET", "key", "discarded-transaction"});
    }
    CHECK(pool.stats().idle == 1);

    auto second = co_await pool.acquire();
    auto deferred_ping = second->ping();
    auto moved = std::move(second);
    {
      auto dropped = moved->get("never-written");
    }
    auto push = moved->take_push();
    CHECK((push && !*push));
    auto failure = moved->last_failure();
    CHECK((failure && !*failure));
    co_await std::move(deferred_ping);
    auto fields = co_await moved->hgetall("hash");
    CHECK((fields == weave::redis::Fields{{"field", "fresh"}}));
    CHECK(pool.stats().created == 1);
    co_await moved->disconnect();
    moved.release();
    CHECK(pool.stats().discarded == 1);
    CHECK(pool.stats().borrowed == 0);
    CHECK(pool.stats().idle == 0);
    pool.close();
  };

  co_await weave::when_all(server(), client());
}

TEST_CASE("Redis pool resets transactions, WATCH, database, RESP, authentication and retained pushes before reuse")
{
  fixture::Certificates identity;
  auto server = weave::TlsContext::server(
    {.certificate_file = identity.leaf, .private_key_file = identity.private_key});
  auto client = weave::TlsContext::client({.ca_file = identity.ca});
  REQUIRE((server && client));
  if (!server || !client) {
    return;
  }
  const std::array protocols{Protocol::resp2, Protocol::resp3};
  for (auto protocol : protocols) {
    run(reuse(protocol));
    run(reuse(protocol, &*server, &*client));
  }
}

static weave::Task<void> ping_server(weave::TcpStream socket)
{
  Peer peer{socket};
  for (;;) {
    auto first = co_await weave::as_result(peer.line());
    if (!first) {
      co_return;
    }
    CHECK(*first == "*1");

    auto size = co_await peer.line();
    auto command = co_await peer.line();
    if (command == "RESET") {
      CHECK(size == "$5");
      co_await peer.send("+RESET\r\n");
    } else {
      CHECK(command == "PING");
      CHECK(size == "$4");
      co_await peer.send("+PONG\r\n");
    }
  }
}

static weave::Task<void> wait_pending(Pool &pool)
{
  while (pool.stats().pending == 0) {
    co_await weave::sleep_for(1ms);
  }
}

static weave::Task<void> capacity(bool expire)
{
  auto listener = co_await weave::tcp::listen("127.0.0.1", 0);

  auto server_body = [&](weave::TaskScope &children) -> weave::Task<void> {
    std::vector<weave::JoinHandle<void>> jobs;
    for (std::size_t index = 0; index < 2; ++index) {
      auto socket = co_await listener.accept();
      auto job = children.spawn(ping_server(std::move(socket)));
      if (!job) {
        co_await weave::fail(job.error());
      }
      jobs.push_back(std::move(*job));
    }
    for (auto &job : jobs) {
      co_await std::move(job);
    }
  };

  auto client = [&]() -> weave::Task<void> {
    auto pool = co_await Pool::create(
      {.port = listener.local_port(), .plaintext = true},
      {.max_connections = 2, .acquire_timeout = 500ms});
    {
      auto first = co_await pool.acquire();
      auto second = co_await pool.acquire();
    }

    auto borrower = [&]() -> weave::Task<void> {
      auto lease = co_await pool.acquire();
      co_await lease->ping();
      co_await weave::sleep_for(1ms);
    };

    auto work = [&](weave::TaskScope &children) -> weave::Task<void> {
      std::vector<weave::JoinHandle<void>> jobs;
      for (std::size_t index = 0; index < 16; ++index) {
        auto job = children.spawn(borrower());
        if (!job) {
          co_await weave::fail(job.error());
        }
        jobs.push_back(std::move(*job));
      }
      for (auto &job : jobs) {
        co_await std::move(job);
      }
    };

    co_await weave::scope(work);
    CHECK(pool.stats().created == 2);
    CHECK(pool.stats().idle == 2);
    CHECK(pool.stats().pending == 0);

    auto first = co_await pool.acquire();
    auto second = co_await pool.acquire();
    if (expire) {
      auto timed = co_await weave::as_result(pool.acquire());
      CHECK_FALSE(timed);
      if (!timed) {
        CHECK(timed.error() == std::errc::timed_out);
      }
      CHECK(pool.stats().pending == 0);
    }

    auto cancel = [&](weave::TaskScope &children) -> weave::Task<void> {
      auto job = children.spawn(pool.acquire());
      if (!job) {
        co_await weave::fail(job.error());
      }
      co_await wait_pending(pool);
      job->cancel();
      auto cancelled = co_await weave::as_result(std::move(*job));
      CHECK_FALSE(cancelled);
      if (!cancelled) {
        CHECK(cancelled.error() == std::errc::operation_canceled);
      }
    };

    auto cancelled_scope = co_await weave::as_result(weave::scope(cancel));
    CHECK_FALSE(cancelled_scope);
    if (!cancelled_scope) {
      CHECK(cancelled_scope.error() == std::errc::operation_canceled);
    }
    CHECK(pool.stats().pending == 0);

    auto close = [&](weave::TaskScope &children) -> weave::Task<void> {
      auto job = children.spawn(pool.acquire());
      if (!job) {
        co_await weave::fail(job.error());
      }
      co_await wait_pending(pool);
      pool.close();
      auto closed = co_await weave::as_result(std::move(*job));
      CHECK_FALSE(closed);
      if (!closed) {
        CHECK(closed.error() == ClientError::closed);
      }
    };

    auto closed_scope = co_await weave::as_result(weave::scope(close));
    CHECK_FALSE(closed_scope);
    if (!closed_scope) {
      CHECK(closed_scope.error() == ClientError::closed);
    }
    co_await first->ping();
    co_await second->ping();
    first.release();
    second.release();
    CHECK(pool.stats().closed);
    CHECK(pool.stats().borrowed == 0);
    CHECK(pool.stats().pending == 0);
    CHECK(pool.stats().discarded == 2);
  };

  co_await weave::when_all(weave::scope(server_body), client());
}

TEST_CASE("Redis pool bounds admission, drains wait cancellation and wakes waiters without revoking current leases")
{
  run(capacity(true));
}

static weave::Task<void> direct()
{
  auto listener = co_await weave::tcp::listen("127.0.0.1", 0);

  auto server = [&]() -> weave::Task<void> {
    auto socket = co_await listener.accept();
    Peer peer{socket};
    co_await peer.expect({"SET", "key", "value"});
    co_await peer.send("+OK\r\n");
    // Typed commands leave nothing to reset.
    co_await peer.expect({"GET", "key"});
    co_await peer.send("$5\r\nvalue\r\n");
    co_await peer.expect({"INCRBY", "key", "1"});
    co_await peer.send("-ERR not an integer\r\n");
    co_await peer.expect({"SELECT", "9"});
    co_await peer.send("+OK\r\n");
    // A raw command might have changed the session.
    co_await peer.expect({"RESET"});
    co_await peer.send("+RESET\r\n");
    co_await peer.expect({"HSET", "hash", "field", "1"});
    co_await peer.send(":1\r\n");
    co_await peer.eof();
  };

  auto client = [&]() -> weave::Task<void> {
    auto pool = co_await Pool::create(
      "redis://127.0.0.1:" + std::to_string(listener.local_port()),
      {.max_connections = 1});
    std::string key = "key";
    auto pending = pool.set(key, "value");
    key = "changed";
    co_await std::move(pending);
    CHECK(co_await pool.get("key") == "value");
    auto failed = co_await weave::as_result(pool.increment("key"));
    CHECK((!failed && failed.error() == ClientError::server_error));
    co_await pool.execute({"SELECT", "9"});
    CHECK(co_await pool.hset("hash", {{"field", "1"}}) == 1);
    CHECK(pool.stats().created == 1);
    CHECK(pool.stats().idle == 1);
    pool.close();
  };

  co_await weave::when_all(server(), client());
}

TEST_CASE("Redis pools run commands directly and reset only after raw ones")
{
  run(direct());
}

static weave::Task<void> expiry(bool lifetime)
{
  auto listener = co_await weave::tcp::listen("127.0.0.1", 0);

  auto server = [&]() -> weave::Task<void> {
    {
      auto socket = co_await listener.accept();
      Peer peer{socket};
      co_await peer.eof();
    }

    auto socket = co_await listener.accept();
    Peer peer{socket};
    co_await peer.expect({"PING"});
    co_await peer.send("+PONG\r\n");
    co_await peer.eof();
  };

  auto client = [&]() -> weave::Task<void> {
    weave::redis::PoolOptions limits{
      .max_connections = 1,
      .idle_timeout = lifetime ? 0ms : 1ms,
      .max_lifetime = lifetime ? 1ms : 0ms};
    auto pool = co_await Pool::create({.port = listener.local_port(), .plaintext = true}, limits);
    co_await weave::sleep_for(5ms);
    auto lease = co_await pool.acquire();
    CHECK(pool.stats().created == 2);
    CHECK(pool.stats().discarded == 1);
    co_await lease->ping();
    lease.discard();
    CHECK(pool.stats().discarded == 2);
    CHECK(pool.stats().idle == 0);
  };

  co_await weave::when_all(server(), client());
}

TEST_CASE("Redis pool expires idle and lifetime-limited transports before refunding replacement capacity")
{
  run(expiry(false));
  run(expiry(true));
}

static weave::Task<void> deferred()
{
  std::optional<weave::Task<weave::redis::PooledConnection>> acquisition;
  {
    auto pool = co_await Pool::create({.plaintext = true}, {.min_connections = 0});
    {
      auto dropped = pool.acquire();
      CHECK(pool.stats().pending == 0);
    }
    acquisition.emplace(pool.acquire());
    auto moved = std::move(pool);
    CHECK(moved.stats().pending == 0);
  }

  auto rejected = co_await weave::as_result(std::move(*acquisition));
  CHECK_FALSE(rejected);
  if (!rejected) {
    CHECK(rejected.error() == ClientError::closed);
  }

  auto idle = co_await Pool::create({.plaintext = true}, {.min_connections = 0});

  auto unstarted = [&](weave::TaskScope &children) -> weave::Task<void> {
    children.cancel();
    auto job = children.spawn(idle.acquire());
    if (!job) {
      co_await weave::fail(job.error());
    }
    static_cast<void>(co_await weave::as_result(children.join()));
  };

  auto cancelled = co_await weave::as_result(weave::scope(unstarted));
  CHECK_FALSE(cancelled);
  if (!cancelled) {
    CHECK(cancelled.error() == std::errc::operation_canceled);
  }
  CHECK(idle.stats().pending == 0);
  CHECK(idle.stats().created == 0);
}

TEST_CASE("Redis pool retains deferred acquisition state after handle movement and destruction without starting I/O")
{
  auto ctx = weave::Context::create();
  REQUIRE(ctx);
  if (!ctx) {
    return;
  }
  CHECK(ctx->run(deferred()));
  CHECK(ctx->metrics().submitted == 0);
}

TEST_CASE("Redis pool validates connection security and limits even with zero prewarmed connections")
{
  auto ctx = weave::Context::create();
  REQUIRE(ctx);
  if (!ctx) {
    return;
  }
  const std::vector<weave::redis::PoolOptions> limits{
    {.max_connections = 0, .min_connections = 0},
    {.max_connections = 65537},
    {.max_connections = 1, .min_connections = 2},
    {.acquire_timeout = 0ms},
    {.idle_timeout = -1ms},
    {.max_lifetime = -1ms}};
  for (auto policy : limits) {
    auto result = ctx->run(Pool::create({.plaintext = true}, policy));
    CHECK_FALSE(result);
    if (!result) {
      CHECK(result.error() == std::errc::invalid_argument);
    }
  }
  auto insecure = ctx->run(Pool::create({.password = "secret", .plaintext = true}, {.min_connections = 0}));
  CHECK_FALSE(insecure);
  if (!insecure) {
    CHECK(insecure.error() == ClientError::tls_required);
  }
  auto invalid = ctx->run(Pool::create({.port = 0, .plaintext = true}, {.min_connections = 0}));
  CHECK_FALSE(invalid);
  if (!invalid) {
    CHECK(invalid.error() == ClientError::invalid_options);
  }
  CHECK(ctx->metrics().submitted == 0);
}

enum class ResetFailure {
  rejected,
  malformed,
  dropped,
  deadline,
  authentication,
  negotiation,
  selection
};

static weave::Task<void> reset_failure(
  ResetFailure failure,
  const weave::TlsContext *server_tls = nullptr,
  const weave::TlsContext *client_tls = nullptr)
{
  auto listener = co_await weave::tcp::listen("127.0.0.1", 0);

  auto failed = [&](auto &stream) -> weave::Task<void> {
    Peer peer{stream};
    co_await setup(peer, Protocol::resp3, client_tls != nullptr, true);
    co_await peer.expect({"PING"});
    co_await peer.send("-ERR old-tenant-diagnostic\r\n");

    co_await peer.expect({"RESET"});
    if (failure == ResetFailure::dropped) {
      CHECK(stream.close());
      co_return;
    }
    if (failure == ResetFailure::deadline) {
      co_await peer.eof();
      co_return;
    }
    if (failure == ResetFailure::rejected) {
      co_await peer.send("-NOPERM reset denied\r\n");
    } else if (failure == ResetFailure::malformed) {
      co_await peer.send("+OK\r\n");
    } else {
      co_await peer.send("+RESET\r\n");
      if (failure == ResetFailure::authentication) {
        std::vector<std::string> auth{"AUTH", "app", "owned-secret"};
        co_await peer.expect(std::move(auth));
        co_await peer.send("-WRONGPASS no longer authorized\r\n");
      } else {
        co_await peer.expect({"HELLO", "3"});
        co_await peer.send(failure == ResetFailure::negotiation ? "%0\r\n" : "%1\r\n+proto\r\n:3\r\n");
        if (failure == ResetFailure::selection) {
          co_await peer.expect({"SELECT", "5"});
          co_await peer.send("-ERR database unavailable\r\n");
        }
      }
    }
    co_await peer.eof();
  };

  auto recovered = [&](auto &stream) -> weave::Task<void> {
    Peer peer{stream};
    co_await setup(peer, Protocol::resp3, client_tls != nullptr, true);
    co_await peer.expect({"SET", "key", "explicit-next-call"});
    co_await peer.send("+OK\r\n");
    co_await peer.eof();
  };

  auto server = [&]() -> weave::Task<void> {
    {
      auto socket = co_await listener.accept();
      if (server_tls) {
        auto stream = co_await weave::tls::server(std::move(socket), *server_tls);
        co_await failed(stream);
      } else {
        co_await failed(socket);
      }
    }

    auto socket = co_await listener.accept();
    if (server_tls) {
      auto stream = co_await weave::tls::server(std::move(socket), *server_tls);
      co_await recovered(stream);
    } else {
      co_await recovered(socket);
    }
  };

  auto client = [&]() -> weave::Task<void> {
    weave::redis::Options options{
      .port = listener.local_port(),
      .database = 5,
      .plaintext = !client_tls,
      .protocol = Protocol::resp3,
      .connect_timeout = 300ms};
    if (client_tls) {
      options.tls = *client_tls;
      options.user = "app";
      options.password = "owned-secret";
    }

    auto pool = co_await Pool::create(options, {.max_connections = 1});
    {
      auto lease = co_await pool.acquire();
      auto old_error = co_await weave::as_result(lease->ping());
      CHECK_FALSE(old_error);
      auto diagnostic = lease->last_failure();
      CHECK((diagnostic && *diagnostic && (*diagnostic)->message == "ERR old-tenant-diagnostic"));
    }

    auto result = co_await weave::as_result(pool.acquire());
    CHECK_FALSE(result);
    if (!result) {
      if (failure == ResetFailure::deadline) {
        CHECK(result.error() == std::errc::timed_out);
      } else if (failure == ResetFailure::malformed || failure == ResetFailure::negotiation) {
        CHECK(result.error() == ClientError::protocol);
      } else if (failure != ResetFailure::dropped) {
        CHECK(result.error() == ClientError::server_error);
      }
    }
    CHECK(pool.stats().pending == 0);
    CHECK(pool.stats().borrowed == 0);
    CHECK(pool.stats().idle == 0);
    CHECK(pool.stats().discarded == 1);
    CHECK(pool.stats().created == 1);

    auto next = co_await pool.acquire();
    CHECK(pool.stats().created == 2);
    co_await next->set("key", "explicit-next-call");
    next.discard();
  };

  co_await weave::when_all(server(), client());
}

TEST_CASE("Redis pool retires failed RESET, AUTH, HELLO and SELECT without retrying the failed acquisition")
{
  const std::array failures{
    ResetFailure::rejected,
    ResetFailure::malformed,
    ResetFailure::dropped,
    ResetFailure::deadline,
    ResetFailure::negotiation,
    ResetFailure::selection};
  for (auto failure : failures) {
    run(reset_failure(failure));
  }
  fixture::Certificates identity;
  auto server = weave::TlsContext::server(
    {.certificate_file = identity.leaf, .private_key_file = identity.private_key});
  auto client = weave::TlsContext::client({.ca_file = identity.ca});
  REQUIRE((server && client));
  if (server && client) {
    run(reset_failure(ResetFailure::authentication, &*server, &*client));
  }
}

static weave::Task<void> uncertain_write()
{
  auto listener = co_await weave::tcp::listen("127.0.0.1", 0);

  auto server = [&]() -> weave::Task<void> {
    {
      auto socket = co_await listener.accept();
      Peer peer{socket};
      co_await peer.expect({"SET", "key", "uncertain"});
      CHECK(socket.close());
    }

    auto socket = co_await listener.accept();
    Peer peer{socket};
    co_await peer.expect({"SET", "key", "explicit-next-call"});
    co_await peer.send("+OK\r\n");
    co_await peer.eof();
  };

  auto client = [&]() -> weave::Task<void> {
    auto pool = co_await Pool::create({.port = listener.local_port(), .plaintext = true}, {.max_connections = 1});
    {
      auto lease = co_await pool.acquire();
      auto result = co_await weave::as_result(lease->set("key", "uncertain"));
      CHECK_FALSE(result);
    }
    CHECK(pool.stats().discarded == 1);

    auto next = co_await pool.acquire();
    co_await next->set("key", "explicit-next-call");
    next.discard();
  };

  co_await weave::when_all(server(), client());
}

TEST_CASE("Redis pool replaces a retired transport only for a later explicit acquisition and never replays mutations")
{
  run(uncertain_write());
}

static weave::Task<void> cancellation(unsigned phase)
{
  auto listener = co_await weave::tcp::listen("127.0.0.1", 0);
  weave::Channel<int> ready{1};

  auto server = [&]() -> weave::Task<void> {
    {
      auto socket = co_await listener.accept();
      Peer peer{socket};
      if (phase == 0) {
        co_await peer.expect({"HELLO", "3"});
      } else {
        co_await setup(peer, Protocol::resp3);
        if (phase == 1) {
          co_await peer.expect({"RESET"});
        } else {
          co_await peer.expect({"SET", "key", "uncertain"});
        }
      }
      co_await ready.send(1);
      co_await peer.eof();
    }

    auto socket = co_await listener.accept();
    Peer peer{socket};
    co_await setup(peer, Protocol::resp3);
    co_await peer.expect({"PING"});
    co_await peer.send("+PONG\r\n");
    co_await peer.eof();
  };

  auto client = [&]() -> weave::Task<void> {
    auto pool = co_await Pool::create(
      {.port = listener.local_port(), .plaintext = true, .protocol = Protocol::resp3},
      {.max_connections = 1, .min_connections = phase == 0 ? 0u : 1u});
    std::optional<weave::redis::PooledConnection> held;
    if (phase == 1) {
      auto lease = co_await pool.acquire();
    } else if (phase == 2) {
      held.emplace(co_await pool.acquire());
    }

    auto action = [&]() -> weave::Task<void> {
      if (phase == 2) {
        co_await (*held)->set("key", "uncertain");
      } else {
        auto lease = co_await pool.acquire();
      }
    };

    auto body = [&](weave::TaskScope &children) -> weave::Task<void> {
      auto job = children.spawn(action());
      if (!job) {
        co_await weave::fail(job.error());
      }
      co_await ready.receive();
      children.cancel();
      static_cast<void>(co_await weave::as_result(children.join()));
    };

    auto stopped = co_await weave::as_result(weave::scope(body));
    CHECK_FALSE(stopped);
    if (!stopped) {
      CHECK(stopped.error() == std::errc::operation_canceled);
    }
    held.reset();
    CHECK(pool.stats().pending == 0);
    CHECK(pool.stats().borrowed == 0);
    CHECK(pool.stats().idle == 0);
    CHECK(pool.stats().discarded == (phase == 0 ? 0 : 1));

    auto next = co_await pool.acquire();
    co_await next->ping();
    next.discard();
  };

  co_await weave::when_all(server(), client());
}

TEST_CASE("Redis pool drains cancellation during connection, reset and application I/O before returning capacity")
{
  for (unsigned phase = 0; phase < 3; ++phase) {
    run(cancellation(phase));
  }
}

static weave::Task<void> close_during_setup()
{
  auto listener = co_await weave::tcp::listen("127.0.0.1", 0);
  weave::Channel<int> ready{1};
  weave::Channel<int> proceed{1};

  auto server = [&]() -> weave::Task<void> {
    auto socket = co_await listener.accept();
    Peer peer{socket};
    co_await peer.expect({"HELLO", "3"});
    co_await ready.send(1);
    co_await proceed.receive();
    co_await peer.send("%1\r\n+proto\r\n:3\r\n");
    co_await peer.eof();
  };

  auto client = [&]() -> weave::Task<void> {
    auto pool = co_await Pool::create(
      {.port = listener.local_port(), .plaintext = true, .protocol = Protocol::resp3},
      {.min_connections = 0});

    auto body = [&](weave::TaskScope &children) -> weave::Task<void> {
      auto job = children.spawn(pool.acquire());
      if (!job) {
        co_await weave::fail(job.error());
      }
      co_await ready.receive();
      pool.close();
      co_await proceed.send(1);
      auto result = co_await weave::as_result(std::move(*job));
      CHECK_FALSE(result);
      if (!result) {
        CHECK(result.error() == ClientError::closed);
      }
    };

    auto closed = co_await weave::as_result(weave::scope(body));
    CHECK_FALSE(closed);
    if (!closed) {
      CHECK(closed.error() == ClientError::closed);
    }
    CHECK(pool.stats().pending == 0);
    CHECK(pool.stats().idle == 0);
    CHECK(pool.stats().borrowed == 0);
    CHECK(pool.stats().created == 1);
    CHECK(pool.stats().discarded == 1);
  };

  co_await weave::when_all(server(), client());
}

TEST_CASE("Redis pool close does not publish an acquisition that was already connecting")
{
  run(close_during_setup());
}

static weave::Task<void> prewarm_failure()
{
  auto listener = co_await weave::tcp::listen("127.0.0.1", 0);

  auto server = [&]() -> weave::Task<void> {
    auto first = co_await listener.accept();
    Peer warm{first};
    co_await setup(warm, Protocol::resp3);
    auto second = co_await listener.accept();
    Peer rejected{second};
    co_await rejected.expect({"HELLO", "3"});
    co_await rejected.send("-NOPERM negotiation denied\r\n");
    co_await rejected.eof();
    co_await warm.eof();
  };

  auto client = [&]() -> weave::Task<void> {
    auto result = co_await weave::as_result(
      Pool::create(
        {.port = listener.local_port(), .plaintext = true, .protocol = Protocol::resp3},
        {.max_connections = 2, .min_connections = 2}));
    CHECK_FALSE(result);
    if (!result) {
      CHECK(result.error() == ClientError::server_error);
    }
  };

  co_await weave::when_all(server(), client());
}

TEST_CASE("Redis pool closes already prewarmed sessions when a later startup fails")
{
  run(prewarm_failure());
}

std::vector<weave::Task<void>> redis_test::pool_scenarios()
{
  std::vector<weave::Task<void>> tasks;
  tasks.reserve(5);
  tasks.push_back(capacity(false)); // One Context run waits out the deadline.
  tasks.push_back(reuse(Protocol::resp3));
  tasks.push_back(close_during_setup());
  tasks.push_back(cancellation(1));
  tasks.push_back(uncertain_write());

  return tasks;
}

static weave::Task<void> contract(std::string_view mode)
{
  auto listener = co_await weave::tcp::listen("127.0.0.1", 0);
  auto pool = co_await Pool::create({.port = listener.local_port(), .plaintext = true});
  auto lease = co_await pool.acquire();
  if (mode == "move") {
    auto escaped = std::move(*lease);
  } else if (mode == "release") {
    auto borrowed = lease->ping();
    lease.release();
  } else if (mode == "discard") {
    auto borrowed = lease->ping();
    lease.discard();
  } else if (mode == "destroy") {
    auto borrowed = lease->ping();
    {
      auto moved = std::move(lease);
    }
  }
}

int main(int argc, char **argv)
{
#if defined(_MSC_VER)
  _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
#endif
  if (argc == 2 && std::string_view{argv[1]}.starts_with("--pool-contract=")) {
    const auto mode = std::string_view{argv[1]}.substr(16);
    auto first = weave::Context::create();
    if (!first) {
      return 2;
    }
    if (mode == "context") {
      auto pool = first->run(Pool::create({.plaintext = true}, {.min_connections = 0}));
      auto second = weave::Context::create();
      if (!pool || !second) {
        return 2;
      }
      auto wrong = second->run(pool->acquire());
      return wrong ? 0 : 2;
    }
    auto completed = first->run(contract(mode));
    return completed ? 0 : 2;
  }
  doctest::Context tests;
  tests.applyCommandLine(argc, argv);
  return tests.run();
}
