#pragma once

#include <weave/task.hpp>
#include <optional>
#include <utility>

namespace weave::db {

/// The next row of a stream, or empty after the last one: while (auto row = co_await rows.next()).
/// It is a std::optional<Row> that also reads columns directly, as in row["id"]. Owns the row; Fields borrow it.
/// Reading a column of an empty NextRow is a fatal contract violation.
template <class Row>
class NextRow : public std::optional<Row> {
  const Row &row() const noexcept
  {
    weave::detail::require(this->has_value(), "the stream has no more rows; check the row before reading it");
    return **this;
  }

public:
  using std::optional<Row>::optional;

  /// Take the row out of an optional returned by other row readers.
  NextRow(std::optional<Row> row) noexcept(std::is_nothrow_move_constructible_v<Row>)
      : std::optional<Row>(std::move(row))
  {
  }

  /// Select a column by index, name or handle, exactly like the row itself.
  template <class Selector>
  [[nodiscard]] decltype(auto) operator[](const Selector &selector) const &
  {
    return row()[selector];
  }

  template <class Selector>
  void operator[](const Selector &) const && = delete;

  /// Map the row to a struct and return a checked Result.
  template <class T>
  [[nodiscard]] Result<T> as() const &
  {
    return row().template as<T>();
  }

  template <class T>
  Result<T> as() const && = delete;

  /// co_await to take the as<T>() value, or fail the enclosing Task with the mapping error.
  template <class T>
  [[nodiscard]] auto unwrap_as() const &
  {
    return unwrap(as<T>());
  }

  template <class T>
  auto unwrap_as() const && = delete;
};

} // namespace weave::db
