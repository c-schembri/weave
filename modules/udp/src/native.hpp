#pragma once

#ifdef _WIN32
#include "windows/socket.hpp"
#else
#include "linux/socket.hpp"
#include <unistd.h>
#endif
#include <algorithm>
#include <cstring>
#include <limits>

namespace weave::udp::detail {

using weave::detail::IoAccess;
using weave::detail::socket_address;
using weave::detail::socket_endpoint;
using weave::detail::SocketAddress;

constexpr auto invalid_socket = std::numeric_limits<std::uintptr_t>::max();
constexpr std::size_t max_payload = 65535 - 8;

#ifdef _WIN32
using Native = SOCKET;
using Operation = weave::detail::SocketIoAwaiter<0>;

inline Error last_error()
{
  return {WSAGetLastError(), std::system_category()};
}

inline Error close_native(std::uintptr_t socket) noexcept
{
  if (closesocket(socket) != 0) {
    return last_error();
  }
  WSACleanup();
  return {};
}

inline Result<Native> open_socket(int family)
{
  WSADATA data{};
  if (auto error = WSAStartup(MAKEWORD(2, 2), &data)) {
    return std::unexpected(Error{error, std::system_category()});
  }
  auto socket = WSASocketW(family, SOCK_DGRAM, IPPROTO_UDP, nullptr, 0, WSA_FLAG_OVERLAPPED);
  if (socket == INVALID_SOCKET) {
    auto error = last_error();
    WSACleanup();
    return std::unexpected(error);
  }

  // Overlapped operations still use IOCP. Only the tail of a batch uses synchronous calls.
  u_long nonblocking = 1;
  BOOL exclusive = TRUE;
  if (ioctlsocket(socket, FIONBIO, &nonblocking) != 0 ||
    setsockopt(socket,
      SOL_SOCKET,
      SO_EXCLUSIVEADDRUSE,
      reinterpret_cast<const char *>(&exclusive),
      sizeof(exclusive)) != 0) {
    auto error = last_error();
    close_native(socket);
    return std::unexpected(error);
  }
  return socket;
}

inline Result<void> cancel_native(Context &, Native socket)
{
  if (!CancelIoEx(reinterpret_cast<HANDLE>(socket), nullptr)) {
    auto error = GetLastError();
    if (error != ERROR_NOT_FOUND) {
      return std::unexpected(Error{static_cast<int>(error), std::system_category()});
    }
  }
  return {};
}

inline Error normalize(Error error)
{
  if (error.category() == std::system_category()) {
    switch (error.value()) {
    case WSAEMSGSIZE:
    case ERROR_MORE_DATA:
      return std::make_error_code(std::errc::message_size);
    case WSAEWOULDBLOCK:
      return std::make_error_code(std::errc::operation_would_block);
    case ERROR_OPERATION_ABORTED:
      return std::make_error_code(std::errc::operation_canceled);
    }
  }
  return error;
}
#else
using Native = int;
using Operation = weave::detail::SocketIoAwaiter;

inline Error last_error()
{
  return {errno, std::generic_category()};
}

inline Error close_native(std::uintptr_t socket) noexcept
{
  if (::close(static_cast<int>(socket)) != 0 && errno != EINTR) {
    return last_error();
  }
  return {};
}

inline Result<Native> open_socket(int family)
{
  auto socket = ::socket(family, SOCK_DGRAM | SOCK_CLOEXEC, IPPROTO_UDP);
  if (socket < 0) {
    return std::unexpected(last_error());
  }
  return socket;
}

inline Result<void> cancel_native(Context &context, Native socket)
{
  IoAccess::cancel_socket(context, socket);
  return {};
}

inline Error normalize(Error error)
{
  return error;
}
#endif

// Keep every pointer referenced by the OS stable until native completion and cancellation drain.
struct Message {
  std::byte empty{};
#ifdef _WIN32
  SocketAddress address{};
  WSABUF buffer{};
#else
  // An IP datagram needs at most an IPv6 address, not sockaddr_storage.
  sockaddr_in6 address;
  iovec buffer{};
  msghdr header{};
#endif

  Message(std::span<const std::byte> payload, const Endpoint *destination)
      : Message(const_cast<std::byte *>(payload.data()), payload.size(), !destination, destination)
  {
  }

  Message(std::span<std::byte> output, bool connected)
      : Message(output.data(), std::min(output.size(), max_payload), connected, nullptr)
  {
  }

private:
  Message(void *data, std::size_t size, bool connected, const Endpoint *destination)
  {
    // An empty datagram is real I/O. Some providers reject null buffer pointers.
    if (!data) {
      data = &empty;
    }
#ifdef _WIN32
    if (destination) {
      address = socket_address(*destination);
    } else if (!connected) {
      address.size = sizeof(address.storage);
    }
    buffer = {static_cast<ULONG>(size), static_cast<char *>(data)};
#else
    buffer = {data, size};
    header.msg_iov = &buffer;
    header.msg_iovlen = 1;
    if (!connected) {
      header.msg_name = &address;
      header.msg_namelen = sizeof(address);
      if (destination) {
        auto peer = socket_address(*destination);
        std::memcpy(&address, peer.data(), peer.size);
        header.msg_namelen = peer.size;
      }
    }
#endif
  }

public:
  Message(const Message &) = delete;

  void prepare(Operation &operation)
  {
#ifdef _WIN32
    operation.buffer = buffer;
    operation.endpoint = &address;
#else
    operation.message = &header;
#endif
  }

  Result<std::size_t> receive_result(Result<std::size_t> result) const
  {
    if (!result) {
      return std::unexpected(normalize(result.error()));
    }
#ifndef _WIN32
    if (header.msg_flags & MSG_TRUNC) {
      return std::unexpected(std::make_error_code(std::errc::message_size));
    }
#endif
    return result;
  }

  Result<Endpoint> sender() const
  {
#ifdef _WIN32
    return socket_endpoint(address.data(), address.size);
#else
    return socket_endpoint(static_cast<const sockaddr *>(header.msg_name), header.msg_namelen);
#endif
  }

  Result<std::size_t> try_receive(Native socket)
  {
#ifdef _WIN32
    auto n = recvfrom(socket, buffer.buf, static_cast<int>(buffer.len), 0, address.data(), &address.size);
#else
    auto n = recvmsg(socket, &header, MSG_DONTWAIT);
#endif
    if (n < 0) {
      return std::unexpected(normalize(last_error()));
    }
    return receive_result(static_cast<std::size_t>(n));
  }

  Result<std::size_t> try_send(Native socket)
  {
#ifdef _WIN32
    auto n = sendto(socket, buffer.buf, static_cast<int>(buffer.len), 0, address.data(), address.size);
#else
    auto n = sendmsg(socket, &header, MSG_DONTWAIT | MSG_NOSIGNAL);
#endif
    if (n < 0) {
      return std::unexpected(normalize(last_error()));
    }
    return static_cast<std::size_t>(n);
  }
};

} // namespace weave::udp::detail
