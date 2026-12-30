#pragma once
#include <mswsock.h>

namespace {

// Standalone lower-level control, not a Context or user-facing socket. A slot
// remains registered and unavailable for receive until its send CQE is consumed.
struct NativeEcho {
  static constexpr unsigned depth = 64;

  struct Slot {
    Payload payload;
    SOCKADDR_INET remote{};
    bool sending = false;
  };

  std::array<Slot, depth> slots{};
  RIO_EXTENSION_FUNCTION_TABLE api{};
  RIO_BUFFERID memory{};
  RIO_CQ cq{};
  RIO_RQ rq{};
  HANDLE port{};
  OVERLAPPED wake{};
  SOCKET socket = INVALID_SOCKET;
  unsigned short number{};

  NativeEcho()
  {
    WSADATA startup;
    if (WSAStartup(MAKEWORD(2, 2), &startup)) {
      failed("WSAStartup");
    }
    socket = WSASocketW(AF_INET, SOCK_DGRAM, IPPROTO_UDP, nullptr, 0, WSA_FLAG_REGISTERED_IO);
    GUID id = WSAID_MULTIPLE_RIO;
    DWORD returned{};
    if (socket == INVALID_SOCKET ||
      WSAIoctl(
        socket,
        SIO_GET_MULTIPLE_EXTENSION_FUNCTION_POINTER,
        &id,
        sizeof(id),
        &api,
        sizeof(api),
        &returned,
        nullptr,
        nullptr)) {
      failed("RIO unavailable", {WSAGetLastError(), std::system_category()});
    }
    sockaddr_in local{};
    local.sin_family = AF_INET;
    local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int length = sizeof(local);
    if (::bind(socket, reinterpret_cast<sockaddr *>(&local), length) ||
      getsockname(socket, reinterpret_cast<sockaddr *>(&local), &length)) {
      failed("RIO bind");
    }
    number = ntohs(local.sin_port);
    port = CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 1);
    RIO_NOTIFICATION_COMPLETION notice{};
    notice.Type = RIO_IOCP_COMPLETION;
    notice.Iocp.IocpHandle = port;
    notice.Iocp.Overlapped = &wake;
    cq = api.RIOCreateCompletionQueue(2 * depth, &notice);
    if (!port || cq == RIO_INVALID_CQ) {
      failed("RIO CQ");
    }
    rq = api.RIOCreateRequestQueue(socket, depth, 1, depth, 1, cq, cq, nullptr);
    memory = api.RIORegisterBuffer(reinterpret_cast<char *>(slots.data()), sizeof(slots));
    if (rq == RIO_INVALID_RQ || memory == RIO_INVALID_BUFFERID) {
      failed("RIO registration", {WSAGetLastError(), std::system_category()});
    }
  }

  void submit(Slot &slot, bool send, ULONG bytes)
  {
    auto offset = ULONG((&slot - slots.data()) * sizeof(Slot));
    RIO_BUF data{memory, offset, bytes};
    RIO_BUF address{memory, ULONG(offset + offsetof(Slot, remote)), sizeof(SOCKADDR_INET)};
    slot.sending = send;
    BOOL ok = send ? api.RIOSendEx(rq, &data, 1, nullptr, &address, nullptr, nullptr, 0, &slot)
                   : api.RIOReceiveEx(rq, &data, 1, nullptr, &address, nullptr, nullptr, 0, &slot);
    if (!ok) {
      failed("RIO submission", {WSAGetLastError(), std::system_category()});
    }
  }

  void run()
  {
    for (auto &slot : slots) {
      submit(slot, false, sizeof(Payload));
    }
    unsigned active = depth;
    bool closing = false;
    while (active) {
      RIORESULT results[depth];
      auto count = api.RIODequeueCompletion(cq, results, depth);
      if (count == RIO_CORRUPT_CQ) {
        failed("RIO CQ corrupt");
      }
      if (!count) {
        DWORD bytes;
        ULONG_PTR key;
        OVERLAPPED *completion{};
        if (api.RIONotify(cq) || !GetQueuedCompletionStatus(port, &bytes, &key, &completion, INFINITE) ||
          completion != &wake) {
          failed("RIO notify");
        }
        continue;
      }
      for (ULONG i = 0; i < count; ++i) {
        auto &event = results[i];
        auto &slot = *reinterpret_cast<Slot *>(event.RequestContext);
        if (!closing && event.Status) {
          failed("RIO completion", {int(event.Status), std::system_category()});
        }
        if (!closing && !slot.sending && event.BytesTransferred == 1) {
          closing = true;
          if (closesocket(socket)) {
            failed("RIO close");
          }
        }
        if (closing) {
          --active;
        } else if (slot.sending) {
          submit(slot, false, sizeof(Payload));
        } else {
          submit(slot, true, event.BytesTransferred);
        }
      }
    }
    api.RIODeregisterBuffer(memory);
    api.RIOCloseCompletionQueue(cq);
    CloseHandle(port);
    WSACleanup();
  }
};

} // namespace
