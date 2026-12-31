#pragma once

#include <weave/interrupt.hpp>
#include <weave/io.hpp>
#include <weave/log.hpp>

namespace weave {

namespace detail {

inline Task<void> stop_on_interrupt(Context &context, bool &interrupted)
{
  co_await wait_for_interrupt();
  interrupted = true;
  context.request_stop();
}

} // namespace detail

/// Run a whole program from main(): create a Context, drive the Task and return the process exit code.
/// Ctrl+C (SIGINT/SIGTERM on Linux) cancels the Task and detached work, then waits for their cleanup and
/// returns 0. A second Ctrl+C during that cleanup ends the process. Other failures print their message to
/// stderr and return 1. A Task<int> supplies its own exit code.
/// Blocks the calling thread, which must not already be running a Context. The interrupt handler is taken
/// until the Task finishes, so do not call wait_for_interrupt() inside it.
template <class T>
  requires(std::same_as<T, void> || std::same_as<T, int>)
[[nodiscard]] int run_main(Task<T> operation, ContextOptions options = {})
{
  auto ctx = Context::create(options);
  if (!ctx) {
    return report_error(ctx.error());
  }

  bool interrupted = false;
  ctx->detach(detail::stop_on_interrupt(*ctx, interrupted), [](Error error) noexcept {
    if (error != std::errc::operation_canceled) {
      static_cast<void>(report_error(error));
    }
  });

  auto result = ctx->run(std::move(operation));
  ctx->shutdown();

  if (!result) {
    const bool stopped = interrupted && result.error() == std::errc::operation_canceled;
    return stopped ? 0 : report_error(result.error());
  }
  if constexpr (std::same_as<T, int>) {
    return *result;
  } else {
    return 0;
  }
}

} // namespace weave
