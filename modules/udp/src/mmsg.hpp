#pragma once

#include "native.hpp"
#include <weave/udp.hpp>
#include <cstring>
#include <memory>
#include <netinet/udp.h>
#include <new>
#include <optional>

namespace weave::udp::detail {

// Keep the native vectors on the stack, outside the suspended frame. Recheck
// cancellation between chunks even if the socket stays continuously ready.
constexpr unsigned chunk = 8;

#ifdef UDP_SEGMENT
// Zero means no packet was submitted and the regular vector path can run.
// Use per-message control data: a concurrent send must never inherit the size.
inline Result<std::size_t> try_segmented(Native socket, std::span<const SendSlot> slots)
{
  const auto &[peer, first] = slots.front();
  const auto size = first.size();
  if (!size || size > max_payload / slots.size()) {
    return 0;
  }

  iovec buffers[chunk];
  for (std::size_t i = 0; i < slots.size(); ++i) {
    const auto &[destination, payload] = slots[i];
    if (payload.size() != size || destination != peer) {
      return 0;
    }
    buffers[i] = {const_cast<std::byte *>(payload.data()), size};
  }

  auto address = socket_address(peer);
  alignas(cmsghdr) std::byte control[CMSG_SPACE(sizeof(u16))]{};
  msghdr header{};
  header.msg_name = address.data();
  header.msg_namelen = address.size;
  header.msg_iov = buffers;
  header.msg_iovlen = slots.size();
  header.msg_control = control;
  header.msg_controllen = sizeof(control);
  auto *option = CMSG_FIRSTHDR(&header);
  option->cmsg_level = IPPROTO_UDP;
  option->cmsg_type = UDP_SEGMENT;
  option->cmsg_len = CMSG_LEN(sizeof(u16));
  const auto segment = static_cast<u16>(size);
  std::memcpy(CMSG_DATA(option), &segment, sizeof(segment));

  auto sent = ::sendmsg(socket, &header, MSG_DONTWAIT | MSG_NOSIGNAL);
  if (sent < 0) {
    // A route may allow the original datagrams but reject segmentation
    // (e.g. MTU or checksum restrictions). Never replay an accepted send.
    if (errno == EINVAL || errno == EIO || errno == EMSGSIZE || errno == EOPNOTSUPP || errno == ENOPROTOOPT) {
      return 0;
    }
    return std::unexpected(last_error());
  }
  if (static_cast<std::size_t>(sent) != size * slots.size()) {
    return std::unexpected(std::make_error_code(std::errc::message_size));
  }
  return slots.size();
}
#endif

inline Result<std::size_t> send_many(Native socket, std::span<const SendSlot> slots)
{
  slots = slots.first(std::min<std::size_t>(slots.size(), chunk));
#ifdef UDP_SEGMENT
  auto segmented = try_segmented(socket, slots);
  if (!segmented || *segmented) {
    return segmented;
  }
#endif
  mmsghdr messages[chunk];
  iovec buffers[chunk];
  SocketAddress addresses[chunk];
  unsigned count = 0;
  for (; count < slots.size(); ++count) {
    const auto &[destination, payload] = slots[count];
    if (payload.size() > max_payload) {
      break;
    }
    auto &address = addresses[count];
    address = socket_address(destination);
    buffers[count] = {const_cast<std::byte *>(payload.data()), payload.size()};
    auto &header = messages[count].msg_hdr;
    header = {};
    header.msg_name = address.data();
    header.msg_namelen = address.size;
    header.msg_iov = &buffers[count];
    header.msg_iovlen = 1;
  }
  if (!count) {
    return std::unexpected(std::make_error_code(std::errc::message_size));
  }

  // SOCK_DGRAM sends are atomic. A positive result only commits that prefix;
  // Linux does not report errno for a later failure in the same call.
  int sent = ::sendmmsg(socket, messages, count, MSG_DONTWAIT | MSG_NOSIGNAL);
  if (sent < 0) {
    return std::unexpected(last_error());
  }
  return static_cast<std::size_t>(sent);
}

// recvmmsg can dequeue packets beyond a short slot. A second iovec catches
// overflow directly, so even a later oversized packet can be delivered whole.
// Only the exceptional suffix is copied and transferred to the socket.
struct Spill {
  struct Record {
    sockaddr_in6 address;
    socklen_t length;
    unsigned size;
    std::byte bytes[max_payload];
  };
  Record records[chunk];
  unsigned next;
  unsigned count;

