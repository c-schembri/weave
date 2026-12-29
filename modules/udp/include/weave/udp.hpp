#pragma once

#include <weave/address.hpp>
#include <weave/io.hpp>
#include <atomic>
#include <span>

namespace weave {

class UdpSocket;

namespace detail {
struct ReceiveGroup;
}

namespace udp {

namespace detail {
struct Spill;
}

/// IPv6 sockets are v6-only by default. Broadcast transmission requires explicit opt-in.
struct BindOptions {
  bool ipv6_only = true;
  bool broadcast = false;
  /// Request bounded Linux multishot for batches of at least 16 slots. Falls
  /// back to ordinary receives when unsupported or another reader holds the group.
  bool multishot = false;
};

/// One complete datagram. The sender is owned; size zero is a packet, not EOF.
struct Datagram {
  Endpoint sender;
  std::size_t size = 0;
};

/// Borrow an independent writable buffer. Only completed slots receive new metadata.
struct ReceiveSlot {
  std::span<std::byte> buffer;
  Datagram packet{};
};

/// One destination and a borrowed, immutable datagram payload.
struct SendSlot {
  Endpoint destination;
  std::span<const std::byte> buffer;
};

/// Completed prefix and any error after it. Never replay the completed prefix.
struct BatchResult {
  std::size_t count;
  Error error{};
};

/// Bind synchronously on the Context owner; port zero selects an ephemeral port.
/// The Context must outlive the socket and its operations.
Result<UdpSocket> bind(Context &context, Endpoint local, BindOptions options = {});
/// Lazily bind on the executing Context. Execution without a Context is a contract violation.
Task<UdpSocket> bind(Endpoint local, BindOptions options = {});
/// Bind a numeric IP on the executing Context. The literal is borrowed through setup; no DNS.
Task<UdpSocket> bind(const char *address, u16 port, BindOptions options = {});

} // namespace udp

/// Move-only datagram socket. Tasks borrow this socket and their buffers through completion,
/// including cancellation. Execute on the owner or within its work-stealing domain.
/// Independent transfers may overlap; serialize setup, moves and cleanup with all users.
class UdpSocket {
public:
  /// Transfer an idle socket. Never move or destroy it while a Task still borrows it.
  UdpSocket(UdpSocket &&other) noexcept;
  UdpSocket(const UdpSocket &) = delete;
  /// Close the drained socket on a compatible thread.
  ~UdpSocket();

  /// Query the current local address and port synchronously.
  Result<Endpoint> local_endpoint() const;
  /// Associate an idle socket with one numeric peer synchronously. Drain any retained
  /// batched packets first. No handshake or delivery guarantee.
  Result<void> connect(Endpoint peer);
  /// Join a multicast group synchronously on an idle, unconnected socket.
  /// Uses the default IPv4 interface or the IPv6 group's scope ID (zero selects the default).
  Result<void> join_multicast(IpAddress group);
  /// Leave a group synchronously using the same address and scope as the join.
  Result<void> leave_multicast(IpAddress group);

  /// Send one complete datagram to a copied destination on an unconnected socket.
  Task<void> send_to(Endpoint destination, std::span<const std::byte> buffer);
  /// Receive one datagram and its sender on an unconnected socket. Oversize packets are
  /// consumed and fail with message_size; discard any bytes written in that case.
  Task<udp::Datagram> receive_from(std::span<std::byte> buffer);
  /// Send one complete datagram to the connected peer, including an empty payload.
  Task<void> send(std::span<const std::byte> buffer);
  /// Receive from the connected peer; zero is valid. Truncation fails with message_size.
  Task<std::size_t> receive(std::span<std::byte> buffer);

  /// Borrow unconnected send slots. Await the first, then send immediately writable packets.
  /// A failure before any progress fails the Task. Otherwise inspect the returned prefix and error.
  Task<udp::BatchResult> send_batch(std::span<const udp::SendSlot> slots);
  /// Borrow unconnected receive slots. Await one packet, then drain available packets without waiting.
  /// Inspect the completed prefix and error; a truncated packet is consumed but not counted.
  /// Linux retains later dequeued packets for the next receive_from or receive_batch.
  /// Discard buffer contents beyond the completed prefix; only its metadata is updated.
  Task<udp::BatchResult> receive_batch(std::span<udp::ReceiveSlot> slots);

  /// Request cancellation of outstanding native operations; still join their Tasks.
  Result<void> cancel();
  /// Close synchronously. Returns operation_in_progress while transfers are active.
  Result<void> close();

private:
  friend Result<UdpSocket> udp::bind(Context &, Endpoint, udp::BindOptions);

  struct Transfer;

  UdpSocket(Context &context, std::uintptr_t socket, bool skip_success) noexcept
      : context_(&context), socket_(socket), skip_success_(skip_success)
  {
  }

  Error check_transfer(bool connected) const;
  Result<void> membership(IpAddress group, bool join);
  Task<void> send_impl(Endpoint destination, bool connected, std::span<const std::byte> buffer);
  udp::BatchResult send_ready(std::span<const udp::SendSlot> slots, std::size_t done, const CancelToken &token);
  udp::BatchResult receive_ready(std::span<udp::ReceiveSlot> slots, std::size_t done, const CancelToken &token);
  Task<udp::BatchResult> receive_regular(std::span<udp::ReceiveSlot> slots);
  Task<udp::BatchResult> receive_multiple(std::span<udp::ReceiveSlot> slots);

  Context *context_;
  std::uintptr_t socket_;
  std::atomic<std::size_t> active_{0};
#if defined(__linux__)
  std::atomic<udp::detail::Spill *> spill_{nullptr};
  std::atomic<detail::ReceiveGroup *> queued_{nullptr};
  bool multishot_ = false;
#endif
  bool connected_ = false;
  bool skip_success_ = false;
};

} // namespace weave
