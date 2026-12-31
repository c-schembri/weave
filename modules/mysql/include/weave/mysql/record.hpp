#pragma once

#include <weave/mysql/connection.hpp>
#include <weave/database/record.hpp>

namespace weave::mysql {

template <class T>
Result<T> Row::as() const &
{
  return db::decode<T>(*this);
}

namespace detail {

template <class T>
Parameter bind_parameter(T &&value)
{
  using U = std::decay_t<T>;
  if constexpr (Optional<U>::value) {
    return value ? bind_parameter(*std::forward<T>(value)) : Parameter{};
  } else {
    return Parameter(std::forward<T>(value));
  }
}

template <class T>
inline constexpr bool owning_column = decodable<T> && !std::same_as<T, std::string_view> &&
  !std::same_as<T, DecimalView> && !std::same_as<T, std::optional<std::string_view>> &&
  !std::same_as<T, std::optional<DecimalView>>;

template <class T>
inline constexpr bool owning_record = []<class... Members>(std::tuple<Members...> *) {
  return (owning_column<std::remove_cvref_t<Members>> && ...);
}(static_cast<typename db::detail::RowShape<T>::Members *>(nullptr));

// The result's storage dies with the query Task, so nothing decoded here may borrow it.
template <class T>
Result<T> decode_owned(const Row &row)
{
  if constexpr (decodable<T>) {
    static_assert(owning_column<T>, "Select std::string instead of borrowing a temporary result");
    return row[0].template as<T>();
  } else {
    static_assert(owning_record<T>, "Query records must own their fields; use std::string, not std::string_view");
    return row.template as<T>();
  }
}

template <class T>
bool matches(const ResultSet &result) noexcept
{
  return decodable<T> ? result.columns.size() == 1 : !result.columns.empty();
}

template <class T, bool Optional>
Task<std::conditional_t<Optional, std::optional<T>, T>> decode_single(Task<ResultSet> operation)
{
  auto result = co_await std::move(operation);
  if (!matches<T>(result)) {
    co_await fail(make_error_code(ClientError::unexpected_shape));
  }
  if (result.rows.size() > 1) {
    co_await fail(make_error_code(ClientError::too_many_rows));
  }
  if (result.rows.empty()) {
    if constexpr (Optional) {
      co_return std::nullopt;
    } else {
      co_await fail(make_error_code(ClientError::no_rows));
    }
  }

  auto decoded = co_await unwrap(decode_owned<T>(result.rows[0]));
  if constexpr (Optional) {
    co_return std::optional<T>{std::in_place, std::move(decoded)};
  } else {
    co_return std::move(decoded);
  }
}

template <class T>
Task<std::vector<T>> decode_all(Task<ResultSet> operation)
{
  auto result = co_await std::move(operation);
  if (!matches<T>(result)) {
    co_await fail(make_error_code(ClientError::unexpected_shape));
  }

  std::vector<T> values;
  values.reserve(result.rows.size());
  for (const auto &row : result.rows) {
    values.push_back(co_await unwrap(decode_owned<T>(row)));
  }
  co_return std::move(values);
}

} // namespace detail

/// Build owning positional parameters for execute and prepared statements without SQL interpolation.
/// Copy text and lvalues, move rvalue strings/blobs. nullopt and empty optionals bind SQL NULL.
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
Task<T> Connection::query_one(std::string sql, Args &&...args)
{
  static_assert(!detail::decodable<T>, "Use scalar<T> for a single column");
  return detail::decode_single<T, false>(execute(std::move(sql), params(std::forward<Args>(args)...)));
}

template <class T, class... Args>
Task<std::optional<T>> Connection::query_optional(std::string sql, Args &&...args)
{
  return detail::decode_single<T, true>(execute(std::move(sql), params(std::forward<Args>(args)...)));
}

template <class T, class... Args>
Task<std::vector<T>> Connection::query_all(std::string sql, Args &&...args)
{
  return detail::decode_all<T>(execute(std::move(sql), params(std::forward<Args>(args)...)));
}

template <class T, class... Args>
Task<T> Connection::scalar(std::string sql, Args &&...args)
{
  static_assert(detail::owning_column<T>, "A scalar must be an owning MySQL value");
  return detail::decode_single<T, false>(execute(std::move(sql), params(std::forward<Args>(args)...)));
}

} // namespace weave::mysql
