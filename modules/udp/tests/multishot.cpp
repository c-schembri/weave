#include "linux/uring.hpp"
#include <doctest/doctest.h>
#include <weave/udp.hpp>
#include <weave/timer.hpp>
#include <chrono>
#include <array>

namespace {

using namespace weave;
using namespace std::chrono_literals;

struct Packets {
  std::array<std::byte, 16> data{};
  std::array<udp::ReceiveSlot, 16> slots{};

  Packets()
  {
    for (std::size_t i = 0; i < slots.size(); ++i) {
      slots[i].buffer = std::span(data).subspan(i, 1);
    }
  }
};

Task<void> exercise(Context &ctx)
{
  auto socket = co_await udp::bind("127.0.0.1", 0, {.multishot = true});
  auto local = socket.local_endpoint();
  if (!local) {
    co_await fail(local.error());
  }
  Packets input;
  std::array large{std::byte{1}, std::byte{2}};
  std::array next{std::byte{42}};
  co_await socket.send_to(*local, large);
  co_await socket.send_to(*local, next);
  co_await socket.send_to(*local, {});
  auto truncated = co_await as_result(socket.receive_batch(input.slots));
  CHECK_FALSE(truncated);
  if (!truncated) {
    CHECK(truncated.error() == std::errc::message_size);
  }
#if defined(WEAVE_HAS_MULTISHOT_RECVMSG)
  auto &state = detail::IoAccess::state(ctx);
  if (!state.multishot_unavailable_) {
    REQUIRE(state.receive_group_);
    if (state.receive_group_ && state.receive_group_->leased.load()) {
      CHECK_FALSE(socket.connect(*local));
    }
  }
#else
  (void)ctx;
#endif
  auto moved = std::move(socket);
  auto packet = co_await moved.receive_from(input.slots[0].buffer);
  CHECK(packet.sender == *local);
  CHECK(packet.size == 1);
  CHECK(input.data[0] == next[0]);
  auto empty = co_await moved.receive_batch(input.slots);
  CHECK(empty.count == 1);
  CHECK_FALSE(empty.error);
  CHECK(input.slots[0].packet.size == 0);

  // No traffic: a token cancellation must drain the request and release the group.
  auto timed = co_await as_result(timeout(10ms, moved.receive_batch(input.slots)));
  CHECK_FALSE(timed);
  if (!timed) {
    CHECK(timed.error() == std::errc::timed_out);
  }

#if defined(WEAVE_HAS_MULTISHOT_RECVMSG)
  if (!state.multishot_unavailable_) {
    // Cancel a read with a packet already waiting. If the packet wins,
    // cancellation must not hide its completed prefix.
    co_await moved.send_to(*local, next);
    auto pending = ctx.spawn(moved.receive_batch(input.slots));
    if (!pending) {
      co_await fail(pending.error());
    }
    co_await ctx.yield();
    auto cancelled = moved.cancel();
    auto partial = co_await as_result(std::move(*pending).as_task());
    CHECK(cancelled);
    if (partial) {
      CHECK(partial->count == 1);
      CHECK(input.data[0] == next[0]);
      CHECK(partial->error == std::errc::operation_canceled);
    } else {
      CHECK(partial.error() == std::errc::operation_canceled);
      auto remaining = co_await moved.receive_from(input.slots[0].buffer);
      CHECK(remaining.size == 1);
      CHECK(input.data[0] == next[0]);
    }
  }
#endif

  // Cross the buffer ring boundary, preserving every complete datagram.
  for (unsigned i = 0; i < 36; ++i) {
    std::array payload{std::byte(i)};
    co_await moved.send_to(*local, payload);
  }
  std::size_t total = 0;
  while (total < 36) {
    auto batch = co_await moved.receive_batch(input.slots);
    if (batch.error || !batch.count || batch.count > input.slots.size()) {
      co_await fail(std::errc::io_error);
    }
    for (std::size_t i = 0; i < batch.count; ++i) {
      CHECK(input.slots[i].packet.sender == *local);
      CHECK(input.slots[i].packet.size == 1);
      CHECK(input.data[i] == std::byte(total));
      ++total;
    }
  }
  CHECK(total == 36);

  co_await moved.send_to(*local, next);
  co_await moved.send_to(*local, large);
  co_await moved.send_to(*local, next);
  auto prefix = co_await moved.receive_batch(input.slots);
  CHECK(prefix.count == 1);
  if (!prefix.error) {
    auto tail = co_await as_result(moved.receive_batch(input.slots));
    CHECK_FALSE(tail);
    if (!tail) {
      CHECK(tail.error() == std::errc::message_size);
    }
  } else {
    CHECK(prefix.error == std::errc::message_size);
  }
  CHECK(moved.close());
}

TEST_CASE("Multishot preserves trailing packets through truncation, moves and cancellation")
{
  for (bool fallback : {false, true}) {
    auto ctx = Context::create();
    REQUIRE(ctx);
    if (!ctx) {
      return;
    }
#if defined(WEAVE_HAS_MULTISHOT_RECVMSG)
    detail::IoAccess::state(*ctx).multishot_unavailable_ = fallback;
#else
    (void)fallback;
#endif
    CHECK(ctx->run(timeout(5s, exercise(*ctx))));
    CHECK(ctx->metrics().submitted == ctx->metrics().completed);
  }
}

TEST_CASE("Concurrent batch readers drain on socket cancel and Context shutdown")
{
  for (bool shutdown : {false, true}) {
    auto ctx = Context::create();
    REQUIRE(ctx);
    if (!ctx) {
      return;
    }
    auto socket = udp::bind(*ctx, {IpAddress::loopback_v4(), 0}, {.multishot = true});
    REQUIRE(socket);
    if (!socket) {
      return;
    }
    Packets first, second;
    auto a = ctx->spawn(socket->receive_batch(first.slots));
    auto b = ctx->spawn(socket->receive_batch(second.slots));
    REQUIRE(a);
    REQUIRE(b);
    if (!a || !b) {
      ctx->shutdown();
      return;
    }
    auto stop = [&]() -> Task<void> {
      co_await ctx->yield();
      co_await ctx->yield();
      CHECK_FALSE(socket->close());
      if (shutdown) {
        ctx->request_stop();
      } else {
        CHECK(socket->cancel());
      }
    };
    CHECK(ctx->run(stop()));
    ctx->shutdown();
    auto one = std::move(*a).get();
    auto two = std::move(*b).get();
    CHECK_FALSE(one);
    CHECK_FALSE(two);
    if (!one && !two) {
      CHECK(one.error() == std::errc::operation_canceled);
      CHECK(two.error() == std::errc::operation_canceled);
    }
    CHECK(ctx->metrics().submitted == ctx->metrics().completed);
    CHECK(socket->close());
  }
}

} // namespace
