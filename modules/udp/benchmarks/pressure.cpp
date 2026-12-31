#include "echo.hpp"
#include "clients.hpp"
#include "measurement.hpp"
#include <algorithm>
#ifdef _WIN32
#include "rio.hpp"
#else
#include "gro.hpp"
#include "multishot.hpp"
#include "linux/uring.hpp"
#endif
#include <charconv>
#include <cmath>

namespace {

constexpr auto duration = 400ms;
constexpr std::size_t bytes = 64;
template <bool Mixed>
using Packet = std::array<std::uint64_t, (Mixed ? packet_sizes.back() : bytes) / sizeof(std::uint64_t)>;

std::uint64_t stamp()
{
  return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();
}

struct Load {
  Placement cores;
  unsigned rate;
  unsigned sent = 0;
  double offered_seconds = 0;
  std::uint64_t sender_ns = 0, receiver_ns = 0;
  std::vector<std::uint64_t> latencies;
  Clients clients;

  Load(Placement cores, unsigned rate, unsigned short port, bool mixed = false)
      : cores(cores), rate(rate), clients(port, mixed)
  {
    latencies.reserve(rate);
  }

  template <bool Mixed>
  void send_packets(Clock::time_point start)
  {
    pin(cores.sender);
    auto handle = clients.sockets.front().native_handle();
    std::this_thread::sleep_until(start);
    auto initial = Cpu::read();
    // Do not create catch-up bursts after descheduling: skip missed offers.
    std::uint64_t next = 0;
    auto end = start + duration;
    for (;;) {
      auto now = Clock::now();
      if (now >= end) {
        break;
      }
      auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(now - start).count();
      auto due = std::uint64_t(elapsed) * rate / 1000000000;
      if (due < next) {
        continue;
      }
      next = due + 1;
      const auto size = Mixed ? mixed_bytes(sent) : bytes;
      if constexpr (Mixed) {
        handle = clients.sockets[sent % peer_count].native_handle();
      }
      Packet<Mixed> packet;
      packet[0] = sent;
      packet[1] = stamp();
      for (unsigned i = 2; i < size / sizeof(packet[0]); ++i) {
        packet[i] = packet[0] ^ packet[1] ^ i;
      }
      if (::send(handle, reinterpret_cast<const char *>(packet.data()), int(size), 0) != int(size)) {
        failed("load send");
      }
      ++sent;
    }
    offered_seconds = std::chrono::duration<double>(Clock::now() - start).count();
    sender_ns = Cpu::read().ns - initial.ns;
    // Allow queued traffic to drain before the one-byte termination packet.
    std::this_thread::sleep_for(40ms);
    if (::send(handle, ".", 1, 0) != 1) {
      failed("termination");
    }
  }

  template <bool Mixed>
  void receive_replies()
  {
    pin(cores.receiver);
    ReplySet ready(clients);
    std::vector<bool> seen(rate);
    auto initial = Cpu::read();
    for (;;) {
      unsigned peer = Mixed ? ready.next() : 0;
      if (peer == peer_count) {
        break;
      }
      std::array<std::uint64_t, Packet<Mixed>{}.size() + 1> reply;
      auto n = ::recv(ready.descriptors[peer].fd, reinterpret_cast<char *>(reply.data()), sizeof(reply), 0);
      auto at = stamp();
      if (n < 0) {
#ifdef _WIN32
        const bool timed_out = WSAGetLastError() == WSAETIMEDOUT;
#else
        const bool timed_out = errno == EAGAIN || errno == EWOULDBLOCK;
#endif
        if (timed_out) {
          break;
        }
        failed("load receive");
      }
      if (n < 16 || reply[0] >= rate || seen[reply[0]] || reply[1] > at ||
        n != int(Mixed ? mixed_bytes(reply[0]) : bytes) || (Mixed && reply[0] % peer_count != peer)) {
        failed("invalid or duplicate echo");
      }
      for (unsigned i = 2; i < unsigned(n) / sizeof(reply[0]); ++i) {
        if (reply[i] != (reply[0] ^ reply[1] ^ i)) {
          failed("corrupt payload");
        }
      }
      if constexpr (Mixed) {
        ++clients.received[peer];
      }
      seen[reply[0]] = true;
      latencies.push_back(at - reply[1]);
    }
    receiver_ns = Cpu::read().ns - initial.ns;
  }

