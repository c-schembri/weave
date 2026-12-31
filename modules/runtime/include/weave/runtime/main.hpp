#pragma once

#include <weave/main.hpp>
#include <weave/runtime.hpp>
#include <atomic>

namespace weave {

/// Worker threads for run_main(). One main task gains nothing from pinned workers, so these always steal work.
/// Create a Runtime yourself to choose the scheduler.
struct MainOptions {
  std::size_t workers = 0; // Zero uses hardware_concurrency(), or one if unknown.
  ContextOptions context{};
  IoLayout io_layout = IoLayout::sharded;
};

namespace detail {

inline Task<void> stop_on_interrupt(Runtime &runtime, std::atomic<bool> &interrupted)
{
  co_await wait_for_interrupt();
  interrupted = true;
  runtime.request_stop();
}

} // namespace detail

/// Run a whole program on several worker threads: run_main(serve(8080), {.workers = 4}).
/// Exit codes, Ctrl+C and cleanup match the single-threaded run_main(). Independent tasks run in parallel,
/// so protect data they share. Blocks the calling thread, which must not already be running a Context.
template <class T>
  requires(std::same_as<T, void> || std::same_as<T, int>)
[[nodiscard]] int run_main(Task<T> operation, MainOptions options)
{
  auto runtime = Runtime::create({
    .workers = options.workers,
    .scheduler = Scheduler::work_stealing,
    .context = options.context,
    .io_layout = options.io_layout,
  });
  if (!runtime) {
    return report_error(runtime);
  }

  std::atomic<bool> interrupted = false;
  runtime->detach(detail::stop_on_interrupt(*runtime, interrupted), [](Error error) noexcept {
    detail::report_interrupt_failure(error);
  });

  auto result = runtime->run(std::move(operation));
  runtime->shutdown();
  return detail::exit_code(result, interrupted);
}

} // namespace weave
