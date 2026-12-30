#pragma once

#include <weave/redis/error.hpp>
#include <weave/types.hpp>
#include <charconv>
#include <cmath>
#include <limits>
#include <string>
#include <string_view>

namespace weave::redis::detail {

inline Result<f64> parse_real(std::string_view text)
{
  const auto invalid = std::unexpected(make_error_code(ClientError::protocol));
  if (text == "inf" || text == "+inf") {
    return std::numeric_limits<f64>::infinity();
  }
  if (text == "-inf") {
    return -std::numeric_limits<f64>::infinity();
  }
  if (text == "nan") {
    return std::numeric_limits<f64>::quiet_NaN();
  }

  if (!text.empty() && text.front() == '+') {
    text.remove_prefix(1);
    if (!text.empty() && text.front() == '-') {
      return invalid;
    }
  }
  if (text.empty()) {
    return invalid;
  }

  std::size_t position = text.front() == '-' ? 1 : 0;
  auto digits = [&]() {
    const auto start = position;
    while (position < text.size() && text[position] >= '0' && text[position] <= '9') {
      ++position;
    }

    return position != start;
  };

  if (!digits()) {
    return invalid;
  }

  if (position < text.size() && text[position] == '.') {
    ++position;
    if (!digits()) {
      return invalid;
    }
  }

  if (position < text.size() && (text[position] == 'e' || text[position] == 'E')) {
    ++position;
    if (position < text.size() && (text[position] == '+' || text[position] == '-')) {
      ++position;
    }
    if (!digits()) {
      return invalid;
    }
  }
  if (position != text.size()) {
    return invalid;
  }

  f64 value = 0;
  const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value, std::chars_format::general);
  if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size() || !std::isfinite(value)) {
    return invalid;
  }

  return value;
}

inline Result<std::string> format_score(f64 score)
{
  if (std::isnan(score)) {
    return std::unexpected(make_error_code(ClientError::invalid_command));
  }
  if (std::isinf(score)) {
    return score < 0 ? "-inf" : "+inf";
  }

  char buffer[64];
  const auto converted = std::to_chars(buffer, buffer + sizeof(buffer), score, std::chars_format::general);
  if (converted.ec != std::errc{}) {
    return std::unexpected(make_error_code(ClientError::invalid_command));
  }

  return std::string{buffer, converted.ptr};
}

inline bool decimal(std::string_view text) noexcept
{
  if (text.empty() || text.front() < '0' || text.front() > '9') {
    return false;
  }

  u64 value = 0;
  const auto converted = std::from_chars(text.data(), text.data() + text.size(), value);
  return converted.ec == std::errc{} && converted.ptr == text.data() + text.size();
}

inline bool stream_id(std::string_view text) noexcept
{
  const auto separator = text.find('-');
  return separator != std::string_view::npos && decimal(text.substr(0, separator)) &&
    decimal(text.substr(separator + 1));
}

} // namespace weave::redis::detail
