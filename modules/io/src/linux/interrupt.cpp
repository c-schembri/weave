#include "socket.hpp"
#include <weave/interrupt.hpp>
#include <signal.h>
#include <unistd.h>

namespace weave {
namespace {

std::atomic_flag waiting{};
std::atomic<int> sender{-1};
static_assert(std::atomic<int>::is_always_lock_free);

// Transfer ownership exactly once, including races with cancellation. Closing the peer
// produces EOF on the ring's receive without touching a Context or frame from a handler.
void interrupt(int) noexcept
{
  const int saved = errno;
  if (int fd = sender.exchange(-1); fd >= 0) {
    ::close(fd);
  }
  errno = saved;
}

struct Registration {
  int receiver = -1;
  struct sigaction previous[2]{};
  static constexpr int signals[] = {SIGINT, SIGTERM};
  unsigned installed = 0;

  Result<void> start()
  {
    int ends[2];
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, ends) < 0) {
      return std::unexpected(Error{errno, std::generic_category()});
    }
    receiver = ends[0];
    sender.store(ends[1]);

    struct sigaction action{};
    action.sa_handler = interrupt;
    action.sa_flags = SA_RESTART;
    sigemptyset(&action.sa_mask);
    for (int signal : signals) {
      if (::sigaction(signal, &action, &previous[installed]) < 0) {
        return std::unexpected(Error{errno, std::generic_category()});
      }
      ++installed;
    }
    return {};
  }

  ~Registration()
  {
    while (installed) {
      --installed;
      detail::require(::sigaction(signals[installed], &previous[installed], nullptr) == 0);
    }
    interrupt(0);
    if (receiver >= 0) {
      ::close(receiver);
    }
    waiting.clear();
  }
};

} // namespace

Task<void> wait_for_interrupt()
{
  detail::require(detail::current_context != nullptr, "wait_for_interrupt() needs a running Context");
  if (waiting.test_and_set()) {
    co_await fail(std::errc::device_or_resource_busy);
  }
  Registration registration;
  if (auto started = registration.start(); !started) {
    co_await fail(started.error());
  }

  std::byte byte;
  detail::SocketIoAwaiter receive{detail::SocketIoAwaiter::receive, *detail::current_context, registration.receiver};
  receive.buffer = &byte;
  receive.size = 1;
  auto result = co_await receive;
  if (!result) {
    co_await fail(result.error());
  }
}

} // namespace weave
