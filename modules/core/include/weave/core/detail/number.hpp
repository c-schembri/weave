#pragma once

#include <weave/types.hpp>
#include <concepts>
#include <limits>
#include <string>
#include <string_view>
#include <system_error>

// Locale-independent number text. The implementation is compiled once, because <charconv> is slow to include.
namespace weave::detail {

// Parse a whole decimal number. Returns result_out_of_range when it does not fit, or invalid_argument.
// The value is unchanged on failure.
std::errc parse_signed(std::string_view text, i64 low, i64 high, i64 &value) noexcept;
std::errc parse_unsigned(std::string_view text, u64 high, u64 &value) noexcept;
std::errc parse_number(std::string_view text, float &value) noexcept;
std::errc parse_number(std::string_view text, double &value) noexcept;
std::errc parse_number(std::string_view text, long double &value) noexcept;

template <std::integral T>
  requires(!std::same_as<T, bool> && sizeof(T) <= 8)
std::errc parse_number(std::string_view text, T &value) noexcept
{
  using Limits = std::numeric_limits<T>;
  if constexpr (std::is_signed_v<T>) {
    i64 number = 0;
    const auto error = parse_signed(text, (Limits::min)(), (Limits::max)(), number);
    if (error == std::errc{}) {
      value = static_cast<T>(number);
    }
    return error;
  } else {
    u64 number = 0;
    const auto error = parse_unsigned(text, (Limits::max)(), number);
    if (error == std::errc{}) {
      value = static_cast<T>(number);
    }
    return error;
  }
}

// Shortest text that parses back to the same value.
std::string signed_text(i64 value);
std::string unsigned_text(u64 value);
std::string number_text(float value);
std::string number_text(double value);
std::string number_text(long double value);

template <std::integral T>
  requires(!std::same_as<T, bool> && sizeof(T) <= 8)
std::string number_text(T value)
{
  if constexpr (std::is_signed_v<T>) {
    return signed_text(value);
  } else {
    return unsigned_text(value);
  }
}

} // namespace weave::detail
