#pragma once

#include <weave/core/detail/log.hpp>
#include <weave/task.hpp>
#include <cstdio>

namespace weave {

/// Print an error message and newline to the borrowed FILE; return exit status 1.
/// Synchronous, nonthrowing reporting only; this neither owns/closes stream nor propagates a Task failure.
[[nodiscard]] inline int report_error(const std::error_code &error, std::FILE *stream = stderr) noexcept
{
  (void)std::fprintf(stream, "%s\n", error.message().c_str());
  return 1;
}

/// Print the error of a failed Result. Passing a successful Result is a fatal contract violation.
template <class T>
[[nodiscard]] int report_error(const Result<T> &result, std::FILE *stream = stderr) noexcept
{
  detail::require(!result.has_value(), "report_error() needs a failed Result; check it first");
  return report_error(result.error(), stream);
}

} // namespace weave

#ifndef WEAVE_LOG_STREAM
#define WEAVE_LOG_STREAM stderr
#endif

#define WEAVE_DETAIL_LOG(level, format, ...)                                                       \
  do {                                                                                             \
    ::weave::detail::log(WEAVE_LOG_STREAM, "[" level "] " format "\n" __VA_OPT__(, ) __VA_ARGS__); \
  } while (false)

/// Log a line with std::format syntax: WEAVE_LOG_INFO("Shipment {} for {}", id, name).
/// Accepts numbers, booleans, characters, text, pointers and std::error_code, which prints its message. For other
/// types, pass the result of std::format. The format is a string literal, checked against the arguments at compile
/// time; numbered arguments, such as {0}, and widths taken from arguments are not supported. Writes synchronously to
/// WEAVE_LOG_STREAM (stderr by default); inputs are borrowed only during the call.
#define WEAVE_LOG_INFO(format, ...) WEAVE_DETAIL_LOG("INFO", format __VA_OPT__(, ) __VA_ARGS__)
/// Log a warning with std::format syntax; otherwise the same as WEAVE_LOG_INFO.
#define WEAVE_LOG_WARN(format, ...) WEAVE_DETAIL_LOG("WARN", format __VA_OPT__(, ) __VA_ARGS__)
/// Log an error with std::format syntax; does not change control flow or return an error.
#define WEAVE_LOG_ERROR(format, ...) WEAVE_DETAIL_LOG("ERROR", format __VA_OPT__(, ) __VA_ARGS__)

#ifndef NDEBUG
/// Debug-only logging with std::format syntax. In NDEBUG builds arguments are not evaluated.
#define WEAVE_LOG_DEBUG(format, ...) WEAVE_DETAIL_LOG("DEBUG", format __VA_OPT__(, ) __VA_ARGS__)
#else
/// Disabled debug logging: arguments are not evaluated in NDEBUG builds.
#define WEAVE_LOG_DEBUG(...) \
  do {                       \
  } while (false)
#endif