  BatchResult drain(std::span<ReceiveSlot> slots)
  {
    BatchResult result{};
    while (next < count && result.count < slots.size()) {
      auto &record = records[next++];
      auto &slot = slots[result.count];
      if (record.size > slot.buffer.size() || record.size > max_payload) {
        result.error = std::make_error_code(std::errc::message_size);
        break;
      }
      auto sender = socket_endpoint(reinterpret_cast<sockaddr *>(&record.address), record.length);
      if (!sender) {
        result.error = sender.error();
        break;
      }
      if (record.size) {
        std::memcpy(slot.buffer.data(), record.bytes, record.size);
      }
      slot.packet = {*sender, record.size};
      ++result.count;
    }
    return result;
  }
};

inline std::optional<BatchResult> drain_spill(std::span<ReceiveSlot> slots, std::atomic<Spill *> &pending)
{
  std::unique_ptr<Spill> spill{pending.exchange(nullptr)};
  if (!spill) {
    return std::nullopt;
  }
  auto result = spill->drain(slots);
  if (spill->next < spill->count) {
    pending.store(spill.release(), std::memory_order_release);
  }
  return result;
}

inline BatchResult receive_many(Native socket, std::span<ReceiveSlot> slots, std::atomic<Spill *> &pending)
{
  // Shared by successive synchronous drains on this thread, never across an
  // await. Reserve before dequeuing; allocation failure can still use recvmsg.
  thread_local std::unique_ptr<Spill> storage;
  if (!storage) {
    storage.reset(new (std::nothrow) Spill);
  }
  if (!storage) {
    return {};
  }

  mmsghdr messages[chunk];
  iovec buffers[chunk][2];
  unsigned count = std::min<std::size_t>(slots.size(), chunk);
  for (unsigned i = 0; i < count; ++i) {
    auto &record = storage->records[i];
    auto output = slots[i].buffer;
    auto size = std::min(output.size(), max_payload);
    buffers[i][0] = {output.data(), size};
    buffers[i][1] = {record.bytes + size, max_payload - size};
    auto &header = messages[i].msg_hdr;
    header = {};
    header.msg_name = &record.address;
    header.msg_namelen = sizeof(record.address);
    header.msg_iov = buffers[i];
    header.msg_iovlen = size == max_payload ? 1 : 2;
  }

  int n = ::recvmmsg(socket, messages, count, MSG_DONTWAIT | MSG_TRUNC, nullptr);
  if (n < 0) {
    return {0, last_error()};
  }
  for (int i = 0; i < n; ++i) {
    auto &message = messages[i];
    auto &slot = slots[i];
    auto sender = socket_endpoint(static_cast<sockaddr *>(message.msg_hdr.msg_name), message.msg_hdr.msg_namelen);
    if (!sender || message.msg_len > slot.buffer.size() || (message.msg_hdr.msg_flags & MSG_TRUNC)) {
      if (i + 1 < n) {
        storage->next = i + 1;
        storage->count = n;
        for (int j = i + 1; j < n; ++j) {
          auto &record = storage->records[j];
          record.length = messages[j].msg_hdr.msg_namelen;
          record.size = messages[j].msg_len;
          auto copied = std::min<std::size_t>(record.size, buffers[j][0].iov_len);
          if (copied) {
            std::memcpy(record.bytes, buffers[j][0].iov_base, copied);
          }
        }
        pending.store(storage.release(), std::memory_order_release);
      }
      return {static_cast<std::size_t>(i), sender ? std::make_error_code(std::errc::message_size) : sender.error()};
    }
    slot.packet = {*sender, message.msg_len};
  }
  return {static_cast<std::size_t>(n)};
}

} // namespace weave::udp::detail
