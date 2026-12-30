#pragma once

#include "echo.hpp"
#ifndef _WIN32
#include <poll.h>
#endif

namespace {

constexpr unsigned peer_count = 32;
constexpr std::array<unsigned, 5> packet_sizes{64, 128, 256, 512, 1024};

// Round robin on two coprime periods gives every peer the same size mix.
constexpr unsigned mixed_bytes(std::uint64_t sequence)
{
  return packet_sizes[sequence % packet_sizes.size()];
}

struct Clients {
  asio::io_context io;
  std::vector<Udp::socket> sockets;
  std::array<unsigned, peer_count> received{};

  Clients(unsigned short port, bool mixed)
  {
    auto count = mixed ? peer_count : 1u;
    sockets.reserve(count);
    for (unsigned i = 0; i < count; ++i) {
      auto &client = sockets.emplace_back(io);
      client.open(Udp::v4());
      client.connect({asio::ip::address_v4::loopback(), port});
      client.set_option(asio::socket_base::receive_buffer_size(2 * 1024 * 1024));
#ifdef _WIN32
      DWORD timeout = 200;
#else
      timeval timeout{0, 200000};
#endif
      if (setsockopt(
            client.native_handle(),
            SOL_SOCKET,
            SO_RCVTIMEO,
            reinterpret_cast<const char *>(&timeout),
            sizeof(timeout))) {
        failed("receiver timeout");
      }
    }
  }

  void report() const
  {
    std::printf(R"(,"clients":%u,"sizes":[)", peer_count);
    for (unsigned i = 0; i < packet_sizes.size(); ++i) {
      std::printf("%s%u", i ? "," : "", packet_sizes[i]);
    }
    std::printf(R"(],"per_client":[)");
    for (unsigned i = 0; i < peer_count; ++i) {
      std::printf("%s%u", i ? "," : "", received[i]);
    }
    std::printf("]");
  }
};

// Client only: wait for a set of readable sockets on one pinned receiver,
// taking one packet from each before checking the set again.
struct ReplySet {
  std::array<pollfd, peer_count> descriptors{};
  unsigned cursor = peer_count;

  explicit ReplySet(Clients &clients)
  {
    for (unsigned i = 0; i < clients.sockets.size(); ++i) {
      descriptors[i] = {clients.sockets[i].native_handle(), POLLIN, 0};
    }
  }

  unsigned next()
  {
    for (;;) {
      if (cursor == peer_count) {
#ifdef _WIN32
        int n = WSAPoll(descriptors.data(), peer_count, 200);
#else
        int n = ::poll(descriptors.data(), peer_count, 200);
#endif
        if (n < 0) {
          failed("reply readiness");
        }
        if (!n) {
          return peer_count;
        }
        cursor = 0;
      }
      const auto i = cursor++;
      if (descriptors[i].revents & POLLIN) {
        return i;
      }
      if (descriptors[i].revents) {
        failed("reply socket error");
      }
    }
  }
};

} // namespace
