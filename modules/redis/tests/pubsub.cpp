#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "peer.hpp"
#include "tls_certificates.hpp"
#include <weave/timer.hpp>
#include "scenarios.hpp"
#include <future>
#include <thread>

using weave::redis::ClientError;
using weave::redis::Protocol;
using weave::redis::SubscriptionMode;

static std::string bulk(std::string_view text)
{
  return "$" + std::to_string(text.size()) + "\r\n" + std::string{text} + "\r\n";
}

static std::string frame(Protocol protocol, std::vector<std::string> fields)
{
  std::string wire = protocol == Protocol::resp3 ? ">" : "*";
  wire += std::to_string(fields.size()) + "\r\n";
  for (const auto &field : fields) {
    wire += field;
  }
  return wire;
}

static std::string command(SubscriptionMode mode, bool remove)
{
  switch (mode) {
  case SubscriptionMode::channels:
    return remove ? "UNSUBSCRIBE" : "SUBSCRIBE";
  case SubscriptionMode::patterns:
    return remove ? "PUNSUBSCRIBE" : "PSUBSCRIBE";
  case SubscriptionMode::sharded:
    return remove ? "SUNSUBSCRIBE" : "SSUBSCRIBE";
  }
  return {};
}

static std::string ack(
  Protocol protocol,
  SubscriptionMode mode,
  bool remove,
  std::optional<std::string> name,
  weave::i64 count)
{
  auto type = command(mode, remove);
  for (auto &letter : type) {
    letter = static_cast<char>(letter - 'A' + 'a');
  }
  const auto nil = protocol == Protocol::resp3 ? "_\r\n" : "$-1\r\n";
  return frame(protocol, {bulk(type), name ? bulk(*name) : nil, ":" + std::to_string(count) + "\r\n"});
}

static std::string message(Protocol protocol, SubscriptionMode mode, std::string name, std::string payload)
{
  if (mode == SubscriptionMode::patterns) {
    return frame(protocol, {bulk("pmessage"), bulk(name), bulk(name), bulk(payload)});
  }
  const auto type = mode == SubscriptionMode::sharded ? "smessage" : "message";
  return frame(protocol, {bulk(type), bulk(name), bulk(payload)});
}

template <class S>
static weave::Task<void> hello(Peer<S> &peer, Protocol protocol)
{
  if (protocol == Protocol::resp3) {
    co_await peer.expect({"HELLO", "3"});
    co_await peer.send("%1\r\n+proto\r\n:3\r\n");
  }
}

template <class S>
static weave::Task<void> serve(S &stream, Protocol protocol, SubscriptionMode mode)
{
  Peer peer{stream};
  co_await hello(peer, protocol);
  const auto add = command(mode, false);
  const auto remove = command(mode, true);
  const std::string binary{"a\0b", 3};
  std::vector<std::string> initial{add, "a", "a", ""};
  co_await peer.expect(std::move(initial));
  co_await peer.send(ack(protocol, mode, false, "a", 1), true);
  co_await peer.send(message(protocol, mode, "a", binary), true);
  co_await peer.send(ack(protocol, mode, false, "a", 1) + ack(protocol, mode, false, "", 2));
  co_await peer.send(message(protocol, mode, "", ""));

  co_await peer.expect({add, "b"});
  co_await peer.send(message(protocol, mode, "a", "before-add-ack") + ack(protocol, mode, false, "b", 3));
  std::vector<std::string> removals{remove, "a", "missing", "a"};
  co_await peer.expect(std::move(removals));
  co_await peer.send(ack(protocol, mode, true, "a", 2));
  co_await peer.send(message(protocol, mode, "b", "before-remove-ack"));
  co_await peer.send(ack(protocol, mode, true, "missing", 2) + ack(protocol, mode, true, "a", 2));

  co_await peer.expect({remove});
  // Unsubscribe-all has server-defined acknowledgement order, not the client's sorted inventory order.
  co_await peer.send(ack(protocol, mode, true, "b", 1) + ack(protocol, mode, true, "", 0));

  co_await peer.expect({remove});
  co_await peer.send(ack(protocol, mode, true, std::nullopt, 0));

  co_await peer.expect({add, "again"});
  co_await peer.send(ack(protocol, mode, false, "again", 1) + message(protocol, mode, "again", "last"));
  co_await peer.eof();
}

