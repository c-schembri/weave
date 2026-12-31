#include "echo.hpp"
#include "benchmark_affinity.hpp"
#include <algorithm>

namespace {

void pin(DWORD_PTR mask)
{
  if (!mask || !SetThreadAffinityMask(GetCurrentThread(), mask)) {
    failed("affinity");
  }
}

void load(unsigned short port, std::size_t bytes, std::size_t window, experiment::CpuPartition masks)
{
  pin(masks.client);
  asio::io_context io;
  Udp::socket socket(io);
  asio::error_code error;
  socket.open(Udp::v4(), error);
  if (error) {
    failed("client open", error);
  }
  socket.connect({asio::ip::address_v4::loopback(), port}, error);
  if (error) {
    failed("client connect", error);
  }
  auto handle = socket.native_handle();
  DWORD timeout = 1000;
  if (setsockopt(handle, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char *>(&timeout), sizeof(timeout))) {
    failed("client timeout setup");
  }

  std::array<Payload, burst> requests;
  std::array<Clock::time_point, burst> starts;
  for (std::size_t i = 0; i < window; ++i) {
    requests[i].fill(std::byte(i + 1));
  }
  Payload reply;
  std::uint64_t base = 0;
  std::vector<double> rtts;
  rtts.reserve(250000);
  auto exchange = [&] {
    for (std::size_t i = 0; i < window; ++i) {
      const std::uint64_t seq = base + i;
      std::memcpy(requests[i].data(), &seq, sizeof(seq));
      starts[i] = Clock::now();
      if (::send(handle, reinterpret_cast<const char *>(requests[i].data()), int(bytes), 0) != int(bytes)) {
        failed("client send", {WSAGetLastError(), std::system_category()});
      }
    }
    std::array<bool, burst> seen{};
    for (std::size_t i = 0; i < window; ++i) {
      auto n = ::recv(handle, reinterpret_cast<char *>(reply.data()), int(reply.size()), 0);
      auto end = Clock::now();
      if (n != int(bytes)) {
        failed("missing or wrong-sized reply", {WSAGetLastError(), std::system_category()});
      }
      std::uint64_t seq;
      std::memcpy(&seq, reply.data(), sizeof(seq));
      auto index = seq - base;
      if (index >= window || seen[index] || std::memcmp(requests[index].data(), reply.data(), bytes)) {
        failed("invalid echo");
      }
      seen[index] = true;
      rtts.push_back(std::chrono::duration<double, std::micro>(end - starts[index]).count());
    }
    base += window;
  };
  auto warm = Clock::now() + 100ms;
  while (Clock::now() < warm) {
    exchange();
  }
  rtts.clear();
  auto begin = Clock::now();
  do {
    exchange();
  } while (Clock::now() - begin < 400ms);
  auto elapsed = std::chrono::duration<double>(Clock::now() - begin).count();
  // The control datagram is sent only after every measured reply is validated.
  if (::send(handle, ".", 1, 0) != 1) {
    failed("stop");
  }
  std::sort(rtts.begin(), rtts.end());
  std::printf(
    R"({"server_mask":%llu,"client_mask":%llu,"seconds":%.9f,"echoes":%zu,"p50_us":%.3f,"p99_us":%.3f})"
    "\n",
    static_cast<unsigned long long>(masks.peer),
    static_cast<unsigned long long>(masks.client),
    elapsed,
    rtts.size(),
    rtts[(rtts.size() - 1) / 2],
    rtts[rtts.size() - 1 - rtts.size() / 100]);
}

} // namespace

int main(int argc, char **argv)
{
  if (argc != 4) {
    return 2;
  }
  std::string_view library = argv[1], size = argv[2], mode = argv[3];
  if ((library != "weave" && library != "asio") || (size != "64" && size != "1024") ||
    (mode != "serial" && mode != "burst" && mode != "batch")) {
    return 2;
  }
  auto topology = experiment::cpu_topology();
  auto masks = experiment::partition_scaling_cpus(topology.cores, topology.allowed, 1, 1);
  pin(masks.peer);
  auto bytes = size == "64" ? 64u : 1024u;
  auto window = mode == "serial" ? 1u : burst;
  if (library == "weave") {
    auto ctx = weave::Context::create();
    if (!ctx) {
      failed("Context", ctx.error());
    }
    auto socket = weave::udp::bind(*ctx, {weave::IpAddress::loopback_v4(), 0});
    if (!socket) {
      failed("bind", socket.error());
    }
    auto endpoint = socket->local_endpoint();
    if (!endpoint) {
      failed("endpoint", endpoint.error());
    }
    std::jthread client(load, endpoint->port, bytes, window, masks);
    auto result = ctx->run(weave_echo(*socket, mode == "batch"));
    if (!result) {
      failed("Weave echo", result.error());
    }
  } else {
    asio::io_context io;
    Udp::socket socket(io, {asio::ip::address_v4::loopback(), 0});
    socket.non_blocking(true);
    asio::co_spawn(io, asio_echo(socket, mode == "batch"), [](std::exception_ptr error) {
      if (error) {
        failed("Asio echo");
      }
    });
    std::jthread client(load, socket.local_endpoint().port(), bytes, window, masks);
    io.run();
  }
}
