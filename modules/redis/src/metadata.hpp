#pragma once

#include <weave/redis/connection.hpp>
#include <set>

namespace weave::redis::detail {

inline bool metadata_text(const Value &value)
{
  return value.kind == ValueKind::bulk_string || value.kind == ValueKind::simple_string;
}

inline Result<void> metadata_map(const Value &value)
{
  if ((value.kind != ValueKind::map && value.kind != ValueKind::array) || (value.elements.size() % 2) != 0) {
    return std::unexpected(make_error_code(ClientError::protocol));
  }

  std::set<std::string_view> seen;
  for (std::size_t index = 0; index < value.elements.size(); index += 2) {
    if (!metadata_text(value.elements[index]) || !seen.insert(value.elements[index].text).second) {
      return std::unexpected(make_error_code(ClientError::protocol));
    }
  }

  return {};
}

inline const Value *metadata_member(const Value &map, std::string_view name)
{
  for (std::size_t index = 0; index < map.elements.size(); index += 2) {
    if (map.elements[index].text == name) {
      return &map.elements[index + 1];
    }
  }

  return nullptr;
}

} // namespace weave::redis::detail