static void check_message(
  const std::optional<weave::redis::Message> &value,
  SubscriptionMode mode,
  std::string_view channel,
  std::string_view payload)
{
  REQUIRE(value);
  if (!value) {
    return;
  }
  CHECK(value->channel == channel);
  CHECK(value->payload == payload);
  CHECK(value->pattern.has_value() == (mode == SubscriptionMode::patterns));
  if (value->pattern) {
    CHECK(*value->pattern == channel);
  }
}

static weave::Task<void> precancel(weave::Task<std::optional<weave::redis::Message>> task)
{
  auto body = [&](weave::TaskScope &children) -> weave::Task<void> {
    children.cancel();
    auto job = children.spawn(std::move(task));
    REQUIRE(job);
    if (!job) {
      co_return;
    }
    static_cast<void>(co_await weave::as_result(children.join()));
  };

  auto result = co_await weave::as_result(weave::scope(body));
  CHECK_FALSE(result);
  if (!result) {
    CHECK(result.error() == std::errc::operation_canceled);
  }
}

static weave::Task<void> session(
  Protocol protocol,
  SubscriptionMode mode,
  const weave::TlsContext *server_tls = nullptr,
  const weave::TlsContext *client_tls = nullptr)
{
  auto listener = co_await weave::tcp::listen("127.0.0.1", 0);

  auto server = [&]() -> weave::Task<void> {
    auto socket = co_await listener.accept();
    if (server_tls) {
      auto stream = co_await weave::tls::server(std::move(socket), *server_tls);
      co_await serve(stream, protocol, mode);
    } else {
      co_await serve(socket, protocol, mode);
    }
  };

  auto client = [&]() -> weave::Task<void> {
    weave::redis::Options options{.port = listener.local_port(), .plaintext = !client_tls, .protocol = protocol};
    if (client_tls) {
      options.tls = *client_tls;
    }
    std::vector<std::string> initial{"a", "a", ""};
    auto subscription = co_await weave::redis::subscribe(std::move(options), std::move(initial), mode);
    co_await precancel(subscription.next());
    CHECK(subscription.open());
    auto queued = subscription.take_message();
    REQUIRE(queued);
    if (queued) {
      check_message(*queued, mode, "a", std::string_view{"a\0b", 3});
    }
    auto empty_queue = subscription.take_message();
    CHECK((empty_queue && !*empty_queue));
    check_message(co_await subscription.next(), mode, "", "");
    std::vector<std::string> names{"b"};
    auto deferred = subscription.subscribe(names);
    names[0] = "changed after call";
    co_await std::move(deferred);
    std::vector<std::string> removals{"a", "missing", "a"};
    co_await subscription.unsubscribe(std::move(removals));
    co_await subscription.unsubscribe();
    check_message(co_await subscription.next(), mode, "a", "before-add-ack");
    check_message(co_await subscription.next(), mode, "b", "before-remove-ack");
    CHECK_FALSE(co_await subscription.next());
    co_await subscription.unsubscribe();
    CHECK_FALSE(co_await subscription.next());
    co_await subscription.subscribe({"again"});
    check_message(co_await subscription.next(), mode, "again", "last");
    co_await subscription.disconnect();
    CHECK_FALSE(subscription.open());
  };

  co_await weave::when_all(server(), client());
}

