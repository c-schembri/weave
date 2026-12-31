#pragma once

#include <weave/types.hpp>
#include <array>
#include <concepts>
#include <cstddef>
#include <cstdio>
#include <string_view>
#include <system_error>
#include <type_traits>

// <format> is one of the slowest standard headers to compile. This header checks a format against its arguments and
// erases their types; only log.cpp includes <format>.
namespace weave::detail {

enum class LogKind : u8 {
  boolean,
  character,
  signed_integer,
  unsigned_integer,
  single_float,
  double_float,
  text,
  pointer,
  error
};

/// One borrowed log argument. Valid only during the logging call.
struct LogValue {
  LogKind kind;

  union {
    bool boolean;
    char character;
    i64 signed_integer;
    u64 unsigned_integer;
    f32 single_float;
    f64 double_float;
    std::string_view text;
    const void *pointer;
    const std::error_code *error;
  };
};

template <class T>
concept LogInteger = std::integral<T> && !std::same_as<T, wchar_t> && !std::same_as<T, char8_t> &&
  !std::same_as<T, char16_t> && !std::same_as<T, char32_t> && sizeof(T) <= sizeof(u64);

template <class T>
consteval LogKind log_kind()
{
  if constexpr (std::same_as<T, bool>) {
    return LogKind::boolean;
  } else if constexpr (std::same_as<T, char>) {
    return LogKind::character;
  } else if constexpr (LogInteger<T>) {
    return std::is_signed_v<T> ? LogKind::signed_integer : LogKind::unsigned_integer;
  } else if constexpr (std::same_as<T, float>) {
    return LogKind::single_float;
  } else if constexpr (std::same_as<T, double>) {
    return LogKind::double_float;
  } else if constexpr (std::same_as<T, std::error_code>) {
    return LogKind::error;
  } else if constexpr (std::convertible_to<const T &, std::string_view>) {
    return LogKind::text;
  } else {
    static_assert(
      std::same_as<T, void *> || std::same_as<T, const void *> || std::same_as<T, std::nullptr_t>,
      "WEAVE_LOG_* accepts numbers, booleans, characters, text, void pointers and std::error_code. "
      "Pass other types through std::format first.");
    return LogKind::pointer;
  }
}

template <class T>
LogValue log_value(const T &value) noexcept
{
  constexpr LogKind kind = log_kind<T>();
  if constexpr (kind == LogKind::boolean) {
    return {.kind = kind, .boolean = value};
  } else if constexpr (kind == LogKind::character) {
    return {.kind = kind, .character = value};
  } else if constexpr (kind == LogKind::signed_integer) {
    return {.kind = kind, .signed_integer = value};
  } else if constexpr (kind == LogKind::unsigned_integer) {
    return {.kind = kind, .unsigned_integer = value};
  } else if constexpr (kind == LogKind::single_float) {
    return {.kind = kind, .single_float = value};
  } else if constexpr (kind == LogKind::double_float) {
    return {.kind = kind, .double_float = value};
  } else if constexpr (kind == LogKind::error) {
    return {.kind = kind, .error = &value};
  } else if constexpr (kind == LogKind::text) {
    return {.kind = kind, .text = value};
  } else {
    return {.kind = kind, .pointer = value};
  }
}

enum class LogFormatError : u8 {
  none,
  unmatched_brace,
  too_few_arguments,
  unused_argument,
  unsupported_placeholder
};

/// Check the part of a placeholder after its colon. Accepts only what std::format accepts for this kind of value.
constexpr bool valid_log_spec(std::string_view spec, LogKind kind)
{
  auto take = [&spec](std::string_view accepted) {
    if (spec.empty() || !accepted.contains(spec.front())) {
      return false;
    }
    spec.remove_prefix(1);
    return true;
  };
  auto take_number = [&spec, &take] {
    std::size_t before = spec.size();
    while (take("0123456789")) {
    }
    return before - spec.size();
  };

  constexpr std::string_view alignments = "<>^";
  if (spec.size() >= 2 && alignments.contains(spec[1])) {
    if (static_cast<unsigned char>(spec[0]) >= 0x80) {
      return false;
    }
    spec.remove_prefix(2);
  } else {
    take(alignments);
  }

  bool numeric_option = take("+- ");
  numeric_option |= take("#");
  numeric_option |= take("0");
  if (take_number() > 3) {
    return false;
  }

  bool precision = take(".");
  if (precision) {
    std::size_t digits = take_number();
    if (digits == 0 || digits > 3) {
      return false;
    }
  }

  constexpr std::string_view integer_types = "bBdoxX";
  bool as_integer = !spec.empty() && integer_types.contains(spec.front());
  switch (kind) {
  case LogKind::boolean:
  case LogKind::character:
    if (!as_integer) {
      take(kind == LogKind::boolean ? "s" : "c");
      return spec.empty() && !numeric_option && !precision;
    }
    [[fallthrough]];
  case LogKind::signed_integer:
  case LogKind::unsigned_integer:
    take(integer_types);
    return spec.empty() && !precision;
  case LogKind::single_float:
  case LogKind::double_float:
    take("aAeEfFgG");
    return spec.empty();
  case LogKind::text:
  case LogKind::error:
    take("s");
    return spec.empty() && !numeric_option;
  case LogKind::pointer:
    take("p");
    return spec.empty() && !numeric_option && !precision;
  }
  return false;
}

template <std::size_t N>
constexpr LogFormatError check_log_format(std::string_view format, const std::array<LogKind, N> &kinds)
{
  std::size_t used = 0;
  for (std::size_t i = 0; i < format.size(); ++i) {
    if (format[i] != '{' && format[i] != '}') {
      continue;
    }
    if (i + 1 < format.size() && format[i + 1] == format[i]) {
      ++i;
      continue;
    }

    std::size_t end = format.find('}', i);
    if (format[i] == '}' || end == std::string_view::npos) {
      return LogFormatError::unmatched_brace;
    }
    if (used == N) {
      return LogFormatError::too_few_arguments;
    }

    std::string_view placeholder = format.substr(i + 1, end - i - 1);
    if (!placeholder.empty() && (placeholder.front() != ':' || !valid_log_spec(placeholder.substr(1), kinds[used]))) {
      return LogFormatError::unsupported_placeholder;
    }
    ++used;
    i = end;
  }
  return used == N ? LogFormatError::none : LogFormatError::unused_argument;
}

// Not constexpr: calling one stops compilation, and its name explains the mistake.
inline void log_format_has_an_unmatched_brace()
{
}

inline void log_format_has_more_placeholders_than_arguments()
{
}

inline void log_format_has_no_placeholder_for_an_argument()
{
}

inline void log_format_has_a_placeholder_that_does_not_fit_its_argument()
{
}

template <class... Args>
struct LogFormat {
  std::string_view text;

  template <class S>
    requires std::convertible_to<const S &, std::string_view>
  consteval LogFormat(const S &format) : text(format)
  {
    switch (check_log_format(text, std::array<LogKind, sizeof...(Args)>{log_kind<Args>()...})) {
    case LogFormatError::none:
      break;
    case LogFormatError::unmatched_brace:
      log_format_has_an_unmatched_brace();
      break;
    case LogFormatError::too_few_arguments:
      log_format_has_more_placeholders_than_arguments();
      break;
    case LogFormatError::unused_argument:
      log_format_has_no_placeholder_for_an_argument();
      break;
    case LogFormatError::unsupported_placeholder:
      log_format_has_a_placeholder_that_does_not_fit_its_argument();
      break;
    }
  }
};

/// Format and write one line. The format must have passed check_log_format for these values.
void write_log(std::FILE *stream, std::string_view format, const LogValue *values) noexcept;

template <class... Args>
void log(std::FILE *stream, LogFormat<std::type_identity_t<Args>...> format, const Args &...args) noexcept
{
  const std::array<LogValue, sizeof...(Args)> values{log_value(args)...};
  write_log(stream, format.text, values.data());
}

} // namespace weave::detail
