#pragma once

#include <weave/redis/sentinel.hpp>
#include <charconv>
#include <algorithm>
#include "metadata.hpp"
#include "server.hpp"

namespace weave::redis::detail {

inline Result<u16> sentinel_port(const Value &value)
{
  if (value.kind == ValueKind::integer) {
    if (value.integer > 0 && value.integer <= 65535) {
      return static_cast<u16>(value.integer);
    }
  } else if (metadata_text(value) && !value.text.empty()) {
    u16 port = 0;
    auto parsed = std::from_chars(value.text.data(), value.text.data() + value.text.size(), port);
    if (parsed.ec == std::errc{} && parsed.ptr == value.text.data() + value.text.size() && port != 0) {
      return port;
    }
  }

  return std::unexpected(make_error_code(ClientError::protocol));
}

inline Result<std::optional<Server>> sentinel_primary(const Value &value)
{
  if (value.kind == ValueKind::null || value.kind == ValueKind::null_array || value.kind == ValueKind::null_bulk) {
    return std::nullopt;
  }
  if (value.kind != ValueKind::array || value.elements.size() != 2 || !metadata_text(value.elements[0])) {
    return std::unexpected(make_error_code(ClientError::protocol));
  }

  auto port = sentinel_port(value.elements[1]);
  if (!port) {
    return std::unexpected(port.error());
  }

  Server server{value.elements[0].text, *port};
  if (!valid_server(server)) {
    return std::unexpected(make_error_code(ClientError::protocol));
  }

  return server;
}

inline Result<bool> sentinel_role(const Value &value)
{
  if (value.kind != ValueKind::array || value.elements.empty() || !metadata_text(value.elements[0])) {
    return std::unexpected(make_error_code(ClientError::protocol));
  }

  const auto &role = value.elements[0].text;
  if (role == "master") {
    if (value.elements.size() != 3 || value.elements[1].kind != ValueKind::integer || value.elements[1].integer < 0 ||
      value.elements[2].kind != ValueKind::array) {
      return std::unexpected(make_error_code(ClientError::protocol));
    }

    return true;
  }

  if (role == "slave" && value.elements.size() == 5 && metadata_text(value.elements[1]) &&
    value.elements[2].kind == ValueKind::integer && metadata_text(value.elements[3]) &&
    value.elements[4].kind == ValueKind::integer) {
    return false;
  }
  if (role == "sentinel" && value.elements.size() == 2 && value.elements[1].kind == ValueKind::array) {
    return false;
  }

  return std::unexpected(make_error_code(ClientError::protocol));
}

inline bool sentinel_down(std::string_view flags)
{
  while (!flags.empty()) {
    const auto comma = flags.find(',');
    const auto flag = flags.substr(0, comma);
    if (flag == "s_down" || flag == "o_down" || flag == "disconnected") {
      return true;
    }
    if (comma == std::string_view::npos) {
      break;
    }
    flags.remove_prefix(comma + 1);
  }

  return false;
}

inline Result<std::vector<Server>> sentinel_peers(const Value &value, std::size_t limit)
{
  if (value.kind != ValueKind::array) {
    return std::unexpected(make_error_code(ClientError::protocol));
  }

  std::vector<Server> peers;
  for (const auto &peer : value.elements) {
    if (auto checked = metadata_map(peer); !checked) {
      return std::unexpected(checked.error());
    }

    const auto ip = metadata_member(peer, "ip");
    const auto port = metadata_member(peer, "port");
    const auto flags = metadata_member(peer, "flags");
    if (!ip || !port || !metadata_text(*ip) || (flags && !metadata_text(*flags))) {
      return std::unexpected(make_error_code(ClientError::protocol));
    }

    auto number = sentinel_port(*port);
    if (!number) {
      return std::unexpected(number.error());
    }

    Server server{ip->text, *number};
    if (!valid_server(server)) {
      return std::unexpected(make_error_code(ClientError::protocol));
    }

    const bool unavailable = flags && sentinel_down(flags->text);
    if (unavailable || std::find(peers.begin(), peers.end(), server) != peers.end()) {
      continue;
    }
    if (peers.size() == limit) {
      return std::unexpected(make_error_code(ClientError::resource_limit));
    }

    peers.push_back(std::move(server));
  }

  return peers;
}

inline bool readonly_reply(const Value &value)
{
  if ((value.kind == ValueKind::error || value.kind == ValueKind::bulk_error) &&
    (value.text == "READONLY" || value.text.starts_with("READONLY "))) {
    return true;
  }

  for (const auto &child : value.elements) {
    if (readonly_reply(child)) {
      return true;
    }
  }

  return false;
}

} // namespace weave::redis::detail
