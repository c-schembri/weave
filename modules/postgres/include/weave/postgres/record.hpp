#pragma once

#include <weave/postgres/connection.hpp>
#include <weave/postgres/detail/row_shape.hpp>
#include <weave/database/record.hpp>
#include <weave/database/selection.hpp>

namespace weave::pg {

namespace detail {

template <class T>
Parameter bind_parameter(T &&value)
{
  using U = std::remove_cvref_t<T>;
  if constexpr (std::same_as<U, Parameter>) {
    return std::forward<T>(value);
  } else if constexpr (std::same_as<U, std::nullopt_t> || std::same_as<U, std::nullptr_t>) {
    return {};
  } else if constexpr (OptionalValue<U>::value) {
    return value ? bind_parameter(*std::forward<T>(value)) : Parameter{};
  } else if constexpr (std::same_as<U, bool>) {
    return {.data = value ? "true" : "false"};
  } else if constexpr (primitive_value<U> && std::is_arithmetic_v<U>) {
    char buffer[64];
    auto converted = std::to_chars(buffer, buffer + sizeof(buffer), value);
    weave::detail::require(converted.ec == std::errc{});
    return {.data = std::string(buffer, converted.ptr)};
  } else {
    static_assert(std::convertible_to<T, std::string_view>, "Expected a PostgreSQL parameter or text value");
    if constexpr (std::is_pointer_v<U>) {
      if (!value) {
        return {};
      }
    }
    return {.data = std::string(std::forward<T>(value))};
  }
}

template <class T>
inline constexpr bool owning_column = [] {
  if constexpr (OptionalValue<T>::value) {
    return owning_column<typename OptionalValue<T>::Type>;
  } else {
    return primitive_value<T> && !std::same_as<T, std::string_view>;
  }
}();

template <class T>
inline constexpr bool owning_record = []<class... Members>(std::tuple<Members...> *) {
  return (owning_column<std::remove_cvref_t<Members>> && ...);
}(static_cast<typename RowShape<T>::Members *>(nullptr));

template <class T>
Result<T> decode_owned(const Row &row)
{
  if constexpr (primitive_value<T>) {
    static_assert(owning_column<T>, "Select std::string instead of borrowing a temporary result");
    return row.template get<T>(0);
  } else {
    static_assert(owning_record<T>, "Query records must own their fields; use std::string, not std::string_view");
    return row.template as<T>();
  }
}

// The nested execute Task already holds the session borrow before initial suspension.
// Its result storage dies here, so no decoded field may borrow wire bytes.
template <class T, bool Optional>
Task<std::conditional_t<Optional, std::optional<T>, T>> decode_single(Task<ResultSet> operation)
{
  auto result = co_await std::move(operation);
  if (result.kind != ResultKind::tuples || (primitive_value<T> && result.columns.size() != 1)) {
    co_await fail(make_error_code(DecodeError::unexpected_shape));
  }
  if (result.rows.empty()) {
    if constexpr (Optional) {
      co_return std::optional<T>{};
    } else {
      co_await fail(make_error_code(DecodeError::no_rows));
    }
  }
  if (result.rows.size() > 1) {
    co_await fail(make_error_code(DecodeError::too_many_rows));
  }

  auto decoded = decode_owned<T>(result.rows[0]);
  if (!decoded) {
    co_await fail(decoded.error());
  }
  if constexpr (Optional) {
    co_return std::optional<T>{std::in_place, std::move(*decoded)};
  } else {
    co_return std::move(*decoded);
  }
}

template <class T>
Task<std::vector<T>> decode_all(Task<ResultSet> operation)
{
  auto result = co_await std::move(operation);
  if (result.kind != ResultKind::tuples || (primitive_value<T> && result.columns.size() != 1)) {
    co_await fail(make_error_code(DecodeError::unexpected_shape));
  }

  std::vector<T> values;
  values.reserve(result.rows.size());
  for (const auto &row : result.rows) {
    values.push_back(co_await unwrap(decode_owned<T>(row)));
  }
  co_return std::move(values);
}

template <class T, class Selectors>
Result<T> decode_record(const Row &row, const Selectors &selectors)
{
  return db::detail::decode_record<T, RowShape<T>>(row, selectors);
}

} // namespace detail

/// Build owning positional parameters for execute and prepared statements without SQL interpolation.
/// Copy text and lvalues, move rvalue strings/Parameters, encode numbers and bool as inferred text.
/// nullptr, nullopt and empty optionals bind SQL NULL. Pass Parameter for explicit OID or binary format.
template <class... Args>
std::vector<Parameter> params(Args &&...args)
{
  std::vector<Parameter> values;
  values.reserve(sizeof...(Args));
  (values.push_back(detail::bind_parameter(std::forward<Args>(args))), ...);
  return values;
}

template <class... Args>
  requires(sizeof...(Args) > 0 && (detail::Bindable<Args> && ...))
Task<ResultSet> Connection::execute(std::string sql, Args &&...args)
{
  return execute(std::move(sql), params(std::forward<Args>(args)...));
}

template <class... Args>
  requires(sizeof...(Args) > 0 && (detail::Bindable<Args> && ...))
Task<RowStream> Connection::stream(std::string sql, Args &&...args)
{
  return stream(std::move(sql), params(std::forward<Args>(args)...));
}

template <class T, class... Args>
Task<std::vector<T>> Connection::query_all(std::string sql, Args &&...args)
{
  return detail::decode_all<T>(execute(std::move(sql), params(std::forward<Args>(args)...)));
}

template <class T, class... Args>
Task<T> Connection::query_one(std::string sql, Args &&...args)
{
  static_assert(!detail::primitive_value<T>, "Use scalar<T> for a single primitive column");
  return detail::decode_single<T, false>(execute(std::move(sql), params(std::forward<Args>(args)...)));
}

template <class T, class... Args>
Task<std::optional<T>> Connection::query_optional(std::string sql, Args &&...args)
{
  return detail::decode_single<T, true>(execute(std::move(sql), params(std::forward<Args>(args)...)));
}

template <class T, class... Args>
Task<T> Connection::scalar(std::string sql, Args &&...args)
{
  static_assert(detail::owning_column<T>, "A scalar must be an owning PostgreSQL primitive");
  return detail::decode_single<T, false>(execute(std::move(sql), params(std::forward<Args>(args)...)));
}

template <class T>
Result<T> Row::as() const &
{
  return detail::decode_record<T>(*this, detail::RowShape<T>::names);
}

/// Cached fixed-size struct mapping, retaining schema identity but not field payloads.
/// Bind with ResultSet::decoder<T>(); automatic member names need no RowTraits specialization.
template <class T>
class RowDecoder {
  std::shared_ptr<const detail::RowSchema> schema_;
  std::array<std::size_t, detail::RowShape<T>::names.size()> indices_;
  friend struct ResultSet;

