#include <doctest/doctest.h>
#include <array>
#include <cstdio>
#include <format>
#include <limits>
#include <memory>
#include <ostream>
#include <string>
#include <string_view>

static std::FILE *log_test_stream = nullptr;
#define WEAVE_LOG_STREAM log_test_stream
#include <weave/log.hpp>

TEST_CASE("Logging macros format records and are safe in if/else statements")
{
  std::FILE *file = nullptr;
#ifdef _MSC_VER
  REQUIRE(tmpfile_s(&file) == 0);
#else
  file = std::tmpfile();
#endif
  std::unique_ptr<std::FILE, decltype(&std::fclose)> stream(file, &std::fclose);
  REQUIRE(stream != nullptr);
  log_test_stream = stream.get();

  int calls = 0;
  if (true) {
    WEAVE_LOG_INFO("client={}", ++calls);
  } else {
    CHECK(false);
  }
  WEAVE_LOG_WARN("ready");
  WEAVE_LOG_ERROR("error={} progress=100%", "failed");
  char name[16] = "Ada";
  WEAVE_LOG_INFO("{} {:.1f} {} {{}}", name, 3.25, std::string{"text"});
  WEAVE_LOG_WARN("{}", std::make_error_code(std::errc::invalid_argument));
  WEAVE_LOG_DEBUG("debug={}", ++calls);

  std::rewind(stream.get());
  std::array<char, 256> buffer{};
  const auto size = std::fread(buffer.data(), 1, buffer.size(), stream.get());
  log_test_stream = nullptr;
  const std::string_view output(buffer.data(), size);

  std::string expected = "[INFO] client=1\n[WARN] ready\n[ERROR] error=failed progress=100%\n[INFO] Ada 3.2 text {}\n";
  expected += "[WARN] " + std::make_error_code(std::errc::invalid_argument).message() + "\n";
#ifdef NDEBUG
  CHECK(calls == 1);
#else
  CHECK(calls == 2);
  expected += "[DEBUG] debug=2\n";
#endif
  CHECK(output == expected);
}

using weave::detail::LogFormatError;
using weave::detail::LogKind;

template <class... Args>
static constexpr LogFormatError check_format(std::string_view format)
{
  return weave::detail::check_log_format(
    format,
    std::array<LogKind, sizeof...(Args)>{weave::detail::log_kind<Args>()...});
}

static_assert(check_format("{{}} 100%") == LogFormatError::none);
static_assert(check_format<int, std::string>("{} {{{}}}") == LogFormatError::none);
static_assert(check_format<int>("%d") == LogFormatError::unused_argument);
static_assert(check_format<int>("{{}}") == LogFormatError::unused_argument);
static_assert(check_format<int>("{} {}") == LogFormatError::too_few_arguments);
static_assert(check_format<int>("{") == LogFormatError::unmatched_brace);
static_assert(check_format<int>("{} }") == LogFormatError::unmatched_brace);
static_assert(check_format<int>("{0}") == LogFormatError::unsupported_placeholder);
static_assert(check_format<int>("{:{}}") == LogFormatError::unsupported_placeholder);
static_assert(check_format<int>("{:.2}") == LogFormatError::unsupported_placeholder);
static_assert(check_format<int>("{:s}") == LogFormatError::unsupported_placeholder);
static_assert(check_format<double>("{:x}") == LogFormatError::unsupported_placeholder);
static_assert(check_format<double>("{:.f}") == LogFormatError::unsupported_placeholder);
static_assert(check_format<bool>("{:+}") == LogFormatError::unsupported_placeholder);
static_assert(check_format<char>("{:05}") == LogFormatError::unsupported_placeholder);
static_assert(check_format<std::string>("{:d}") == LogFormatError::unsupported_placeholder);
static_assert(check_format<std::string>("{:+}") == LogFormatError::unsupported_placeholder);
static_assert(check_format<void *>("{:#p}") == LogFormatError::unsupported_placeholder);

TEST_CASE("Log values and formats print exactly as std::format prints them")
{
  std::FILE *file = nullptr;
#ifdef _MSC_VER
  REQUIRE(tmpfile_s(&file) == 0);
#else
  file = std::tmpfile();
#endif
  std::unique_ptr<std::FILE, decltype(&std::fclose)> stream(file, &std::fclose);
  REQUIRE(stream != nullptr);
  log_test_stream = stream.get();
  std::string expected;

  // The format reaches both checkers as a literal, so a spec that std::format rejects does not compile.
#define CHECK_SPEC(spec, value)                          \
  do {                                                   \
    WEAVE_LOG_INFO(spec, value);                         \
    expected += std::format("[INFO] " spec "\n", value); \
  } while (false)

  CHECK_SPEC("{}", true);
  CHECK_SPEC("{:>7s}", false);
  CHECK_SPEC("{:#06x}", true);
  CHECK_SPEC("{}", 'c');
  CHECK_SPEC("{:*^5c}", 'c');
  CHECK_SPEC("{:+d}", 'c');
  CHECK_SPEC("{}", std::numeric_limits<long long>::min());
  CHECK_SPEC("{}", std::numeric_limits<unsigned long long>::max());
  CHECK_SPEC("{:+08d}", 42);
  CHECK_SPEC("{: #b}", static_cast<short>(5));
  CHECK_SPEC("{:<#12X}|", 48879u);
  CHECK_SPEC("{:o}", static_cast<unsigned char>(8));
  CHECK_SPEC("{}", 0.1f);
  CHECK_SPEC("{}", 0.1);
  CHECK_SPEC("{:012.3f}", -3.14159);
  CHECK_SPEC("{:.2e}", 12345.678);
  CHECK_SPEC("{:#G}", 2.0);
  CHECK_SPEC("{:_>10}", std::string("right"));
  CHECK_SPEC("{:.3}", std::string_view("shortened"));
  CHECK_SPEC("{:10s}|", "left");
  CHECK_SPEC("{}", nullptr);
  CHECK_SPEC("{:>20p}", static_cast<const void *>(&expected));
#undef CHECK_SPEC

  std::rewind(stream.get());
  std::array<char, 2048> buffer{};
  const auto size = std::fread(buffer.data(), 1, buffer.size(), stream.get());
  log_test_stream = nullptr;
  CHECK(std::string_view(buffer.data(), size) == expected);
}

TEST_CASE("Reporting an error prints its message and returns a failure exit code")
{
  std::FILE *file = nullptr;
#ifdef _MSC_VER
  REQUIRE(tmpfile_s(&file) == 0);
#else
  file = std::tmpfile();
#endif
  std::unique_ptr<std::FILE, decltype(&std::fclose)> stream(file, &std::fclose);
  REQUIRE(stream != nullptr);

  const auto error = std::make_error_code(std::errc::invalid_argument);
  CHECK(weave::report_error(error, stream.get()) == 1);
  const weave::Result<int> failed = std::unexpected(error);
  CHECK(weave::report_error(failed, stream.get()) == 1);

  std::rewind(stream.get());
  std::array<char, 1024> buffer{};
  const auto size = std::fread(buffer.data(), 1, buffer.size(), stream.get());
  CHECK(std::string_view(buffer.data(), size) == error.message() + "\n" + error.message() + "\n");
}
