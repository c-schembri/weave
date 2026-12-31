#include <weave/interrupt.hpp>
#include <weave/io.hpp>
#include "interrupt.hpp"
#include <mutex>

namespace weave {
namespace {

struct InterruptWait;
std::mutex registration;
InterruptWait *active = nullptr;

struct InterruptWait {
  Context &context;
  detail::Posted event{};
  Error error{};
  bool posted = false;
  bool registered = false;

  // Only enqueue while holding registration. The handler never resumes user code.
  void complete(Error result) noexcept
  {
    if (!posted) {
      posted = true;
      error = result;
      detail::post(context, event);
    }
  }

  struct Cancel {
    InterruptWait *wait;

    void operator()() const noexcept
    {
      std::lock_guard lock(registration);
      wait->complete(std::make_error_code(std::errc::operation_canceled));
    }
  };

  std::optional<std::stop_callback<Cancel>> cancellation;
  std::optional<std::stop_callback<Cancel>> shutdown;

  bool await_ready() const noexcept
  {
    return false;
  }

  template <class P>
  bool await_suspend(std::coroutine_handle<P> continuation)
  {
    event.executor = detail::current_executor;
    event.state = continuation.address();
    event.invoke = [](void *state) noexcept {
      std::coroutine_handle<>::from_address(state).resume();
    };
    {
      std::lock_guard lock(registration);
      if (active) {
        error = std::make_error_code(std::errc::device_or_resource_busy);
        return false;
      }
      if (!SetConsoleCtrlHandler(detail::console_interrupt, TRUE)) {
        error = Error{static_cast<int>(GetLastError()), std::system_category()};
        return false;
      }
      active = this;
      registered = true;
    }

    cancellation.emplace(continuation.promise().cancellation.native_token(), Cancel{this});
    shutdown.emplace(detail::context_cancellation(context).native_token(), Cancel{this});
    return true;
  }

  Error await_resume() noexcept
  {
    if (!registered) {
      return error;
    }

    cancellation.reset();
    shutdown.reset();
    // Keep the slot reserved, but allow an in-flight callback to finish during removal.
    auto removed = SetConsoleCtrlHandler(detail::console_interrupt, FALSE);
    auto code = removed ? ERROR_SUCCESS : GetLastError();

    std::lock_guard lock(registration);
    active = nullptr;
    if (!removed && !error) {
      return Error{static_cast<int>(code), std::system_category()};
    }
    return error;
  }
};

} // namespace

BOOL WINAPI detail::console_interrupt(DWORD event) noexcept
{
  if (event != CTRL_C_EVENT && event != CTRL_BREAK_EVENT) {
    return FALSE;
  }
  std::lock_guard lock(registration);
  if (!active) {
    return FALSE;
  }
  active->complete({});
  return TRUE;
}

Task<void> wait_for_interrupt()
{
  detail::require(detail::current_context != nullptr, "wait_for_interrupt() needs a running Context");
  InterruptWait wait{*detail::current_context};
  if (auto error = co_await wait) {
    co_await fail(error);
  }
}

} // namespace weave