TEST_CASE("Redis dedicated subscriptions preserve binary messages and every acknowledgement in RESP2 and RESP3")
{
  fixture::Certificates certificates;
  auto server = weave::TlsContext::server(
    {.certificate_file = certificates.leaf, .private_key_file = certificates.private_key});
  auto client = weave::TlsContext::client({.ca_file = certificates.ca});
  REQUIRE((server && client));
  if (!server || !client) {
    return;
  }
  const std::array modes{SubscriptionMode::channels, SubscriptionMode::patterns, SubscriptionMode::sharded};
  const std::array protocols{Protocol::resp2, Protocol::resp3};
  for (auto mode : modes) {
    for (auto protocol : protocols) {
      run(session(protocol, mode));
    }
  }
  run(session(Protocol::resp3, SubscriptionMode::channels, &*server, &*client));
}

static weave::Task<void> invalid_inputs(bool bytes)
{
  auto listener = co_await weave::tcp::listen("127.0.0.1", 0);

  auto server = [&]() -> weave::Task<void> {
    auto socket = co_await listener.accept();
    Peer peer{socket};
    co_await peer.expect({"SUBSCRIBE", "a"});
    co_await peer.send(ack(Protocol::resp2, SubscriptionMode::channels, false, "a", 1));
    co_await peer.eof();
  };

  auto client = [&]() -> weave::Task<void> {
    weave::redis::Options options{.port = listener.local_port(), .plaintext = true};
    options.max_arguments = 2;
    if (bytes) {
      options.max_subscription_bytes = 1;
    } else {
      options.max_subscriptions = 1;
    }
    auto subscription = co_await weave::redis::subscribe(options, {"a"});
    const std::vector<std::vector<std::string>> cases{{}, {"b"}, {"long"}, {"a", "a"}};
    for (const auto &names : cases) {
      auto result = co_await weave::as_result(subscription.subscribe(names));
      CHECK_FALSE(result);
      if (!result) {
        CHECK(result.error() == (names.empty() ? ClientError::invalid_command : ClientError::resource_limit));
      }
      CHECK(subscription.open());
    }
    {
      auto dropped = subscription.next();
    }
    co_await subscription.disconnect();
    auto deferred = subscription.next();
    CHECK(subscription.close());

    auto result = co_await weave::as_result(std::move(deferred));
    CHECK_FALSE(result);
    if (!result) {
      CHECK(result.error() == ClientError::closed);
    }
  };

  co_await weave::when_all(server(), client());
}

TEST_CASE("Redis subscription preflight preserves idle sessions and deferred tasks retain their session")
{
  run(invalid_inputs(false));
  run(invalid_inputs(true));
  auto ctx = weave::Context::create();
  REQUIRE(ctx);
  if (!ctx) {
    return;
  }
  auto empty = ctx->run(weave::redis::subscribe({}, {}));
  CHECK_FALSE(empty);
  if (!empty) {
    CHECK(empty.error() == ClientError::invalid_command);
  }
  auto invalid = ctx->run(weave::redis::subscribe({}, {"a"}, static_cast<SubscriptionMode>(99)));
  CHECK_FALSE(invalid);
  if (!invalid) {
    CHECK(invalid.error() == ClientError::invalid_command);
  }
}

static weave::Task<void> malformed(std::string wire, bool update, bool server_error = false)
{
  auto listener = co_await weave::tcp::listen("127.0.0.1", 0);

  auto server = [&]() -> weave::Task<void> {
    auto socket = co_await listener.accept();
    Peer peer{socket};
    co_await hello(peer, Protocol::resp3);
    co_await peer.expect({"SUBSCRIBE", "a"});
    co_await peer.send(ack(Protocol::resp3, SubscriptionMode::channels, false, "a", 1));
    if (update) {
      co_await peer.expect({"SUBSCRIBE", "b"});
    }
    co_await peer.send(wire, true);
    co_await peer.eof();
  };

  auto client = [&]() -> weave::Task<void> {
    auto subscription = co_await weave::redis::subscribe(
      {.port = listener.local_port(), .plaintext = true, .protocol = Protocol::resp3},
      {"a"});
    std::error_code error;
    if (update) {
      auto result = co_await weave::as_result(subscription.subscribe({"b"}));
      CHECK_FALSE(result);
      if (!result) {
        error = result.error();
      }
    } else {
      auto result = co_await weave::as_result(subscription.next());
      CHECK_FALSE(result);
      if (!result) {
        error = result.error();
      }
    }
    CHECK(error == (server_error ? ClientError::server_error : ClientError::protocol));
    CHECK_FALSE(subscription.open());
    if (server_error) {
      auto diagnostic = subscription.last_failure();
      REQUIRE((diagnostic && *diagnostic));
      if (diagnostic && *diagnostic) {
        CHECK((*diagnostic)->code == "NOPERM");
      }
    }
  };

  co_await weave::when_all(server(), client());
}

