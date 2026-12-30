#pragma once

#include <weave/redis/connection.hpp>
#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstring>
#include <limits>
#include "numbers.hpp"

namespace weave::redis::detail {

// Private transport-independent reader: the same bounded parser serves sockets and in-memory fuzz inputs.
template <class Stream>
class Reader {
  Stream &stream_;
  const Options &options_;
  std::array<std::byte, 8192> input_{};
  std::size_t begin_ = 0;
  std::size_t end_ = 0;
  std::size_t remaining_bytes_ = 0;
  std::size_t remaining_values_ = 0;

  static Error protocol() noexcept
  {
    return make_error_code(ClientError::protocol);
  }

  static Error limit() noexcept
  {
    return make_error_code(ClientError::resource_limit);
  }

  static Result<std::size_t> length(std::string_view text)
  {
    if (text.empty() || text.front() < '0' || text.front() > '9') {
      return std::unexpected(protocol());
    }

    std::size_t value = 0;
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
    if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size()) {
      return std::unexpected(protocol());
    }

    return value;
  }

  static Result<i64> integer(std::string_view text)
  {
    if (!text.empty() && text.front() == '+') {
      text.remove_prefix(1);
      if (text.empty() || text.front() == '-') {
        return std::unexpected(protocol());
      }
    }
    if (text.empty()) {
      return std::unexpected(protocol());
    }

    i64 value = 0;
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
    if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size()) {
      return std::unexpected(protocol());
    }

