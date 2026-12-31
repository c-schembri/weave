#include <weave/timer.hpp>
#include <cmath>

namespace weave::detail {

Result<std::chrono::steady_clock::time_point> deadline_after(ClockTicks duration) noexcept
{
  using Clock = std::chrono::steady_clock;
  const auto ticks = std::ceil(duration.count());
  if (std::isnan(ticks)) {
    return std::unexpected(std::make_error_code(std::errc::invalid_argument));
  }

  const auto now = Clock::now();
  if (ticks <= 0) {
    return now;
  }
  if (ticks >= static_cast<long double>(Clock::duration::max().count())) {
    return Clock::time_point::max();
  }

  const auto delay = Clock::duration{static_cast<Clock::rep>(ticks)};
  if (now > Clock::time_point::max() - delay) {
    return Clock::time_point::max();
  }
  return now + delay;
}

} // namespace weave::detail