TEST_CASE("Redis pubsub rejects malformed acknowledgements, unsolicited control frames and invalid deliveries")
{
  run(malformed(ack(Protocol::resp3, SubscriptionMode::channels, false, "wrong", 2), true));
  run(malformed(ack(Protocol::resp3, SubscriptionMode::channels, false, "b", 1), true));
  run(malformed(ack(Protocol::resp3, SubscriptionMode::channels, true, "b", 1), true));
  run(malformed(ack(Protocol::resp3, SubscriptionMode::channels, false, std::nullopt, 2), true));
  run(malformed(ack(Protocol::resp2, SubscriptionMode::channels, false, "b", 2), true));
  run(malformed(message(Protocol::resp3, SubscriptionMode::channels, "unknown", "payload"), false));
  run(malformed(message(Protocol::resp3, SubscriptionMode::patterns, "a", "payload"), false));
  run(malformed(frame(Protocol::resp3, {bulk("message"), bulk("a"), ":1\r\n"}), false));
  run(malformed(ack(Protocol::resp3, SubscriptionMode::channels, true, "a", 0), false));
  run(malformed("-NOPERM fixture\r\n", true, true));
}

static weave::Task<void> bounded_queue(bool bytes)
{
  auto listener = co_await weave::tcp::listen("127.0.0.1", 0);

  auto server = [&]() -> weave::Task<void> {
    auto socket = co_await listener.accept();
    Peer peer{socket};
    co_await peer.expect({"SUBSCRIBE", "a"});
    co_await peer.send(ack(Protocol::resp2, SubscriptionMode::channels, false, "a", 1));

    co_await peer.expect({"SUBSCRIBE", "b"});
    co_await peer.send(message(Protocol::resp2, SubscriptionMode::channels, "a", "first"));
    if (!bytes) {
      co_await peer.send(message(Protocol::resp2, SubscriptionMode::channels, "a", "overflow"));
    }
    co_await peer.eof();
  };

  auto client = [&]() -> weave::Task<void> {
    weave::redis::Options options{.port = listener.local_port(), .plaintext = true};
    if (bytes) {
      options.max_pending_push_bytes = 1;
    } else {
      options.max_pending_pushes = 1;
    }
    auto subscription = co_await weave::redis::subscribe(options, {"a"});
    auto result = co_await weave::as_result(subscription.subscribe({"b"}));
    CHECK_FALSE(result);
    if (!result) {
      CHECK(result.error() == ClientError::resource_limit);
    }
    CHECK_FALSE(subscription.open());
  };

  co_await weave::when_all(server(), client());
}

TEST_CASE("Redis interleaved pubsub delivery queues fail rather than discard on count or wire-byte overflow")
{
  run(bounded_queue(false));
  run(bounded_queue(true));
}