    return value;
  }

  static Result<f64> real(std::string_view text)
  {
    return parse_real(text);
  }

  Task<void> fill()
  {
    begin_ = 0;
    end_ = co_await stream_.read(input_);
    if (end_ == 0) {
      co_await fail(std::errc::connection_reset);
    }
  }

  Task<std::string> line()
  {
    std::string output;
    bool carriage_return = false;

    for (;;) {
      if (begin_ == end_) {
        co_await fill();
      }

      while (begin_ < end_) {
        if (remaining_bytes_ == 0) {
          co_await fail(limit());
        }
        --remaining_bytes_;
        const auto letter = static_cast<char>(input_[begin_++]);

        if (carriage_return) {
          if (letter != '\n') {
            co_await fail(protocol());
          }
          co_return output;
        }

        if (letter == '\r') {
          carriage_return = true;
        } else {
          if (letter == '\n') {
            co_await fail(protocol());
          }
          if (output.size() == options_.max_line_bytes) {
            co_await fail(limit());
          }
          output.push_back(letter);
        }
      }
    }
  }

  Task<void> read(std::span<std::byte> output)
  {
    if (output.size() > remaining_bytes_) {
      co_await fail(limit());
    }

    remaining_bytes_ -= output.size();
    while (!output.empty()) {
      if (begin_ == end_) {
        co_await fill();
      }

      const auto count = (std::min)(output.size(), end_ - begin_);
      std::memcpy(output.data(), input_.data() + begin_, count);
      begin_ += count;
      output = output.subspan(count);
    }
  }

  Task<void> append_blob(std::string &text, std::size_t count)
  {
    if (remaining_bytes_ < 2 || count > remaining_bytes_ - 2 || count > text.max_size() - text.size()) {
      co_await fail(limit());
    }

    const auto previous = text.size();
    text.resize(previous + count);
    co_await read(std::as_writable_bytes(std::span{text}).subspan(previous));

    std::array<std::byte, 2> tail{};
    co_await read(tail);
    if (tail[0] != std::byte{'\r'} || tail[1] != std::byte{'\n'}) {
      co_await fail(protocol());
    }
  }

  Task<Value> parse(std::string header, std::size_t depth, bool push_allowed)
  {
    if (depth > options_.max_depth || remaining_values_ == 0) {
      co_await fail(limit());
    }
    --remaining_values_;
    if (header.empty()) {
      co_await fail(protocol());
    }

    const auto type = header.front();
    const auto body = std::string_view{header}.substr(1);
    const bool resp3 = options_.protocol == Protocol::resp3;
    Value value;

    if (type == '+' || type == '-') {
      value.kind = type == '+' ? ValueKind::simple_string : ValueKind::error;
      value.text = body;
    } else if (type == ':') {
      auto number = integer(body);
      if (!number) {
        co_await fail(number.error());
      }

      value.kind = ValueKind::integer;
      value.integer = *number;
    } else if (resp3 && type == '_') {
      if (!body.empty()) {
        co_await fail(protocol());
      }

      value.kind = ValueKind::null;
    } else if (resp3 && type == '#') {
      if (body != "t" && body != "f") {
        co_await fail(protocol());
      }

      value.kind = ValueKind::boolean;
      value.boolean = body == "t";
    } else if (resp3 && type == ',') {
      auto number = real(body);
      if (!number) {
        co_await fail(number.error());
      }

      value.kind = ValueKind::real;
      value.real = *number;
    } else if (resp3 && type == '(') {
      auto digits = body;
      if (!digits.empty() && (digits.front() == '+' || digits.front() == '-')) {
        digits.remove_prefix(1);
      }
      if (digits.empty() || digits.find_first_not_of("0123456789") != std::string_view::npos) {
        co_await fail(protocol());
      }

      value.kind = ValueKind::big_number;
      value.text = body;
    } else if (type == '$' || (resp3 && (type == '!' || type == '='))) {
      if (type == '$' && body == "-1") {
        co_return value;
      }

      value.kind = type == '$' ? ValueKind::bulk_string : ValueKind::bulk_error;
      if (body == "?" && type == '$' && resp3) {
        for (;;) {
          auto chunk = co_await line();
          if (chunk.empty() || chunk.front() != ';') {
            co_await fail(protocol());
          }

          auto count = length(std::string_view{chunk}.substr(1));
          if (!count) {
            co_await fail(count.error());
          }
          if (*count == 0) {
            break;
          }

          co_await append_blob(value.text, *count);
        }
      } else {
        auto count = length(body);
        if (!count) {
          co_await fail(count.error());
        }
        co_await append_blob(value.text, *count);
      }

      if (type == '=') {
        if (value.text.size() < 4 || value.text[3] != ':') {
          co_await fail(protocol());
        }

        value.kind = ValueKind::verbatim_string;
        value.format = value.text.substr(0, 3);
        value.text.erase(0, 4);
      }
    } else if (type == '*' || (resp3 && (type == '%' || type == '~' || type == '>' || type == '|'))) {
      if (type == '*' && body == "-1") {
        value.kind = ValueKind::null_array;
        co_return value;
      }
      if (type == '>' && !push_allowed) {
        co_await fail(protocol());
      }

      const bool pairs = type == '%' || type == '|';
      const bool streamed = body == "?" && resp3 && (type == '*' || type == '~' || type == '%');
      value.kind = ValueKind::array;
      if (type == '%') {
        value.kind = ValueKind::map;
      }
      if (type == '~') {
        value.kind = ValueKind::set;
      }
      if (type == '>') {
        value.kind = ValueKind::push;
      }

      if (streamed) {
        for (;;) {
          auto next = co_await line();
          if (next == ".") {
            break;
          }
          value.elements.push_back(co_await parse(std::move(next), depth + 1, false));
        }
        if (pairs && value.elements.size() % 2 != 0) {
          co_await fail(protocol());
        }
      } else {
        auto count = length(body);
        if (!count) {
          co_await fail(count.error());
        }

        if (pairs) {
          if (*count > remaining_values_ / 2) {
            co_await fail(limit());
          }
          *count *= 2;
        }

        if (*count > remaining_values_ || *count > remaining_bytes_ / 3 || *count > value.elements.max_size() ||
          (*count != 0 && depth == options_.max_depth)) {
          co_await fail(limit());
        }

        value.elements.reserve(*count);
        for (std::size_t index = 0; index < *count; ++index) {
          value.elements.push_back(co_await next(depth + 1, false));
        }
      }

      if (type == '|') {
        // Attributes decorate the next value, including nested elements and top-level pushes.
        auto decorated = co_await next(depth + 1, push_allowed);
        value.elements.insert(
          value.elements.end(),
          std::make_move_iterator(decorated.attributes.begin()),
          std::make_move_iterator(decorated.attributes.end()));
        decorated.attributes = std::move(value.elements);
        co_return decorated;
      }

      if (type == '>') {
        if (value.elements.empty()) {
          co_await fail(protocol());
        }

        const auto kind = value.elements.front().kind;
        const bool named_push = kind == ValueKind::simple_string || kind == ValueKind::bulk_string;
        if (!named_push) {
          co_await fail(protocol());
        }
      }
    } else {
      co_await fail(protocol());
    }

    co_return value;
  }

public:
  Reader(Stream &stream, const Options &options) : stream_(stream), options_(options)
  {
  }

  void reset_budget() noexcept
  {
    remaining_bytes_ = options_.max_response_bytes;
    remaining_values_ = options_.max_values;
  }

  std::size_t remaining_bytes() const noexcept
  {
    return remaining_bytes_;
  }

  bool buffered() const noexcept
  {
    return begin_ != end_;
  }

  Task<Value> next(std::size_t depth = 0, bool push_allowed = true)
  {
    co_await cancellation_point();

    auto header = co_await line();
    co_return co_await parse(std::move(header), depth, push_allowed);
  }
};

} // namespace weave::redis::detail
