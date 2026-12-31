#include <weave/core/detail/number.hpp>
#include <weave/task.hpp>
#include <charconv>
#include <cstddef>

namespace weave::detail {

namespace {

bool read_digit(const char *next, const char *end, unsigned &digit) noexcept
{
  if (next == end) {
    return false;
  }
  digit = static_cast<unsigned>(*next) - static_cast<unsigned>('0');
  return digit <= 9;
}

// Reading fields calls this for every integer. These loops cost less than std::from_chars, which pays for the call
// here. A number that overflows is out of range even when other text follows it, as with std::from_chars.
std::errc parse_magnitude(const char *next, const char *end, u64 high, u64 &value) noexcept
{
  // Any number of this many digits fits, so only longer ones need checks.
  constexpr std::ptrdiff_t safe_digits = std::numeric_limits<u64>::digits10;
  constexpr auto maximum = (std::numeric_limits<u64>::max)();
  const auto *first = next;
  const auto *safe = end - next > safe_digits ? next + safe_digits : end;
  unsigned digit = 0;
  u64 number = 0;
  while (read_digit(next, safe, digit)) {
    number = number * 10 + digit;
    ++next;
  }
  if (next == first) {
    return std::errc::invalid_argument;
  }

  if (next == safe) {
    while (read_digit(next, end, digit)) {
      if (number > (maximum - digit) / 10) {
        return std::errc::result_out_of_range;
      }
      number = number * 10 + digit;
      ++next;
    }
  }

  if (number > high) {
    return std::errc::result_out_of_range;
  }
  if (next != end) {
    return std::errc::invalid_argument;
  }
  value = number;
  return {};
}

// Infinity and NaN are numbers here, so there is no range to check.
template <class T>
std::errc parse_floating(std::string_view text, T &value) noexcept
{
  T number{};
  const auto *end = text.data() + text.size();
  const auto parsed = std::from_chars(text.data(), end, number);
  if (parsed.ec != std::errc{}) {
    return parsed.ec;
  }
  if (parsed.ptr != end) {
    return std::errc::invalid_argument;
  }
  value = number;
  return {};
}

template <class T>
std::string write(T value)
{
  char buffer[64];
  const auto written = std::to_chars(buffer, buffer + sizeof(buffer), value);
  require(written.ec == std::errc{});
  return std::string(buffer, written.ptr);
}

} // namespace

std::errc parse_signed(std::string_view text, i64 low, i64 high, i64 &value) noexcept
{
  const auto negative = !text.empty() && text.front() == '-';
  const auto limit = negative ? u64{0} - static_cast<u64>(low) : static_cast<u64>(high);
  u64 magnitude = 0;
  const auto error = parse_magnitude(text.data() + (negative ? 1 : 0), text.data() + text.size(), limit, magnitude);
  if (error == std::errc{}) {
    value = static_cast<i64>(negative ? u64{0} - magnitude : magnitude);
  }
  return error;
}

std::errc parse_unsigned(std::string_view text, u64 high, u64 &value) noexcept
{
  return parse_magnitude(text.data(), text.data() + text.size(), high, value);
}

std::errc parse_number(std::string_view text, float &value) noexcept
{
  return parse_floating(text, value);
}

std::errc parse_number(std::string_view text, double &value) noexcept
{
  return parse_floating(text, value);
}

std::errc parse_number(std::string_view text, long double &value) noexcept
{
  return parse_floating(text, value);
}

std::string signed_text(i64 value)
{
  return write(value);
}

std::string unsigned_text(u64 value)
{
  return write(value);
}

std::string number_text(float value)
{
  return write(value);
}

std::string number_text(double value)
{
  return write(value);
}

std::string number_text(long double value)
{
  return write(value);
}

} // namespace weave::detail
