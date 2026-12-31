#pragma once

#include <weave/postgres/detail/result_storage.hpp>
#include <weave/core/detail/format.hpp>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace weave::pg::detail {

/// Compact field bytes. Decoded fields point into their Row's packed message, whose arena outlives them.
/// A copy, a move out of the Row or an assignment owns independent bytes, so it never borrows that arena.
class ValueText {
  char *data_ = nullptr;
  u32 size_ = 0;
  bool owned_ = false;

  friend class ValueData;
  friend struct RowAccess;

  void release() noexcept;
  void own(std::string_view text) noexcept;

public:
  ValueText() noexcept = default;
  ValueText(std::string_view text) noexcept;
  ValueText(const ValueText &other) noexcept;
  ValueText(ValueText &&other) noexcept;
  ValueText &operator=(const ValueText &other) noexcept;
  ValueText &operator=(ValueText &&other) noexcept;
  ~ValueText();

  /// Replace the bytes. The source may alias this value.
  void assign(std::string_view text) noexcept;

  /// Pool holding independently owned bytes, or null while they belong to the Row.
  const ResultStorage *storage() const noexcept;

  char *data() noexcept
  {
    return data_;
  }

  const char *data() const noexcept
  {
    return data_;
  }

  /// Null-terminated bytes, which can also contain embedded NULs.
  const char *c_str() const noexcept
  {
    return data_;
  }

  std::size_t size() const noexcept
  {
    return size_;
  }

  bool empty() const noexcept
  {
    return size_ == 0;
  }

  char *begin() noexcept
  {
    return data_;
  }

  char *end() noexcept
  {
    return data_ + size_;
  }

  const char *begin() const noexcept
  {
    return data_;
  }

  const char *end() const noexcept
  {
    return data_ + size_;
  }

  char &front() noexcept
  {
    return data_[0];
  }

  const char &front() const noexcept
  {
    return data_[0];
  }

  char &back() noexcept
  {
    return data_[size_ - 1];
  }

  const char &back() const noexcept
  {
    return data_[size_ - 1];
  }

  char &operator[](std::size_t index) noexcept
  {
    return data_[index];
  }

  const char &operator[](std::size_t index) const noexcept
  {
    return data_[index];
  }

  operator std::string_view() const noexcept
  {
    return {data_, size_};
  }

  explicit operator std::string() const
  {
    return std::string{std::string_view{*this}};
  }

  std::string substr(std::size_t offset = 0, std::size_t count = std::string_view::npos) const
  {
    return std::string{std::string_view{*this}.substr(offset, count)};
  }

  template <class Left, class Right>
    requires(
      (std::same_as<Left, ValueText> || std::same_as<Right, ValueText>) &&
      std::convertible_to<const Left &, std::string_view> && std::convertible_to<const Right &, std::string_view>)
  friend std::string operator+(const Left &left, const Right &right)
  {
    std::string result{std::string_view{left}};
    result.append(std::string_view{right});
    return result;
  }

  friend bool operator==(const ValueText &left, const ValueText &right) noexcept
  {
    return std::string_view{left} == std::string_view{right};
  }

  template <class T>
    requires(!std::same_as<T, ValueText> && std::convertible_to<const T &, std::string_view>)
  friend bool operator==(const ValueText &left, const T &right) noexcept
  {
    return std::string_view{left} == std::string_view{right};
  }
};

template <class T>
concept ValueBytes = !std::same_as<std::remove_cvref_t<T>, ValueText> &&
  std::convertible_to<const std::remove_cvref_t<T> &, std::string_view>;

/// Optional field bytes without a separate engaged flag: a null pointer is SQL NULL, not empty text.
class ValueData {
  ValueText text_;

  friend struct RowAccess;

public:
  ValueData() noexcept = default;

  ValueData(std::nullopt_t) noexcept
  {
  }

  ValueData(ValueText text) noexcept : text_(std::move(text))
  {
  }

  template <ValueBytes T>
  ValueData(const T &text) noexcept : text_(std::string_view{text})
  {
  }

  bool has_value() const noexcept
  {
    return text_.data_ != nullptr;
  }

  explicit operator bool() const noexcept
  {
    return has_value();
  }

  ValueText &operator*() noexcept
  {
    return text_;
  }

  const ValueText &operator*() const noexcept
  {
    return text_;
  }

  ValueText *operator->() noexcept
  {
    return &text_;
  }

  const ValueText *operator->() const noexcept
  {
    return &text_;
  }

  ValueText &value() noexcept
  {
    weave::detail::require(has_value(), "value() was called on a NULL PostgreSQL value");
    return text_;
  }

  const ValueText &value() const noexcept
  {
    weave::detail::require(has_value(), "value() was called on a NULL PostgreSQL value");
    return text_;
  }

  void reset() noexcept
  {
    text_ = ValueText{};
  }

  ValueText &emplace(std::string_view text) noexcept
  {
    text_.assign(text);
    return text_;
  }

  ValueText &emplace(const char *text, std::size_t size) noexcept
  {
    return emplace(std::string_view{text, size});
  }

  friend bool operator==(const ValueData &left, const ValueData &right) noexcept
  {
    return left.has_value() == right.has_value() && left.text_ == right.text_;
  }

  friend bool operator==(const ValueData &value, std::nullopt_t) noexcept
  {
    return !value.has_value();
  }

  template <ValueBytes T>
  friend bool operator==(const ValueData &left, const T &right) noexcept
  {
    return left.has_value() && left.text_ == right;
  }
};

} // namespace weave::pg::detail

namespace std {

template <>
struct hash<weave::pg::detail::ValueText> {
  size_t operator()(const weave::pg::detail::ValueText &text) const noexcept
  {
    return hash<string_view>{}(string_view{text});
  }
};

template <same_as<char> Char>
struct formatter<weave::pg::detail::ValueText, Char> : formatter<string_view, Char> {
  template <class FormatContext>
  auto format(const weave::pg::detail::ValueText &text, FormatContext &context) const
  {
    return formatter<string_view, Char>::format(string_view{text}, context);
  }
};

} // namespace std
