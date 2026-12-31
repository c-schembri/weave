#include <weave/core/detail/number.hpp>
#include <doctest/doctest.h>
#include <charconv>
#include <cmath>
#include <random>
#include <vector>

namespace {

template <class T>
void check_limits()
{
  using Limits = std::numeric_limits<T>;
  for (const auto expected : {(Limits::min)(), (Limits::max)(), T{0}, T{1}}) {
    const auto text = weave::detail::number_text(expected);
    CAPTURE(text);
    T value{};
    CHECK(weave::detail::parse_number(text, value) == std::errc{});
    CHECK(value == expected);
  }
}

template <class T>
void check_floating()
{
  using Limits = std::numeric_limits<T>;
  for (const auto expected : {T{0}, T(0.1), T(-1.5), (Limits::max)(), (Limits::min)()}) {
    const auto text = weave::detail::number_text(expected);
    CAPTURE(text);
    T value{};
    CHECK(weave::detail::parse_number(text, value) == std::errc{});
    CHECK(value == expected);
  }
}

} // namespace

TEST_CASE("Numbers of every width survive conversion to text and back")
{
  check_limits<signed char>();
  check_limits<unsigned char>();
  check_limits<short>();
  check_limits<unsigned short>();
  check_limits<int>();
  check_limits<unsigned int>();
  check_limits<long>();
  check_limits<unsigned long>();
  check_limits<long long>();
  check_limits<unsigned long long>();
  check_floating<float>();
  check_floating<double>();
  check_floating<long double>();
  CHECK(weave::detail::number_text(0.1) == "0.1");
  CHECK(weave::detail::number_text(0.1f) == "0.1");
}

TEST_CASE("Number parsing separates malformed text from numbers out of range")
{
  constexpr auto malformed = std::errc::invalid_argument;
  constexpr auto range = std::errc::result_out_of_range;

  signed char narrow = 5;
  CHECK(weave::detail::parse_number("127", narrow) == std::errc{});
  CHECK(weave::detail::parse_number("128", narrow) == range);
  CHECK(weave::detail::parse_number("-129", narrow) == range);
  CHECK(weave::detail::parse_number("300x", narrow) == range);
  CHECK(weave::detail::parse_number("99999999999999999999", narrow) == range);
  CHECK(narrow == 127);

  unsigned int whole = 5;
  for (const std::string_view text : {"", " 1", "1 ", "+1", "-1", "1x", "x", "0x1"}) {
    CAPTURE(text);
    CHECK(weave::detail::parse_number(text, whole) == malformed);
  }
  CHECK(weave::detail::parse_number("4294967296", whole) == range);
  CHECK(whole == 5);

  float real = 5;
  CHECK(weave::detail::parse_number("1e99", real) == range);
  CHECK(weave::detail::parse_number("1.5x", real) == malformed);
  CHECK(weave::detail::parse_number("", real) == malformed);
  CHECK(real == 5);
  CHECK(weave::detail::parse_number("inf", real) == std::errc{});
  CHECK(std::isinf(real));
}

namespace {

// The standard library's answer, with trailing text rejected.
template <class T>
std::errc reference(std::string_view text, T &value)
{
  T number{};
  const auto parsed = std::from_chars(text.data(), text.data() + text.size(), number);
  if (parsed.ec != std::errc{}) {
    return parsed.ec;
  }
  if (parsed.ptr != text.data() + text.size()) {
    return std::errc::invalid_argument;
  }
  value = number;
  return {};
}

template <class T>
void check_like_standard(std::string_view text)
{
  T expected{};
  T value{};
  const auto error = reference(text, expected);
  const auto parsed = weave::detail::parse_number(text, value);
  if (parsed != error || value != expected) {
    CAPTURE(text);
    CHECK(parsed == error);
    CHECK(value == expected);
  }
}

} // namespace

TEST_CASE("Integer parsing agrees with std::from_chars")
{
  std::mt19937_64 random{20};
  std::vector<std::string> cases = {
    "",
    "-",
    "--1",
    "-0",
    "+0",
    "00000000000000000000000000000001",
    "18446744073709551615",
    "18446744073709551616",
    "18446744073709551620",
    "184467440737095516150",
    "36893488147419103232",
    "9223372036854775807",
    "9223372036854775808",
    "-9223372036854775808",
    "-9223372036854775809",
    "99999999999999999999x"};
  constexpr std::string_view alphabet = "0123456789012345678901234567890123456789-+ x";
  for (int i = 0; i < 20000; ++i) {
    // Mix numbers near every type's limits with arbitrary text.
    const auto magnitude = random() >> (random() % 64);
    cases.push_back((random() % 2 ? "-" : "") + std::to_string(magnitude));

    std::string text;
    for (auto length = random() % 24; length != 0; --length) {
      text += alphabet[random() % alphabet.size()];
    }
    cases.push_back(std::move(text));
  }

  for (const auto &text : cases) {
    check_like_standard<signed char>(text);
    check_like_standard<unsigned char>(text);
    check_like_standard<short>(text);
    check_like_standard<unsigned short>(text);
    check_like_standard<int>(text);
    check_like_standard<unsigned int>(text);
    check_like_standard<long long>(text);
    check_like_standard<unsigned long long>(text);
  }
}