  RowDecoder(std::shared_ptr<const detail::RowSchema> schema, decltype(indices_) indices) noexcept
      : schema_(std::move(schema)), indices_(indices)
  {
  }

public:
  /// Decode only a row from the bound schema, or return schema_mismatch.
  /// Owning members copy; view members borrow row data. Temporary rows are rejected.
  Result<T> decode(const Row &row) const
  {
    if (!schema_ || schema_ != row.schema_) {
      return std::unexpected(make_error_code(DecodeError::schema_mismatch));
    }
    return detail::decode_record<T>(row, indices_);
  }

  Result<T> decode(Row &&) const = delete;
  Result<T> decode(const Row &&) const = delete;
};

template <class T>
Result<RowDecoder<T>> ResultSet::decoder() const
{
  if (!row_schema_) {
    return std::unexpected(make_error_code(DecodeError::missing_column));
  }

  constexpr auto &names = detail::RowShape<T>::names;
  auto indices = db::bind_columns(names, [&](std::string_view name) -> Result<std::size_t> {
    auto selected = column(name);
    if (!selected) {
      return std::unexpected(selected.error());
    }
    return selected->index();
  });
  if (!indices) {
    return std::unexpected(indices.error());
  }
  return RowDecoder<T>{row_schema_, *indices};
}

} // namespace weave::pg
