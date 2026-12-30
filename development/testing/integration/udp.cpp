#include <doctest/doctest.h>
#include <weave/udp.hpp>
#include <weave/timer.hpp>
#include "runtime_fixture.hpp"

static weave::Task<void> remote_datagram(weave::UdpSocket &socket, weave::Endpoint destination)
{
  std::array payload{std::byte{42}};
  co_await socket.send_to(destination, payload);
  std::array<std::byte, 1> buffer{};
  auto packet = co_await socket.receive_from(buffer);
  if (packet.sender != destination || packet.size != payload.size() || buffer != payload) {
    co_await weave::fail(std::errc::io_error);
  }
  std::array<weave::udp::ReceiveSlot, 16> slots{};
  std::array<std::byte, 16> storage{};
  for (std::size_t i = 0; i < slots.size(); ++i) {
    slots[i].buffer = std::span(storage).subspan(i, 1);
  }
  co_await socket.send_to(destination, payload);
  auto batch = co_await socket.receive_batch(slots);
  if (batch.error || batch.count != 1 || slots[0].packet.sender != destination || slots[0].packet.size != 1 ||
    storage[0] != payload[0]) {
    co_await weave::fail(std::errc::io_error);
  }
}

TEST_CASE_TEMPLATE("UDP from another worker retains its socket's owning Context", Layout, WEAVE_TEST_IO_LAYOUTS)
{
  auto runtime = support::create_runtime<Layout>({.workers = 2, .scheduler = weave::Scheduler::work_stealing});
  REQUIRE(runtime);
  if (!runtime) {
    return;
  }
  auto parent = runtime->spawn_on(0, [&runtime]() -> weave::Task<void> {
    auto socket = co_await weave::udp::bind("127.0.0.1", 0, {.multishot = true});
    auto local = socket.local_endpoint();
    if (!local) {
      co_await weave::fail(local.error());
    }
    auto child = runtime->spawn_on(1, weave::timeout(std::chrono::seconds(5), remote_datagram(socket, *local)));
    if (!child) {
      co_await weave::fail(child.error());
    }
    co_await std::move(*child);
  });
  REQUIRE(parent);
  if (parent) {
    CHECK(std::move(*parent).get());
  }
}