  template <class Run>
  void measure(Run run)
  {
    auto start = Clock::now() + 25ms;
    const bool mixed = clients.sockets.size() > 1;
    std::jthread receiver([this, mixed] {
      mixed ? receive_replies<true>() : receive_replies<false>();
    });
    std::jthread sender([this, start, mixed] {
      mixed ? send_packets<true>(start) : send_packets<false>(start);
    });
    auto initial = Cpu::read();
    run();
    auto final = Cpu::read();
    auto stopped = Clock::now();
    sender.join();
    receiver.join();
    auto count = latencies.size();
    if (!count || count > sent || sent > rate || offered_seconds > 0.5 || stopped < start + duration) {
      failed("invalid observation");
    }
    std::sort(latencies.begin(), latencies.end());
    auto cycles = final.cycles > initial.cycles ? final.cycles - initial.cycles : 0;
    std::printf(
      R"({"cpus":[%u,%u,%u],"seconds":%.9f,"sent":%u,"received":%zu,"server_ns":%llu,"cycles":%llu,)"
      R"("sender_ns":%llu,"receiver_ns":%llu,"p50_us":%.3f,"p99_us":%.3f)",
      cores.server,
      cores.sender,
      cores.receiver,
      offered_seconds,
      sent,
      count,
      static_cast<unsigned long long>(final.ns - initial.ns),
      static_cast<unsigned long long>(cycles),
      static_cast<unsigned long long>(sender_ns),
      static_cast<unsigned long long>(receiver_ns),
      latencies[(count - 1) / 2] / 1000.,
      latencies[count - 1 - count / 100] / 1000.);
    if (mixed) {
      clients.report();
    }
  }
};

#ifdef WEAVE_PROFILE_RUNTIME
template <class Factory>
std::uint64_t frame_bytes(Factory factory)
{
  auto before = weave::detail::frame_metrics.bytes;
  auto task = factory();
  return weave::detail::frame_metrics.bytes - before;
}

void profile(weave::Context &ctx, weave::UdpSocket &socket)
{
  const auto frames = weave::detail::frame_metrics;
  const auto metrics = ctx.metrics();
  auto receive = frame_bytes([&] {
    return socket.receive_from({});
  });
  auto send = frame_bytes([&] {
    return socket.send_to({}, {});
  });
  auto receive_batch = frame_bytes([&] {
    return socket.receive_batch({});
  });
  auto send_batch = frame_bytes([&] {
    return socket.send_batch({});
  });
  // Windows counts fairness posts as submitted; Linux only counts native SQEs.
  auto callbacks = metrics.submitted;
#ifdef _WIN32
  callbacks -= metrics.fairness_posts;
#endif
  std::printf(
    R"(,"frames":%llu,"requested_bytes":%llu,"heap_allocations":%llu,"cache_hits":%llu,)"
    R"("callbacks":%llu,"inline":%llu,"frame_bytes":[%llu,%llu,%llu,%llu])",
    static_cast<unsigned long long>(frames.allocations),
    static_cast<unsigned long long>(frames.bytes),
    static_cast<unsigned long long>(frames.heap_allocations),
    static_cast<unsigned long long>(frames.cache_hits),
    static_cast<unsigned long long>(callbacks),
    static_cast<unsigned long long>(metrics.inline_completions),
    static_cast<unsigned long long>(receive),
    static_cast<unsigned long long>(send),
    static_cast<unsigned long long>(receive_batch),
    static_cast<unsigned long long>(send_batch));
}
#endif

} // namespace

int main(int argc, char **argv)
{
#ifndef _WIN32
  if (argc == 2 && std::string_view(argv[1]) == "gro-probe") {
    return probe_gro();
  }
#endif
  if (argc != 3 && argc != 4) {
    return 2;
  }
  std::string_view backend = argv[1], offered = argv[2];
  const bool mixed = argc == 4;
  if (mixed && (std::string_view(argv[3]) != "mixed" || (backend != "weave" && backend != "asio"))) {
    return 2;
  }
  unsigned rate{};
  auto parsed = std::from_chars(offered.data(), offered.data() + offered.size(), rate);
  if (parsed.ec != std::errc{} || parsed.ptr != offered.data() + offered.size() || rate < 1000 || rate > 1000000) {
    return 2;
  }
  auto cores = placement();
  pin(cores.server);
  std::size_t replies = 0;
  if (backend == "weave" || backend == "single" || backend == "multi") {
    auto ctx = weave::Context::create();
    if (!ctx) {
      failed("Context", ctx.error());
    }
    auto socket = weave::udp::bind(*ctx, {weave::IpAddress::loopback_v4(), 0}, {.multishot = backend == "multi"});
    if (!socket) {
      failed("bind", socket.error());
    }
    auto local = socket->local_endpoint();
    if (!local) {
      failed("endpoint", local.error());
    }
    Load load(cores, rate, local->port, mixed);
    load.measure([&] {
      auto result = ctx->run(weave_echo(*socket, backend != "single", &replies));
      if (!result) {
        failed("Weave echo", result.error());
      }
    });
    if (backend == "multi") {
#if defined(WEAVE_HAS_MULTISHOT_RECVMSG)
      auto &state = weave::detail::IoAccess::state(*ctx);
      if (!state.receive_group_ || state.multishot_unavailable_ || !state.receive_group_->count) {
        failed("multishot fallback, not a native measurement");
      }
#else
      failed("multishot unavailable");
#endif
    }
#ifdef WEAVE_PROFILE_RUNTIME
    profile(*ctx, *socket);
#endif
  } else if (backend == "asio" || backend == "asio_single") {
    asio::io_context io;
    Udp::socket socket(io, {asio::ip::address_v4::loopback(), 0});
    socket.non_blocking(true);
    asio::co_spawn(io, asio_echo(socket, backend == "asio", &replies), [](std::exception_ptr error) {
      if (error) {
        failed("Asio echo");
      }
    });
    Load load(cores, rate, socket.local_endpoint().port(), mixed);
    load.measure([&] {
      io.run();
    });
  } else if (backend == "native") {
    NativeEcho server;
    Load load(cores, rate, server.number);
    load.measure([&] {
      server.run();
    });
  } else {
    return 2;
  }
  if (backend != "native") {
    std::printf(R"(,"server_replies":%zu)", replies);
  }
  std::puts("}");
}
