#pragma once

#include <weave/task.hpp>
#include <weave/core/detail/chrono.hpp>

namespace weave {

/// Suspend active Weave execution until a steady-clock deadline, or fail with operation_canceled.
/// Uses the executing Context's timer queue, not a sleeping worker/helper thread; expired deadlines complete promptly.
[[nodiscard]] Task<void> sleep_until(std::chrono::steady_clock::time_point deadline);

namespace detail {

using ClockTicks = std::chrono::duration<long double, std::chrono::steady_clock::period>;

// Round up, stop at the clock's maximum and reject NaN.
Result<std::chrono::steady_clock::time_point> deadline_after(ClockTicks duration) noexcept;

} // namespace detail

/// Sleep cooperatively; the duration starts when this lazy Task executes, not when it is constructed.
/// Nonpositive durations are immediate, NaN is invalid_argument, and cancellation fails with operation_canceled.
template <class Rep, class Period>
Task<void> sleep_for(std::chrono::duration<Rep, Period> duration)
{
  auto deadline = detail::deadline_after(duration);
  if (!deadline) {
    co_await fail(deadline.error());
  }
  co_await sleep_until(*deadline);
}

} // namespace weave

#include <weave/io/detail/timeout.hpp>
