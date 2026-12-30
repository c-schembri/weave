#pragma once
#include <liburing.h>

namespace {

// One owner, one multishot recvmsg and a provided-buffer ring. Send completions
// return the selected buffers to the ring, never the receive completions.
struct NativeEcho {
  static constexpr unsigned depth = 64;
  static constexpr unsigned receive = depth, cancel = depth + 1;

  struct Slot {
    struct {
      io_uring_recvmsg_out message;
      sockaddr_storage address;
      Payload bytes;
    } data{};

    iovec payload{};
    msghdr reply{};
  };

  std::array<Slot, depth> slots{};
  io_uring ring{};
  io_uring_buf_ring *buffers{};
  msghdr header{};
  int socket = -1;
  unsigned short number{};

  NativeEcho()
  {
    socket = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, IPPROTO_UDP);
    sockaddr_in local{};
    local.sin_family = AF_INET;
    local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t size = sizeof(local);
    if (socket < 0 || ::bind(socket, reinterpret_cast<sockaddr *>(&local), size) ||
      getsockname(socket, reinterpret_cast<sockaddr *>(&local), &size)) {
      failed("multishot bind");
    }
    number = ntohs(local.sin_port);
    if (io_uring_queue_init(4 * depth, &ring, 0)) {
      failed("ring setup");
    }
    int error{};
    buffers = io_uring_setup_buf_ring(&ring, depth, 1, 0, &error);
    if (!buffers) {
      failed("buffer ring unavailable", {-error, std::generic_category()});
    }
    header.msg_namelen = sizeof(sockaddr_storage);
    for (unsigned i = 0; i < depth; ++i) {
      recycle(i);
    }
  }

  void recycle(unsigned i)
  {
    auto &data = slots[i].data;
    io_uring_buf_ring_add(buffers, &data, sizeof(data), i, depth - 1, 0);
    io_uring_buf_ring_advance(buffers, 1);
  }

  io_uring_sqe *entry()
  {
    auto *sqe = io_uring_get_sqe(&ring);
    if (!sqe) {
      failed("SQ capacity");
    }
    return sqe;
  }

  void run()
  {
    bool receiving = false, cancelling = false, stopping = false;
    unsigned sends = 0;
    while (!stopping || receiving || cancelling || sends) {
      if (!receiving && !stopping && sends < depth) {
        auto *sqe = entry();
        io_uring_prep_recvmsg_multishot(sqe, socket, &header, 0);
        sqe->flags |= IOSQE_BUFFER_SELECT;
        sqe->buf_group = 1;
        io_uring_sqe_set_data64(sqe, receive);
        receiving = true;
      }
      int submitted = io_uring_submit_and_wait(&ring, 1);
      if (submitted == -EINTR) {
        continue;
      }
      if (submitted < 0) {
        failed("submit", {-submitted, std::generic_category()});
      }

      unsigned head, count = 0;
      io_uring_cqe *event;
      io_uring_for_each_cqe(&ring, head, event)
      {
        ++count;
        auto tag = io_uring_cqe_get_data64(event);
        int size = event->res;
        if (tag == cancel) {
          if (size && size != -ENOENT && size != -EALREADY) {
            failed("cancel receive", {-size, std::generic_category()});
          }
          cancelling = false;
        } else if (tag < depth) {
          if (size != int(slots[tag].payload.iov_len)) {
            failed("send completion", {-size, std::generic_category()});
          }
          --sends;
          recycle(tag);
        } else {
          receiving = (event->flags & IORING_CQE_F_MORE) != 0;
          if (size == -ENOBUFS || (stopping && size == -ECANCELED)) {
            continue;
          }
          auto id = event->flags >> IORING_CQE_BUFFER_SHIFT;
          if (size < 0 || !(event->flags & IORING_CQE_F_BUFFER) || id >= depth) {
            failed("multishot receive", {-size, std::generic_category()});
          }
          auto &slot = slots[id];
          auto *msg = io_uring_recvmsg_validate(&slot.data, size, &header);
          if (!msg) {
            failed("short multishot header");
          }
          if (msg->namelen != sizeof(sockaddr_in) || (msg->flags & MSG_TRUNC) ||
            msg->payloadlen != io_uring_recvmsg_payload_length(msg, size, &header)) {
            std::fprintf(
              stderr,
              "multishot size=%d address=%u flags=%u payload=%u\n",
              size,
              msg->namelen,
              msg->flags,
              msg->payloadlen);
            std::fprintf(stderr, "buffer=%u flags=%u family=%d\n", id, event->flags, slot.data.address.ss_family);
            failed("multishot message");
          }
          if (msg->payloadlen == 1 || stopping) {
            if (!stopping && receiving) {
              auto *sqe = entry();
              io_uring_prep_cancel64(sqe, receive, 0);
              io_uring_sqe_set_data64(sqe, cancel);
              cancelling = true;
            }
            stopping = true;
            continue;
          }
          slot.payload = {io_uring_recvmsg_payload(msg, &header), msg->payloadlen};
          slot.reply.msg_name = io_uring_recvmsg_name(msg);
          slot.reply.msg_namelen = msg->namelen;
          slot.reply.msg_iov = &slot.payload;
          slot.reply.msg_iovlen = 1;
          auto *sqe = entry();
          io_uring_prep_sendmsg(sqe, socket, &slot.reply, MSG_NOSIGNAL);
          io_uring_sqe_set_data64(sqe, id);
          ++sends;
        }
      }
      io_uring_cq_advance(&ring, count);
    }
    if (io_uring_free_buf_ring(&ring, buffers, depth, 1)) {
      failed("buffer ring release");
    }
    io_uring_queue_exit(&ring);
    ::close(socket);
  }
};

} // namespace
