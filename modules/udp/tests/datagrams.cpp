#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>
#include <weave/udp.hpp>
#include <weave/timer.hpp>
#include <algorithm>
#include <array>
#include <chrono>

namespace {

using namespace weave;
using namespace std::chrono_literals;

Task<void> exchange_packets(IpAddress address, bool dual)
{
  auto server = co_await udp::bind({dual ? IpAddress::any_v6() : address, 0}, {.ipv6_only = !dual});
  auto client = co_await udp::bind({address, 0});
  auto local = server.local_endpoint();
  auto source = client.local_endpoint();
  if (!local || !source) {
    co_await fail(std::errc::io_error);
  }
  CHECK(local->port != 0);
  Endpoint destination{address, local->port};
  auto connected = client.connect(destination);
  if (!connected) {
    co_await fail(connected.error());
  }

  std::array payload{std::byte{0}, std::byte{42}, std::byte{255}};
  std::array<std::byte, 3> buffer{};
  co_await client.send(payload);
  auto packet = co_await server.receive_from(buffer);
  CHECK(packet.size == payload.size());
  CHECK(packet.sender.port == source->port);
  if (!dual) {
    CHECK(packet.sender == *source);
  } else {
    CHECK(packet.sender.address.is_v6());
  }
  CHECK(buffer == payload);

  co_await server.send_to(packet.sender, {});
  CHECK(co_await client.receive({}) == 0);
  co_await server.send_to(packet.sender, payload);
  auto truncated = co_await as_result(client.receive(std::span(buffer).first(2)));
  CHECK(truncated == std::unexpected(std::make_error_code(std::errc::message_size)));
  co_await server.send_to(packet.sender, payload);
  CHECK(co_await client.receive(buffer) == payload.size());
  CHECK(buffer == payload);

  co_await client.send({});
  auto empty = co_await server.receive_from({});
  CHECK(empty.size == 0);
  CHECK(empty.sender == packet.sender);
  co_await client.send(payload);
  auto short_read = co_await as_result(server.receive_from({}));
  REQUIRE_FALSE(short_read);
  if (!short_read) {
    CHECK(short_read.error() == std::errc::message_size);
  }
  auto wrong_mode = co_await as_result(client.send_to(destination, {}));
  CHECK(wrong_mode == std::unexpected(std::make_error_code(std::errc::already_connected)));
}

TEST_CASE("UDP preserves sender, packet boundaries, empty datagrams and truncation")
{
  auto ctx = Context::create();
  REQUIRE(ctx);
  if (!ctx) {
    return;
  }
  CHECK(ctx->run(timeout(5s, exchange_packets(IpAddress::loopback_v4(), false))));
  CHECK(ctx->run(timeout(5s, exchange_packets(IpAddress::loopback_v6(), false))));
  CHECK(ctx->run(timeout(5s, exchange_packets(IpAddress::loopback_v4(), true))));
}

TEST_CASE("Pending UDP receives distinguish truncation from a subsequent empty packet")
{
  auto ctx = Context::create();
  REQUIRE(ctx);
  if (!ctx) {
    return;
  }
  auto receiver = udp::bind(*ctx, {IpAddress::loopback_v4(), 0});
  auto sender = udp::bind(*ctx, {IpAddress::loopback_v4(), 0});
  REQUIRE(receiver);
  REQUIRE(sender);
  if (!receiver || !sender) {
    return;
  }
  auto local = receiver->local_endpoint();
  REQUIRE(local);
  if (!local) {
    return;
  }
  auto read = [&]() -> Task<void> {
    std::array<std::byte, 1> buffer{};
    auto result = co_await as_result(receiver->receive_from(buffer));
    CHECK_FALSE(result);
    if (!result) {
      CHECK(result.error() == std::errc::message_size);
    }
    auto next = co_await receiver->receive_from(buffer);
    CHECK(next.size == 0);
  };
  auto write = [&]() -> Task<void> {
    co_await ctx->yield();
    std::array<std::byte, 2> payload{};
    co_await sender->send_to(*local, payload);
    co_await sender->send_to(*local, {});
  };
  CHECK(ctx->run(timeout(5s, when_all(read(), write()))));
}

Task<void> batches()
{
  auto receiver = co_await udp::bind("127.0.0.1", 0);
  auto sender = co_await udp::bind("127.0.0.1", 0);
  auto local = receiver.local_endpoint();
  auto source = sender.local_endpoint();
  if (!local || !source) {
    co_await fail(std::errc::io_error);
  }
  std::array payload{std::byte{1}, std::byte{2}};
  std::array<std::byte, 65536> oversized{};
  udp::SendSlot out[]{{*local, payload}, {*local, {}}, {*local, oversized}};
  auto rejected = co_await as_result(sender.send_batch(std::span(out).last(1)));
  CHECK_FALSE(rejected);
  if (!rejected) {
    CHECK(rejected.error() == std::errc::message_size);
  }
  auto sent = co_await sender.send_batch(out);
  CHECK(sent.count == 2);
  CHECK(sent.error == std::errc::message_size);

  std::array<std::byte, 2> first{}, second{}, third{};
  udp::ReceiveSlot in[]{{first}, {second}, {third}};
  auto received = co_await receiver.receive_batch(in);
  CHECK(received.count == 2);
  CHECK_FALSE(received.error);
  CHECK(first == payload);
  CHECK(in[0].packet.size == 2);
  CHECK(in[0].packet.sender == *source);
  CHECK(in[1].packet.size == 0);
  CHECK(in[1].packet.sender == *source);

  co_await sender.send_to(*local, payload);
  co_await sender.send_to(*local, payload);
  in[1].buffer = std::span(second).first(1);
  auto partial = co_await receiver.receive_batch(in);
  CHECK(partial.count == 1);
  CHECK(partial.error == std::errc::message_size);
  co_await sender.send_to(*local, {});
  auto single = co_await receiver.receive_batch(in);
  CHECK(single.count == 1);
  CHECK_FALSE(single.error);
  CHECK(in[0].packet.size == 0);

  // A failed batch head has no completed prefix and must not publish stale metadata.
  in[0].buffer = std::span(first).first(1);
  co_await sender.send_to(*local, payload);
  auto truncated = co_await as_result(receiver.receive_batch(in));
  CHECK_FALSE(truncated);
  if (!truncated) {
    CHECK(truncated.error() == std::errc::message_size);
  }
  CHECK(in[0].packet.size == 0);
  auto cancelled = co_await as_result(timeout(10ms, receiver.receive_batch(in)));
  CHECK_FALSE(cancelled);
  if (!cancelled) {
    CHECK(cancelled.error() == std::errc::timed_out);
  }
  CHECK(receiver.close());
}

TEST_CASE("UDP batches stop at available packets and report partial progress")
{
  for (bool skip : {false, true}) {
    CAPTURE(skip);
    auto ctx = Context::create({.skip_successful_completions = skip});
    REQUIRE(ctx);
    if (!ctx) {
      return;
    }
    CHECK(ctx->run(timeout(5s, batches())));
    CHECK(ctx->metrics().submitted == ctx->metrics().completed);
    if (!skip) {
      CHECK(ctx->metrics().inline_completions == 0);
    }
  }
}

#ifdef __linux__
Task<void> vector_batches(IpAddress address)
{
  auto sender = co_await udp::bind({address, 0});
  auto receiver = co_await udp::bind({address, 0});
  auto local = receiver.local_endpoint();
  auto source = sender.local_endpoint();
  if (!local || !source) {
    co_await fail(std::errc::io_error);
  }

  std::array<udp::SendSlot, 65> out{};
  std::array<udp::ReceiveSlot, 65> in{};
  std::array<std::byte, 65> data{}, copy{};
  for (unsigned i = 0; i < out.size(); ++i) {
    data[i] = std::byte(i + 1);
    out[i] = {*local, std::span(data).subspan(i, 1)};
    in[i].buffer = std::span(copy).subspan(i, 1);
  }
  out[3].buffer = {};
  in[3].buffer = {};
  auto sent = co_await sender.send_batch(out);
  CHECK_FALSE(sent.error);
  CHECK(sent.count == 64);
  auto received = co_await receiver.receive_batch(in);
  CHECK_FALSE(received.error);
  CHECK(received.count == 64);
  for (unsigned i = 0; i < 64; ++i) {
    CHECK(in[i].packet.sender == *source);
    CHECK(in[i].packet.size == out[i].buffer.size());
    CHECK(copy[i] == (i == 3 ? std::byte{} : data[i]));
  }
  CHECK(in.back().packet.size == 0);

  // A kernel error after a successful vector prefix must not duplicate its
  // packets or submit the rest. Port zero is not a valid UDP destination.
  out[4].destination.port = 0;
  auto partial = co_await sender.send_batch(std::span(out).first(8));
  CHECK(partial.count == 4);
  CHECK(partial.error == std::errc::invalid_argument);
  auto prefix = co_await receiver.receive_batch(in);
  CHECK(prefix.count == 4);
  CHECK_FALSE(prefix.error);
}

Task<void> segmented_batches(IpAddress address)
{
  auto sender = co_await udp::bind({address, 0});
  auto first = co_await udp::bind({address, 0});
  auto second = co_await udp::bind({address, 0});
  auto source = sender.local_endpoint();
  auto a = first.local_endpoint();
  auto b = second.local_endpoint();
  if (!source || !a || !b) {
    co_await fail(std::errc::io_error);
  }

  // A full group plus a short group. Read each packet independently so
  // a coalesced datagram, duplicate or missing segment cannot pass.
  std::array<std::array<std::byte, 64>, 11> data{};
  std::array<udp::SendSlot, 11> out{};
  for (std::size_t i = 0; i < out.size(); ++i) {
    data[i].fill(std::byte(i + 1));
    out[i] = {*a, data[i]};
  }
  auto sent = co_await sender.send_batch(out);
  CHECK(sent.count == out.size());
  CHECK_FALSE(sent.error);
  std::array<std::byte, 128> buffer{};
  for (const auto &payload : data) {
    auto packet = co_await first.receive_from(buffer);
    CHECK(packet.sender == *source);
    CHECK(packet.size == payload.size());
    CHECK(std::equal(payload.begin(), payload.end(), buffer.begin()));
  }

  // Control data must not leak to the next send or combine different peers.
  buffer.fill(std::byte{42});
  co_await sender.send_to(*a, buffer);
  std::array<std::byte, 128> copy{};
  auto single = co_await first.receive_from(copy);
  CHECK(single.size == buffer.size());
  CHECK(copy == buffer);
  out[1].destination = *b;
  auto mixed = co_await sender.send_batch(std::span(out).first(2));
  CHECK(mixed.count == 2);
  CHECK_FALSE(mixed.error);
  auto left = co_await first.receive_from(buffer);
  auto right = co_await second.receive_from(copy);
  CHECK(left.size == data[0].size());
  CHECK(right.size == data[1].size());
  CHECK(std::equal(data[0].begin(), data[0].end(), buffer.begin()));
  CHECK(std::equal(data[1].begin(), data[1].end(), copy.begin()));

  // Empty datagrams and groups larger than one UDP payload remain legal.
  std::array<std::byte, 33000> large{};
  udp::SendSlot empty[]{{*a, {}}, {*a, {}}};
  udp::SendSlot big[]{{*a, large}, {*a, large}};
  auto zeros = co_await sender.send_batch(empty);
  CHECK(zeros.count == 2);
  CHECK_FALSE(zeros.error);
  for (int i = 0; i < 2; ++i) {
    CHECK((co_await first.receive_from({})).size == 0);
  }
  auto separate = co_await sender.send_batch(big);
  CHECK(separate.count == 2);
  CHECK_FALSE(separate.error);
  for (int i = 0; i < 2; ++i) {
    CHECK((co_await first.receive_from(large)).size == large.size());
  }
}

Task<void> retained_packets()
{
  auto sender = co_await udp::bind("127.0.0.1", 0);
  auto receiver = co_await udp::bind("127.0.0.1", 0);
  auto local = receiver.local_endpoint();
  auto source = sender.local_endpoint();
  if (!local || !source) {
    co_await fail(std::errc::io_error);
  }
  std::array full{std::byte{1}, std::byte{2}, std::byte{3}, std::byte{4}};
  auto one = std::span(full).first(1);
  udp::SendSlot out[]{{*local, one}, {*local, full}, {*local, full}, {*local, {}}, {*local, full}, {*local, one}};
  auto sent = co_await sender.send_batch(out);
  CHECK(sent.count == 6);
  CHECK_FALSE(sent.error);
  std::array<std::byte, 6> bytes{};
  std::array<udp::ReceiveSlot, 6> in{};
  for (unsigned i = 0; i < in.size(); ++i) {
    in[i].buffer = std::span(bytes).subspan(i, 1);
    in[i].packet.size = 99;
  }
  auto first = co_await receiver.receive_batch(in);
  CHECK(first.count == 1);
  CHECK(first.error == std::errc::message_size);
  for (unsigned i = 1; i < in.size(); ++i) {
    CHECK(in[i].packet.size == 99);
  }
  bytes.fill(std::byte{0});
  auto moved = std::move(receiver);
  CHECK(moved.connect(*source) == std::unexpected(std::make_error_code(std::errc::operation_in_progress)));
  // The original slot held only the first byte. All four must survive the
  // move, including the suffix that never fit in the caller's storage.
  std::array<std::byte, 4> restored{};
  auto next = co_await moved.receive_from(restored);
  CHECK(next.sender == *source);
  CHECK(next.size == full.size());
  CHECK(restored == full);
  auto again = co_await moved.receive_batch(in);
  CHECK(again.count == 1);
  CHECK(again.error == std::errc::message_size);
  CHECK(in[0].packet.size == 0);
  CHECK(in[0].packet.sender == *source);
  auto last = co_await moved.receive_from(restored);
  CHECK(last.size == 1);
  CHECK(restored[0] == full[0]);

  // A vector can now start at slot zero. A failed head still has to
  // preserve every subsequent packet without publishing slot metadata.
  auto pair = co_await sender.send_batch(std::span(out).subspan(1, 2));
  CHECK(pair.count == 2);
  in[0].packet.size = 99;
  auto failed = co_await as_result(moved.receive_batch(in));
  CHECK(failed == std::unexpected(std::make_error_code(std::errc::message_size)));
  CHECK(in[0].packet.size == 99);
  bytes.fill(std::byte{0});
  restored.fill(std::byte{0});
  auto after = co_await moved.receive_from(restored);
  CHECK(after.sender == *source);
  CHECK(restored == full);
  CHECK(moved.connect(*source));
}

TEST_CASE("Linux UDP vectors preserve batch bounds, native errors and trailing packets")
{
  auto ctx = Context::create();
  REQUIRE(ctx);
  if (!ctx) {
    return;
  }
  CHECK(ctx->run(timeout(5s, vector_batches(IpAddress::loopback_v4()))));
  CHECK(ctx->run(timeout(5s, vector_batches(IpAddress::loopback_v6()))));
  CHECK(ctx->run(timeout(5s, segmented_batches(IpAddress::loopback_v4()))));
  CHECK(ctx->run(timeout(5s, segmented_batches(IpAddress::loopback_v6()))));
  CHECK(ctx->run(timeout(5s, retained_packets())));
  CHECK(ctx->metrics().submitted == ctx->metrics().completed);
}

Task<void> ready_loop(UdpSocket &socket, Endpoint local, bool batch)
{
  std::array<std::byte, 1> received{};
  for (unsigned i = 0; i < 40; ++i) {
    std::array payload{std::byte(i)};
    if (batch) {
      udp::SendSlot out[]{{local, payload}, {local, {}}};
      udp::ReceiveSlot in[]{{received}, {}};
      auto sent = co_await socket.send_batch(out);
      CHECK(sent.count == 2);
      CHECK_FALSE(sent.error);
      auto result = co_await socket.receive_batch(in);
      CHECK(result.count == 2);
      CHECK_FALSE(result.error);
      CHECK(in[0].packet.sender == local);
      CHECK(in[0].packet.size == 1);
      CHECK(in[1].packet.sender == local);
      CHECK(in[1].packet.size == 0);
      CHECK(received == payload);
      continue;
    }
    co_await socket.send_to(local, payload);
    auto packet = co_await socket.receive_from(received);
    CHECK(packet.sender == local);
    CHECK(packet.size == 1);
    CHECK(received == payload);
  }
}

TEST_CASE("Ready UDP packets honor the inline budget and queued-only mode")
{
  for (auto [skip, batch] : {std::pair{false, false}, {true, false}, {false, true}, {true, true}}) {
    CAPTURE(skip);
    CAPTURE(batch);
    auto ctx = Context::create({.skip_successful_completions = skip});
    REQUIRE(ctx);
    if (!ctx) {
      return;
    }
    auto socket = udp::bind(*ctx, {IpAddress::loopback_v4(), 0});
    REQUIRE(socket);
    if (!socket) {
      return;
    }
    auto local = socket->local_endpoint();
    REQUIRE(local);
    if (!local) {
      return;
    }
    CHECK(ctx->run(timeout(5s, ready_loop(*socket, *local, batch))));
    auto metrics = ctx->metrics();
    CHECK(metrics.submitted == metrics.completed);
    if (skip) {
      CHECK(metrics.inline_completions > 0);
      CHECK(metrics.fairness_posts > 0);
    } else {
      CHECK(metrics.inline_completions == 0);
      CHECK(metrics.submitted == 80);
    }
  }
}
#endif

TEST_CASE("UDP owns its bind, rejects invalid operations and closes idempotently")
{
  auto ctx = Context::create();
  REQUIRE(ctx);
  if (!ctx) {
    return;
  }
  CHECK_FALSE(ctx->run(udp::bind("not-an-ip", 0)));
  auto bound = udp::bind(*ctx, {IpAddress::loopback_v4(), 0}, {.broadcast = true});
  REQUIRE(bound);
  if (!bound) {
    return;
  }
  auto socket = std::move(*bound);
  CHECK_FALSE(bound->local_endpoint());
  auto local = socket.local_endpoint();
  REQUIRE(local);
  if (!local) {
    return;
  }
  CHECK_FALSE(udp::bind(*ctx, *local));
  CHECK_FALSE(socket.join_multicast(local->address));
  CHECK_FALSE(socket.connect({local->address, 0}));
  CHECK_FALSE(ctx->run(socket.send({})));
  CHECK_FALSE(ctx->run(socket.receive_batch({})));
  CHECK_FALSE(ctx->run(socket.send_batch({})));
  CHECK(socket.close());
  CHECK(socket.close());
  CHECK_FALSE(socket.cancel());
  CHECK_FALSE(ctx->run(socket.send_to(*local, {})));
}

TEST_CASE("UDP cancellation drains multiple pending receives before close and allows reuse")
{
  auto ctx = Context::create();
  REQUIRE(ctx);
  if (!ctx) {
    return;
  }
  auto socket = udp::bind(*ctx, {IpAddress::loopback_v4(), 0});
  REQUIRE(socket);
  if (!socket) {
    return;
  }
  std::array<std::byte, 2> first{}, second{};
  auto a = ctx->spawn(socket->receive_from(first));
  auto b = ctx->spawn(socket->receive_from(second));
  REQUIRE(a);
  REQUIRE(b);
  if (!a || !b) {
    ctx->shutdown();
    return;
  }
  auto cancel = [&]() -> Task<void> {
    co_await ctx->yield();
    auto early = socket->close();
    CHECK(early == std::unexpected(std::make_error_code(std::errc::operation_in_progress)));
    auto cancelled = socket->cancel();
    if (!cancelled) {
      co_await fail(cancelled.error());
    }
  };
  CHECK(ctx->run(cancel()));
  auto one = ctx->run(std::move(*a).as_task());
  auto two = ctx->run(std::move(*b).as_task());
  CHECK_FALSE(one);
  CHECK_FALSE(two);
  if (!one && !two) {
    CHECK(one.error() == std::errc::operation_canceled);
    CHECK(two.error() == std::errc::operation_canceled);
  }
  auto timed = ctx->run(timeout(10ms, socket->receive_from(first)));
  CHECK_FALSE(timed);
  if (!timed) {
    CHECK(timed.error() == std::errc::timed_out);
  }
  auto local = socket->local_endpoint();
  REQUIRE(local);
  if (local) {
    CHECK(ctx->run(socket->send_to(*local, first)));
    CHECK(ctx->run(timeout(5s, socket->receive_from(second))));
  }
  CHECK(socket->close());
  CHECK(ctx->metrics().submitted == ctx->metrics().completed);
}

} // namespace
