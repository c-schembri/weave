#pragma once

#include "asio_config.hpp"
#include <weave/udp.hpp>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string_view>
#include <thread>
#include <vector>

namespace {

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using Udp = asio::ip::udp;
using Payload = std::array<std::byte, 1024>;
constexpr auto use_result = asio::as_tuple(asio::use_awaitable);
constexpr std::size_t burst = 16;

[[noreturn]] void failed(const char *stage, std::error_code error = {})
{
  std::fprintf(stderr, "%s: %d\n", stage, error.value());
  std::fflush(stderr);
  std::_Exit(1);
}

weave::Task<void> weave_echo(weave::UdpSocket &socket, bool batch, std::size_t *replies = nullptr)
{
  std::array<Payload, burst> buffers;
  std::array<weave::udp::ReceiveSlot, burst> input{};
  std::array<weave::udp::SendSlot, burst> output{};
  for (std::size_t i = 0; i < burst; ++i) {
    input[i].buffer = buffers[i];
  }

  for (;;) {
    if (!batch) {
      auto packet = co_await socket.receive_from(buffers[0]);
      if (packet.size == 1) {
        co_return;
      }
      co_await socket.send_to(packet.sender, input[0].buffer.first(packet.size));
      if (replies) {
        ++*replies;
      }
      continue;
    }
    auto received = co_await socket.receive_batch(input);
    if (received.error) {
      co_await weave::fail(received.error);
    }
    if (input[0].packet.size == 1) {
      co_return;
    }
    for (std::size_t i = 0; i < received.count; ++i) {
      output[i] = {input[i].packet.sender, input[i].buffer.first(input[i].packet.size)};
    }
    auto remaining = std::span(output).first(received.count);
    while (!remaining.empty()) {
      auto sent = co_await socket.send_batch(remaining);
      if (sent.error) {
        co_await weave::fail(sent.error);
      }
      remaining = remaining.subspan(sent.count);
    }
    if (replies) {
      *replies += received.count;
    }
  }
}

asio::awaitable<void> asio_echo(Udp::socket &socket, bool batch, std::size_t *replies = nullptr)
{
  std::array<Payload, burst> buffers;
  std::array<Udp::endpoint, burst> from;
  std::array<std::size_t, burst> sizes{};
  for (;;) {
    auto [error, bytes] = co_await socket.async_receive_from(asio::buffer(buffers[0]), from[0], use_result);
    if (error) {
      failed("Asio receive", error);
    }
    if (bytes == 1) {
      co_return;
    }
    sizes[0] = bytes;
    // Both servers stop at the same burst limit and never wait for a full batch.
    std::size_t count = 1;
    while (batch && count < burst) {
      sizes[count] = socket.receive_from(asio::buffer(buffers[count]), from[count], 0, error);
      if (error == asio::error::would_block) {
        break;
      }
      if (error) {
        failed("Asio drain", error);
      }
      ++count;
    }
    std::size_t i = 0;
    while (i < count) {
      auto [ec, sent] = co_await socket.async_send_to(asio::buffer(buffers[i], sizes[i]), from[i], use_result);
      if (ec || sent != sizes[i]) {
        failed("Asio send", ec);
      }
      ++i;
      while (i < count) {
        auto n = socket.send_to(asio::buffer(buffers[i], sizes[i]), from[i], 0, error);
        if (error == asio::error::would_block) {
          break;
        }
        if (error || n != sizes[i]) {
          failed("Asio burst send", error);
        }
        ++i;
      }
    }
    if (replies) {
      *replies += count;
    }
  }
}

} // namespace
