#include "native.hpp"
#ifdef __linux__
#include "mmsg.hpp"
#endif
#include <weave/udp.hpp>
#include <cstring>

namespace weave {

namespace {

using namespace udp::detail;

// Bound immediate work per resumption even when a socket stays continuously readable.
constexpr std::size_t batch_limit = 64;

struct Active {
  std::atomic<std::size_t> &count;

  explicit Active(std::atomic<std::size_t> &count) : count(count)
  {
    ++count;
  }

  ~Active()
  {
    --count;
  }
};

Error send_error(Result<std::size_t> result, std::size_t size)
{
  if (!result) {
    return normalize(result.error());
  }
  // Never split a short send into a second packet.
  if (*result != size) {
    return std::make_error_code(std::errc::message_size);
  }
  return {};
}

Result<udp::Datagram> packet(const Message &message, std::size_t size)
{
  auto sender = message.sender();
  if (!sender) {
    return std::unexpected(sender.error());
  }
  return udp::Datagram{*sender, size};
}

udp::BatchResult prefix(std::size_t count, Error error)
{
  if (error == std::errc::operation_would_block || error == std::errc::resource_unavailable_try_again) {
    error.clear();
  }
  return {count, error};
}

#ifdef __linux__
// Leave the fairness boundary to the regular awaiter so it can post the
// continuation. No synchronous batch can cross a suspension or migration.
bool can_start_inline(Context &ctx)
{
  return IoAccess::state(ctx).options_.skip_successful_completions &&
    detail::inline_budget + 1 < Operation::inline_limit;
}

Error inline_error(Error error, const CancelToken &token, Context &ctx)
{
  if (error == std::errc::interrupted && (token.stop_requested() || ctx.stop_requested())) {
    return std::make_error_code(std::errc::operation_canceled);
  }
  return error;
}
#endif

#if defined(WEAVE_HAS_MULTISHOT_RECVMSG)
// Copy only complete packets. A truncated packet is consumed, but later
// completions remain available to the next receive on this socket.
udp::BatchResult deliver(
  detail::ReceiveGroup &group,
  std::span<udp::ReceiveSlot> slots,
  std::atomic<detail::ReceiveGroup *> &queued)
{
  udp::BatchResult result{};
  while (group.next < group.count && result.count < slots.size()) {
    auto [id, size] = group.entries[group.next++];
    auto &record = group.buffers[id];
    auto *message = io_uring_recvmsg_validate(&record, size, &group.header);
    if (!message || message->namelen > sizeof(record.address)) {
      result.error = size < 0 ? Error{-size, std::generic_category()} : std::make_error_code(std::errc::io_error);
      break;
    }
    auto &slot = slots[result.count];
    if ((message->flags & MSG_TRUNC) || message->payloadlen > slot.buffer.size() ||
      message->payloadlen > io_uring_recvmsg_payload_length(message, size, &group.header)) {
      result.error = std::make_error_code(std::errc::message_size);
      break;
    }
    auto sender = socket_endpoint(static_cast<sockaddr *>(io_uring_recvmsg_name(message)), message->namelen);
    if (!sender) {
      result.error = sender.error();
      break;
    }
    if (message->payloadlen) {
      std::memcpy(slot.buffer.data(), io_uring_recvmsg_payload(message, &group.header), message->payloadlen);
    }
    slot.packet = {*sender, message->payloadlen};
    ++result.count;
  }
  if (group.next != group.count) {
    queued.store(&group, std::memory_order_release);
  } else {
    group.release();
  }
  return result;
}
#endif

} // namespace

// Pending batch heads share the single-transfer awaiter. Ready packets
// never register an additional pending operation.
struct UdpSocket::Transfer {
  Message message;
  Operation operation;

  Transfer(UdpSocket &socket, std::span<std::byte> buffer)
      : message(buffer, socket.connected_),
#ifdef _WIN32
        operation(
          socket.connected_ ? Operation::receive : Operation::receive_from,
          *socket.context_,
          socket.socket_,
          socket.skip_success_)
#else
        operation(Operation::receive_message, *socket.context_, static_cast<Native>(socket.socket_))
#endif
  {
    message.prepare(operation);
  }

  Transfer(UdpSocket &socket, std::span<const std::byte> buffer, const Endpoint *destination)
      : message(buffer, destination),
#ifdef _WIN32
        operation(
          destination ? Operation::send_to : Operation::send,
          *socket.context_,
          socket.socket_,
          socket.skip_success_)
#else
        operation(Operation::send_message, *socket.context_, static_cast<Native>(socket.socket_))
#endif
  {
    message.prepare(operation);
  }