static weave::Task<void> pending_cancellation(bool update)
{
  auto listener = co_await weave::tcp::listen("127.0.0.1", 0);
  weave::Channel<int> ready{1};

  auto server = [&]() -> weave::Task<void> {
    auto socket = co_await listener.accept();
    Peer peer{socket};
    co_await peer.expect({"SUBSCRIBE", "a"});
    co_await peer.send(ack(Protocol::resp2, SubscriptionMode::channels, false, "a", 1));
    if (update) {
      co_await peer.expect({"SUBSCRIBE", "b"});
    }
    co_await ready.send(1);
    co_await peer.eof();
  };

  auto client = [&]() -> weave::Task<void> {
    auto subscription = co_await weave::redis::subscribe({.port = listener.local_port(), .plaintext = true}, {"a"});

    auto body = [&](weave::TaskScope &children) -> weave::Task<void> {
      auto operation = [&]() -> weave::Task<void> {
        if (update) {
          co_await subscription.subscribe({"b"});
        } else {
          static_cast<void>(co_await subscription.next());
        }
      };

      auto cancel = [&]() -> weave::Task<void> {
        co_await ready.receive();
        // Poll only in the fixture, inside the same serialized root as the reader, until admission is observable.
        bool admitted = false;
        for (std::size_t turn = 0; turn < 1000; ++turn) {
          auto queued = subscription.take_message();
          if (!queued && queued.error() == ClientError::busy) {
            admitted = true;
            break;
          }
          co_await weave::sleep_for(1ms);
        }
        CHECK(admitted);

        auto busy = co_await weave::as_result(subscription.unsubscribe());
        CHECK_FALSE(busy);
        if (!busy) {
          CHECK(busy.error() == ClientError::busy);
        }
        children.cancel();
      };

      co_await weave::when_all(operation(), cancel());
    };

    auto result = co_await weave::as_result(weave::scope(body));
    CHECK_FALSE(result);
    if (!result) {
      CHECK(result.error() == std::errc::operation_canceled);
    }
    CHECK_FALSE(subscription.open());
  };

  co_await weave::when_all(server(), client());
}

TEST_CASE("Redis pending subscription reads and acknowledgement exchanges cancel and drain without replay")
{
  run(pending_cancellation(false));
  run(pending_cancellation(true));
}

TEST_CASE("Redis blocking subscriptions drive the same pubsub engine without a helper thread")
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
      co_await hello(peer, Protocol::resp3);
      co_await peer.expect({"PSUBSCRIBE", "a*"});
      co_await peer.send(ack(Protocol::resp3, SubscriptionMode::patterns, false, "a*", 1));
      co_await peer.send(frame(Protocol::resp3, {bulk("pmessage"), bulk("a*"), bulk("abc"), bulk("payload")}));

      co_await peer.expect({"PUNSUBSCRIBE"});
      co_await peer.send(ack(Protocol::resp3, SubscriptionMode::patterns, true, "a*", 0));

      co_await peer.expect({"PSUBSCRIBE", "b*"});
      co_await peer.send(ack(Protocol::resp3, SubscriptionMode::patterns, false, "b*", 1));
      co_await peer.eof();
    };

    auto completed = ctx->run(weave::timeout(5s, body()));
    if (!completed) {
      error = completed.error();
    }
  });
  const auto selected = port.get();
  REQUIRE(selected != 0);
  if (!selected) {
    return;
  }
  auto subscription = weave::redis::BlockingSubscription::subscribe(
    {.port = selected, .plaintext = true, .protocol = Protocol::resp3},
    {"a*"},
    SubscriptionMode::patterns);
  REQUIRE(subscription);
  if (!subscription) {
    return;
  }
  auto delivery = subscription->next();
  REQUIRE((delivery && *delivery));
  if (delivery && *delivery) {
    CHECK((*delivery)->channel == "abc");
    CHECK((*delivery)->pattern == "a*");
    CHECK((*delivery)->payload == "payload");
  }
  CHECK(subscription->unsubscribe());
  auto drained = subscription->next();
  CHECK((drained && !*drained));
  CHECK(subscription->subscribe({"b*"}));
  CHECK(subscription->disconnect());
  CHECK_FALSE(subscription->open());
  server.join();
  CHECK_FALSE(error);
}

std::vector<weave::Task<void>> redis_test::pubsub_scenarios()
{
  std::vector<weave::Task<void>> tasks;
  tasks.reserve(3);
  tasks.push_back(session(Protocol::resp3, SubscriptionMode::patterns));
  tasks.push_back(pending_cancellation(false));
  tasks.push_back(pending_cancellation(true));

  return tasks;
}
