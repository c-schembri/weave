#pragma once

#include "clients.hpp"
#include <netinet/udp.h>
#include <algorithm>

namespace {

// A delivery diagnostic, not a throughput server. Queue bounded bursts before
// reading, then reconstruct datagrams using only the receiver's control data.
int probe_gro()
{
#ifndef UDP_GRO
  failed("UDP_GRO unavailable in build headers");
#else
  asio::io_context io;
  Udp::socket receiver(io, {asio::ip::address_v4::loopback(), 0});
  auto fd = receiver.native_handle();
  timeval timeout{0, 200000};
  if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout))) {
    failed("GRO timeout");
  }
  auto port = receiver.local_endpoint().port();
  Clients clients(port, true);
  auto ctx = weave::Context::create();
  if (!ctx) {
    failed("GRO Context", ctx.error());
  }
  const auto ip = weave::IpAddress::loopback_v4();
  auto sender = weave::udp::bind(*ctx, {ip, 0});
  if (!sender) {
    failed("GRO sender", sender.error());
  }
  auto local = sender->local_endpoint();
  if (!local) {
    failed("GRO source", local.error());
  }

  enum Traffic {
    mixed,
    uniform,
    segmented
  };

  constexpr unsigned rounds = 32;
  constexpr unsigned group = 8;
  for (int enabled : {0, 1}) {
    if (setsockopt(fd, IPPROTO_UDP, UDP_GRO, &enabled, sizeof(enabled))) {
      failed("UDP_GRO setsockopt", {errno, std::generic_category()});
    }
    for (auto traffic : {mixed, uniform, segmented}) {
      unsigned reads = 0, aggregates = 0, packets = 0, maximum = 0;
      for (unsigned round = 0; round < rounds; ++round) {
        std::array<Payload, peer_count> data;
        std::array<unsigned short, peer_count> ports{};
        std::array<weave::udp::SendSlot, peer_count> slots{};
        for (unsigned i = 0; i < peer_count; ++i) {
          auto sequence = round * peer_count + i;
          auto size = traffic == mixed ? mixed_bytes(sequence) : 64u;
          auto payload = std::span(data[i]).first(size);
          std::fill(payload.begin(), payload.end(), std::byte(i));
          std::memcpy(payload.data(), &sequence, sizeof(sequence));
          slots[i] = {{ip, port}, payload};
          if (traffic == segmented) {
            ports[i] = local->port;
          } else {
            auto &client = clients.sockets[traffic == mixed ? i : 0];
            ports[i] = client.local_endpoint().port();
            if (::send(client.native_handle(), payload.data(), size, 0) != size) {
              failed("GRO ordinary send");
            }
          }
        }
        if (traffic == segmented) {
          for (unsigned i = 0; i < peer_count; i += group) {
            auto result = ctx->run(sender->send_batch(std::span(slots).subspan(i, group)));
            if (!result || result->error || result->count != group) {
              failed("GRO Weave send");
            }
          }
        }
        std::array<bool, peer_count> seen{};
        for (unsigned received = 0; received < peer_count;) {
          std::array<std::byte, 65536> buffer;
          iovec vector{buffer.data(), buffer.size()};
          sockaddr_in source{};
          alignas(cmsghdr) std::byte control[CMSG_SPACE(sizeof(int))]{};
          msghdr message{};
          message.msg_iov = &vector;
          message.msg_iovlen = 1;
          message.msg_name = &source;
          message.msg_namelen = sizeof(source);
          message.msg_control = control;
          message.msg_controllen = sizeof(control);
          auto n = ::recvmsg(fd, &message, 0);
          if (n <= 0 || (message.msg_flags & (MSG_TRUNC | MSG_CTRUNC))) {
            failed("GRO incomplete receive");
          }
          std::size_t size = n;
          for (auto *c = CMSG_FIRSTHDR(&message); c; c = CMSG_NXTHDR(&message, c)) {
            if (c->cmsg_level != IPPROTO_UDP || c->cmsg_type != UDP_GRO) {
              continue;
            }
            int segment = 0;
            if (!enabled || c->cmsg_len != CMSG_LEN(sizeof(segment))) {
              failed("GRO control length");
            }
            std::memcpy(&segment, CMSG_DATA(c), sizeof(segment));
            if (segment <= 0 || segment > n) {
              failed("GRO segment length");
            }
            size = segment;
          }
          ++reads;
          unsigned parts = 0;
          auto remaining = std::span(buffer).first(n);
          while (!remaining.empty()) {
            auto length = std::min(size, remaining.size());
            unsigned sequence;
            if (length < sizeof(sequence)) {
              failed("GRO short payload");
            }
            std::memcpy(&sequence, remaining.data(), sizeof(sequence));
            auto i = sequence % peer_count;
            if (sequence / peer_count != round || seen[i] || ntohs(source.sin_port) != ports[i] ||
              length != slots[i].buffer.size() || std::memcmp(remaining.data(), data[i].data(), length)) {
              failed("GRO datagram validation");
            }
            seen[i] = true;
            ++parts;
            ++packets;
            ++received;
            remaining = remaining.subspan(length);
          }
          aggregates += parts > 1;
          maximum = std::max(maximum, parts);
        }
      }
      const char *name = traffic == mixed ? "mixed" : traffic == uniform ? "uniform" : "weave_batch";
      std::printf(
        R"({"gro":%d,"traffic":"%s","packets":%u,"reads":%u,"aggregates":%u,"max_segments":%u})"
        "\n",
        enabled,
        name,
        packets,
        reads,
        aggregates,
        maximum);
    }
  }
  return 0;
#endif
}

} // namespace