  Result<udp::Datagram> received(Result<std::size_t> result) const
  {
    auto size = message.receive_result(result);
    if (!size) {
      return std::unexpected(size.error());
    }
    return packet(message, *size);
  }
};

Result<UdpSocket> udp::bind(Context &context, Endpoint local, BindOptions options)
{
  IoAccess::check_thread(context);
  if (context.stop_requested()) {
    return std::unexpected(std::make_error_code(std::errc::operation_canceled));
  }

  auto address = socket_address(local);
  auto socket = open_socket(address.data()->sa_family);
  if (!socket) {
    return std::unexpected(socket.error());
  }
#ifdef _WIN32
  auto attached = weave::detail::attach_socket(context, *socket);
#else
  auto attached = IoAccess::attach(context, *socket, false);
#endif
  if (!attached) {
    close_native(*socket);
    return std::unexpected(normalize(attached.error()));
  }

  UdpSocket result(context, *socket, *attached);
#if defined(WEAVE_HAS_MULTISHOT_RECVMSG)
  result.multishot_ = options.multishot;
#endif
  if (local.address.is_v6()) {
    int only = options.ipv6_only;
    if (setsockopt(*socket, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char *>(&only), sizeof(only)) != 0) {
      return std::unexpected(last_error());
    }
  }
  if (options.broadcast) {
    int enabled = 1;
    if (setsockopt(*socket, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char *>(&enabled), sizeof(enabled)) != 0) {
      return std::unexpected(last_error());
    }
  }
  if (::bind(*socket, address.data(), address.size) != 0) {
    return std::unexpected(last_error());
  }
  return result;
}

Task<UdpSocket> udp::bind(Endpoint local, BindOptions options)
{
  auto *context = weave::detail::current_context;
  weave::detail::require(context != nullptr, "udp::bind() and udp::connect() need a running Context, or pass one");
  co_await cancellation_point();
  auto socket = udp::bind(*context, local, options);
  if (!socket) {
    co_await fail(socket.error());
  }
  co_return std::move(*socket);
}

Task<UdpSocket> udp::bind(const char *address, u16 port, BindOptions options)
{
  weave::detail::require(
    weave::detail::current_context != nullptr,
    "udp::bind() and udp::connect() need a running Context, or pass one");
  if (!address) {
    co_await fail(std::errc::invalid_argument);
  }
  auto local = Endpoint::parse(address, port);
  if (!local) {
    co_await fail(local.error());
  }
  co_return co_await udp::bind(*local, options);
}

UdpSocket::UdpSocket(UdpSocket &&other) noexcept
    : context_(other.context_), connected_(other.connected_), skip_success_(other.skip_success_)
{
  detail::require(other.active_ == 0, "a UdpSocket was moved while an operation was pending");
  socket_ = std::exchange(other.socket_, invalid_socket);
#ifdef __linux__
  spill_ = other.spill_.exchange(nullptr);
#endif
#if defined(WEAVE_HAS_MULTISHOT_RECVMSG)
  multishot_ = other.multishot_;
  if (multishot_) {
    queued_ = other.queued_.exchange(nullptr);
  }
#endif
}

UdpSocket::~UdpSocket()
{
  detail::require(static_cast<bool>(close()));
}

Result<void> UdpSocket::close()
{
  IoAccess::check_thread(*context_);
  if (active_ != 0) {
    return std::unexpected(std::make_error_code(std::errc::operation_in_progress));
  }
  if (socket_ == invalid_socket) {
    return {};
  }
  auto closed = IoAccess::close(*context_, socket_, close_native);
  if (closed) {
    socket_ = invalid_socket;
#ifdef __linux__
    delete spill_.exchange(nullptr);
#endif
#if defined(WEAVE_HAS_MULTISHOT_RECVMSG)
    if (auto *group = queued_.exchange(nullptr)) {
      group->release();
    }
#endif
  }
  return closed;
}

Result<void> UdpSocket::cancel()
{
  IoAccess::check_thread(*context_);
  if (socket_ == invalid_socket) {
    return std::unexpected(std::make_error_code(std::errc::bad_file_descriptor));
  }
  return cancel_native(*context_, static_cast<Native>(socket_));
}

Result<Endpoint> UdpSocket::local_endpoint() const
{
  IoAccess::check_thread(*context_);
  if (socket_ == invalid_socket) {
    return std::unexpected(std::make_error_code(std::errc::bad_file_descriptor));
  }
  SocketAddress address{};
  address.size = sizeof(address.storage);
  if (getsockname(static_cast<Native>(socket_), address.data(), &address.size) != 0) {
    return std::unexpected(last_error());
  }
  return socket_endpoint(address.data(), address.size);
}

Result<void> UdpSocket::connect(Endpoint peer)
{
  IoAccess::check_thread(*context_);
  if (socket_ == invalid_socket) {
    return std::unexpected(std::make_error_code(std::errc::bad_file_descriptor));
  }
  if (active_ != 0) {
    return std::unexpected(std::make_error_code(std::errc::operation_in_progress));
  }
#ifdef __linux__
  if (queued_.load() || spill_.load()) {
    return std::unexpected(std::make_error_code(std::errc::operation_in_progress));
  }
#endif
  if (connected_) {
    return std::unexpected(std::make_error_code(std::errc::already_connected));
  }
  if (peer.port == 0) {
    return std::unexpected(std::make_error_code(std::errc::invalid_argument));
  }
  if (context_->stop_requested()) {
    return std::unexpected(std::make_error_code(std::errc::operation_canceled));
  }
  auto address = socket_address(peer);
  if (::connect(static_cast<Native>(socket_), address.data(), address.size) != 0) {
    return std::unexpected(last_error());
  }
  connected_ = true;
  return {};
}

Result<void> UdpSocket::join_multicast(IpAddress group)
{
  return membership(group, true);
}

Result<void> UdpSocket::leave_multicast(IpAddress group)
{
  return membership(group, false);
}

Result<void> UdpSocket::membership(IpAddress group, bool join)
{
  IoAccess::check_thread(*context_);
  if (socket_ == invalid_socket) {
    return std::unexpected(std::make_error_code(std::errc::bad_file_descriptor));
  }
  if (active_ != 0) {
    return std::unexpected(std::make_error_code(std::errc::operation_in_progress));
  }
  if (connected_) {
    return std::unexpected(std::make_error_code(std::errc::already_connected));
  }
  auto socket = static_cast<Native>(socket_);
  auto bytes = group.bytes();
  if (group.is_v4()) {
    if ((bytes.front() & 0xf0) != 0xe0) {
      return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    }
    ip_mreq request{};
    std::memcpy(&request.imr_multiaddr, bytes.data(), bytes.size());
    int option = join ? IP_ADD_MEMBERSHIP : IP_DROP_MEMBERSHIP;
    if (setsockopt(socket, IPPROTO_IP, option, reinterpret_cast<const char *>(&request), sizeof(request)) != 0) {
      return std::unexpected(last_error());
    }
  } else {
    if (bytes.front() != 0xff) {
      return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    }
    ipv6_mreq request{};
    std::memcpy(&request.ipv6mr_multiaddr, bytes.data(), bytes.size());
    request.ipv6mr_interface = group.scope_id();
    int option = join ? IPV6_JOIN_GROUP : IPV6_LEAVE_GROUP;
    if (setsockopt(socket, IPPROTO_IPV6, option, reinterpret_cast<const char *>(&request), sizeof(request)) != 0) {
      return std::unexpected(last_error());
    }
  }
  return {};
}

Error UdpSocket::check_transfer(bool connected) const
{
  IoAccess::check_execution(*context_);
  if (socket_ == invalid_socket) {
    return std::make_error_code(std::errc::bad_file_descriptor);
  }
  if (connected != connected_) {
    return std::make_error_code(connected ? std::errc::not_connected : std::errc::already_connected);
  }
  return {};
}

Task<void> UdpSocket::send_to(Endpoint destination, std::span<const std::byte> buffer)
{
  return send_impl(destination, false, buffer);
}

Task<void> UdpSocket::send(std::span<const std::byte> buffer)
{
  return send_impl({}, true, buffer);
}

Task<void> UdpSocket::send_impl(Endpoint destination, bool connected, std::span<const std::byte> buffer)
{
  if (auto error = check_transfer(connected)) {
    co_await fail(error);
  }
  if (buffer.size() > max_payload) {
    co_await fail(std::errc::message_size);
  }

  Active guard(active_);
  Transfer transfer(*this, buffer, connected ? nullptr : &destination);
  auto result = co_await transfer.operation;
  if (auto error = send_error(result, buffer.size())) {
    co_await fail(error);
  }
}

Task<udp::Datagram> UdpSocket::receive_from(std::span<std::byte> buffer)
{
  if (auto error = check_transfer(false)) {
    co_await fail(error);
  }
  Active guard(active_);
#ifdef __linux__
  if (spill_.load(std::memory_order_acquire) || queued_.load(std::memory_order_acquire)) {
    co_await cancellation_point();
    if (context_->stop_requested()) {
      co_await fail(std::errc::operation_canceled);
    }
    udp::ReceiveSlot slot{buffer};
    if (auto result = drain_spill({&slot, 1}, spill_)) {
      if (result->error) {
        co_await fail(result->error);
      }
      co_return slot.packet;
    }
#if defined(WEAVE_HAS_MULTISHOT_RECVMSG)
    if (auto *group = queued_.exchange(nullptr)) {
      auto result = deliver(*group, {&slot, 1}, queued_);
      if (result.error) {
        co_await fail(result.error);
      }
      co_return slot.packet;
    }
#endif
  }
#endif
  Transfer transfer(*this, buffer);
  auto received = transfer.received(co_await transfer.operation);
  if (!received) {
    co_await fail(received.error());
  }
  co_return *received;
}

Task<std::size_t> UdpSocket::receive(std::span<std::byte> buffer)
{
  if (auto error = check_transfer(true)) {
    co_await fail(error);
  }
  Active guard(active_);
  Transfer transfer(*this, buffer);
  auto result = transfer.message.receive_result(co_await transfer.operation);
  if (!result) {
    co_await fail(result.error());
  }
  co_return *result;
}

Task<udp::BatchResult> UdpSocket::send_batch(std::span<const udp::SendSlot> slots)
{
  if (auto error = check_transfer(false)) {
    co_await fail(error);
  }
  if (slots.empty()) {
    co_await fail(std::errc::invalid_argument);
  }
  Active guard(active_);
  const auto &token = co_await detail::GetCancellationReference{};
#ifdef __linux__
  const bool attempted = can_start_inline(*context_);
  if (attempted) {
    auto ready = send_ready(slots, 0, token);
#if defined(WEAVE_PROFILE_RUNTIME)
    auto &metrics = IoAccess::state(*context_).metrics_;
    IoAccess::count(*context_, metrics.write_calls);
    if (ready.count) {
      IoAccess::count(*context_, metrics.write_bytes, slots.front().buffer.size());
    }
#endif
    if (ready.count) {
      detail::require(Operation::complete_inline(*context_));
      co_return ready;
    }
    if (ready.error) {
      co_await fail(inline_error(ready.error, token, *context_));
    }
  }
#endif
  {
    const auto &first = slots.front();
    if (first.buffer.size() > max_payload) {
      co_await fail(std::errc::message_size);
    }
    Transfer transfer(*this, first.buffer, &first.destination);
#ifdef __linux__
    transfer.operation.try_inline = !attempted;
#endif
    auto result = co_await transfer.operation;
    if (auto error = send_error(result, first.buffer.size())) {
      co_await fail(error);
    }
  }
  co_return send_ready(slots, 1, token);
}

udp::BatchResult UdpSocket::send_ready(std::span<const udp::SendSlot> slots, std::size_t done, const CancelToken &token)
{
  auto limit = std::min(slots.size(), batch_limit);
  for (std::size_t i = done; i < limit;) {
    if (token.stop_requested() || context_->stop_requested()) {
      return prefix(i, std::make_error_code(std::errc::operation_canceled));
    }
#ifdef __linux__
    if (limit - i > 1) {
      auto sent = send_many(static_cast<Native>(socket_), slots.subspan(i, limit - i));
      if (!sent) {
        return prefix(i, sent.error());
      }
      if (!*sent) {
        return udp::BatchResult{i};
      }
      i += *sent;
      continue;
    }
#endif
    const auto &[destination, buffer] = slots[i];
    if (buffer.size() > max_payload) {
      return prefix(i, std::make_error_code(std::errc::message_size));
    }
    Message message(buffer, &destination);
    if (auto error = send_error(message.try_send(static_cast<Native>(socket_)), buffer.size())) {
      return prefix(i, error);
    }
    ++i;
  }
  return udp::BatchResult{limit};
}

Task<udp::BatchResult> UdpSocket::receive_batch(std::span<udp::ReceiveSlot> slots)
{
#if defined(WEAVE_HAS_MULTISHOT_RECVMSG)
  if (multishot_) {
    return receive_multiple(slots);
  }
#endif
  return receive_regular(slots);
}

#if defined(WEAVE_HAS_MULTISHOT_RECVMSG)
Task<udp::BatchResult> UdpSocket::receive_multiple(std::span<udp::ReceiveSlot> slots)
{
  if (auto error = check_transfer(false)) {
    co_await fail(error);
  }
  if (slots.empty()) {
    co_await fail(std::errc::invalid_argument);
  }
  co_await cancellation_point();
  if (context_->stop_requested()) {
    co_await fail(std::errc::operation_canceled);
  }

  Active guard(active_);
  if (auto *queued = queued_.exchange(nullptr)) {
    auto result = deliver(*queued, slots, queued_);
    if (!result.count) {
      co_await fail(result.error);
    }
    co_return result;
  }

  if (slots.size() >= detail::ReceiveGroup::depth) {
    Operation read(Operation::multishot, *context_, static_cast<Native>(socket_));
    auto status = co_await read;
    auto *group = static_cast<detail::ReceiveGroup *>(read.operation.provider);
    if (group && group->count) {
      auto result = deliver(*group, slots, queued_);
      if (!result.count) {
        co_await fail(result.error);
      }
      if (!result.error && !status) {
        result.error = status.error();
      }
      co_return result;
    }
    if (group) {
      group->release();
    }
    if (!status && status.error() != std::errc::operation_not_supported) {
      co_await fail(status.error());
    }
  }
  co_return co_await receive_regular(slots);
}
#endif

Task<udp::BatchResult> UdpSocket::receive_regular(std::span<udp::ReceiveSlot> slots)
{
  if (auto error = check_transfer(false)) {
    co_await fail(error);
  }
  if (slots.empty()) {
    co_await fail(std::errc::invalid_argument);
  }
  Active guard(active_);
#ifdef __linux__
  if (spill_.load(std::memory_order_acquire)) {
    co_await cancellation_point();
    if (context_->stop_requested()) {
      co_await fail(std::errc::operation_canceled);
    }
    if (auto result = drain_spill(slots, spill_)) {
      if (!result->count) {
        co_await fail(result->error);
      }
      co_return *result;
    }
  }
#endif
  const auto &token = co_await detail::GetCancellationReference{};
#ifdef __linux__
  const bool attempted = can_start_inline(*context_);
  if (attempted) {
    auto ready = receive_ready(slots, 0, token);
#if defined(WEAVE_PROFILE_RUNTIME)
    auto &metrics = IoAccess::state(*context_).metrics_;
    IoAccess::count(*context_, metrics.read_calls);
    if (ready.count) {
      IoAccess::count(*context_, metrics.read_bytes, slots.front().packet.size);
    }
#endif
    if (ready.count || ready.error == std::errc::message_size) {
      detail::require(Operation::complete_inline(*context_));
      if (ready.count) {
        co_return ready;
      }
    }
    if (ready.error) {
      co_await fail(inline_error(ready.error, token, *context_));
    }
  }
#endif
  {
    Transfer transfer(*this, slots.front().buffer);
#ifdef __linux__
    transfer.operation.try_inline = !attempted;
#endif
    auto received = transfer.received(co_await transfer.operation);
    if (!received) {
      co_await fail(received.error());
    }
    slots.front().packet = *received;
  }
  co_return receive_ready(slots, 1, token);
}

udp::BatchResult UdpSocket::receive_ready(std::span<udp::ReceiveSlot> slots, std::size_t done, const CancelToken &token)
{
  auto limit = std::min(slots.size(), batch_limit);
  for (std::size_t i = done; i < limit;) {
    if (token.stop_requested() || context_->stop_requested()) {
      return prefix(i, std::make_error_code(std::errc::operation_canceled));
    }
#ifdef __linux__
    // Only the sole active transfer can start a vector drain. Overlapping
    // readers use scalar receives rather than competing to publish a suffix.
    if (limit - i > 1 && !multishot_ && active_.load() == 1 && !spill_.load()) {
      auto tail = receive_many(static_cast<Native>(socket_), slots.subspan(i, limit - i), spill_);
      i += tail.count;
      if (tail.error) {
        return prefix(i, tail.error);
      }
      if (tail.count) {
        if (tail.count < chunk) {
          return udp::BatchResult{i};
        }
        continue;
      }
    }
#endif
    Message message(slots[i].buffer, false);
    auto n = message.try_receive(static_cast<Native>(socket_));
    if (!n) {
      return prefix(i, n.error());
    }
    auto result = packet(message, *n);
    if (!result) {
      return prefix(i, result.error());
    }
    slots[i].packet = *result;
    ++i;
  }
  return udp::BatchResult{limit};
}

} // namespace weave
