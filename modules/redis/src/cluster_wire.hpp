#pragma once

#include <weave/redis/cluster.hpp>
#include "server.hpp"
#include <array>
#include <bitset>
#include <charconv>
#include <algorithm>
#include "command_wire.hpp"
#include "metadata.hpp"

namespace weave::redis::detail {

inline Result<Server> cluster_endpoint(const Value &host, const Value &port, const Server &source)
{
  if (port.kind != ValueKind::integer || port.integer <= 0 || port.integer > 65535) {
    return std::unexpected(make_error_code(ClientError::protocol));
  }

  Server server{source.host, static_cast<u16>(port.integer)};
  if (metadata_text(host)) {
    if (!host.text.empty()) {
      server.host = host.text;
    }
  } else if (host.kind != ValueKind::null && host.kind != ValueKind::null_bulk) {
    return std::unexpected(make_error_code(ClientError::protocol));
  }
  if (!valid_server(server)) {
    return std::unexpected(make_error_code(ClientError::protocol));
  }

  return server;
}

struct RouteTable {
  static constexpr u16 unassigned = 65535;

  struct Route {
    Server server;
    u32 slots = 0;
  };

  std::array<u16, 16384> slots;
  std::vector<Route> routes;

  RouteTable()
  {
    slots.fill(unassigned);
  }

  const Server *find(u16 slot) const
  {
    const auto route = slots[slot];
    return route == unassigned ? nullptr : &routes[route].server;
  }

  Result<void> assign(u16 slot, const Server &server, std::size_t max_nodes)
  {
    auto previous = slots[slot];
    if (previous != unassigned && routes[previous].server == server) {
      return {};
    }

    auto found = std::find_if(routes.begin(), routes.end(), [&](const Route &route) {
      return route.server == server;
    });
    if (found == routes.end()) {
      found = std::find_if(routes.begin(), routes.end(), [](const Route &route) {
        return route.slots == 0;
      });
      if (found == routes.end() && previous != unassigned && routes[previous].slots == 1) {
        found = routes.begin() + previous;
        previous = unassigned;
      }
      if (found == routes.end()) {
        if (routes.size() >= max_nodes) {
          return std::unexpected(make_error_code(ClientError::resource_limit));
        }
        routes.push_back({server, 0});
        found = routes.end() - 1;
      } else {
        *found = {server, 0};
      }
    }

    if (previous != unassigned) {
      --routes[previous].slots;
    }
    ++found->slots;
    slots[slot] = static_cast<u16>(found - routes.begin());

    return {};
  }

  std::vector<SlotRange> snapshot() const
  {
    std::vector<SlotRange> ranges;
    for (std::size_t slot = 0; slot < slots.size();) {
      const auto route = slots[slot];
      const auto first = slot++;
      while (slot < slots.size() && slots[slot] == route) {
        ++slot;
      }
      if (route != unassigned) {
        ranges.push_back({static_cast<u16>(first), static_cast<u16>(slot - 1), routes[route].server});
      }
    }

    return ranges;
  }
};

inline Result<void> cluster_range(
  RouteTable &table,
  std::bitset<16384> &claimed,
  const Value &first,
  const Value &last,
  const std::optional<Server> &server,
  std::size_t max_nodes)
{
  if (first.kind != ValueKind::integer || last.kind != ValueKind::integer || first.integer < 0 ||
    last.integer >= 16384 || last.integer < first.integer) {
    return std::unexpected(make_error_code(ClientError::protocol));
  }

  for (auto slot = first.integer; slot <= last.integer; ++slot) {
    if (claimed.test(static_cast<std::size_t>(slot))) {
      return std::unexpected(make_error_code(ClientError::protocol));
    }
    claimed.set(static_cast<std::size_t>(slot));
    if (server) {
      auto assigned = table.assign(static_cast<u16>(slot), *server, max_nodes);
      if (!assigned) {
        return assigned;
      }
    }
  }

  return {};
}

inline Result<RouteTable> cluster_slots(const Value &reply, const Server &source, std::size_t max_nodes)
{
  if (reply.kind != ValueKind::array) {
    return std::unexpected(make_error_code(ClientError::protocol));
  }

  RouteTable table;
  std::bitset<16384> claimed;
  for (const auto &range : reply.elements) {
    if (range.kind != ValueKind::array || range.elements.size() < 3) {
      return std::unexpected(make_error_code(ClientError::protocol));
    }

    const auto &primary = range.elements[2];
    if (primary.kind != ValueKind::array || primary.elements.size() < 2) {
      return std::unexpected(make_error_code(ClientError::protocol));
    }

    auto server = cluster_endpoint(primary.elements[0], primary.elements[1], source);
    if (!server) {
      return std::unexpected(server.error());
    }

    auto checked = cluster_range(table, claimed, range.elements[0], range.elements[1], *server, max_nodes);
    if (!checked) {
      return std::unexpected(checked.error());
    }
  }

  return table;
}

inline Result<RouteTable> cluster_shards(
  const Value &reply,
  const Server &source,
  std::size_t max_nodes,
  bool plaintext)
{
  if (reply.kind != ValueKind::array) {
    return std::unexpected(make_error_code(ClientError::protocol));
  }

  RouteTable table;
  std::bitset<16384> claimed;
  for (const auto &shard : reply.elements) {
    if (auto checked = metadata_map(shard); !checked) {
      return std::unexpected(checked.error());
    }

    const auto slots = metadata_member(shard, "slots");
    const auto nodes = metadata_member(shard, "nodes");
    if (!slots || slots->kind != ValueKind::array || (slots->elements.size() % 2) != 0 || !nodes ||
      nodes->kind != ValueKind::array || nodes->elements.empty()) {
      return std::unexpected(make_error_code(ClientError::protocol));
    }

    bool primary_seen = false;
    std::optional<Server> primary;
    for (const auto &node : nodes->elements) {
      if (auto checked = metadata_map(node); !checked) {
        return std::unexpected(checked.error());
      }

      const auto role = metadata_member(node, "role");
      if (!role || !metadata_text(*role) || (role->text != "master" && role->text != "replica")) {
        return std::unexpected(make_error_code(ClientError::protocol));
      }
      if (role->text != "master") {
        continue;
      }
      if (primary_seen) {
        return std::unexpected(make_error_code(ClientError::protocol));
      }

      primary_seen = true;
      const auto health = metadata_member(node, "health");
      const auto endpoint = metadata_member(node, "endpoint");
      const auto port = metadata_member(node, plaintext ? "port" : "tls-port");
      if (!health || !metadata_text(*health) || !endpoint) {
        return std::unexpected(make_error_code(ClientError::protocol));
      }
      if (health->text != "online" && health->text != "loading" && health->text != "failed") {
        return std::unexpected(make_error_code(ClientError::protocol));
      }
      if (health->text != "online") {
        continue;
      }
      if (!port) {
        return std::unexpected(make_error_code(plaintext ? ClientError::protocol : ClientError::tls_required));
      }

      auto server = cluster_endpoint(*endpoint, *port, source);
      if (!server) {
        return std::unexpected(server.error());
      }
      primary = std::move(*server);
    }

    if (!primary_seen) {
      return std::unexpected(make_error_code(ClientError::protocol));
    }

    for (std::size_t index = 0; index < slots->elements.size(); index += 2) {
      const auto &first = slots->elements[index];
      const auto &last = slots->elements[index + 1];
      auto checked = cluster_range(table, claimed, first, last, primary, max_nodes);
      if (!checked) {
        return std::unexpected(checked.error());
      }
    }
  }

  return table;
}

struct Redirection {
  bool asking;
  u16 slot;
  Server server;
};

inline Result<Redirection> cluster_redirection(const Failure &failure, const Server &source)
{
  const bool asking = failure.code == "ASK";
  if (!asking && failure.code != "MOVED") {
    return std::unexpected(make_error_code(ClientError::protocol));
  }

  auto text = std::string_view{failure.message};
  if (!text.starts_with(failure.code) || text.size() <= failure.code.size() || text[failure.code.size()] != ' ') {
    return std::unexpected(make_error_code(ClientError::protocol));
  }
  text.remove_prefix(failure.code.size() + 1);
  const auto space = text.find(' ');
  if (space == std::string_view::npos || space == 0) {
    return std::unexpected(make_error_code(ClientError::protocol));
  }

  u16 slot = 0;
  auto parsed = std::from_chars(text.data(), text.data() + space, slot);
  if (parsed.ec != std::errc{} || parsed.ptr != text.data() + space || slot >= 16384) {
    return std::unexpected(make_error_code(ClientError::protocol));
  }

  text.remove_prefix(space + 1);
  const auto colon = text.rfind(':');
  if (colon == std::string_view::npos || colon + 1 == text.size()) {
    return std::unexpected(make_error_code(ClientError::protocol));
  }

  u16 port = 0;
  parsed = std::from_chars(text.data() + colon + 1, text.data() + text.size(), port);
  if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size() || port == 0) {
    return std::unexpected(make_error_code(ClientError::protocol));
  }

  auto host = text.substr(0, colon);
  if (host.starts_with('[') && host.ends_with(']')) {
    host = host.substr(1, host.size() - 2);
  }
  Server server{host.empty() ? source.host : std::string{host}, port};
  if (!valid_server(server)) {
    return std::unexpected(make_error_code(ClientError::protocol));
  }

  return Redirection{asking, slot, std::move(server)};
}

inline bool cluster_unavailable(Error error)
{
  return error == std::errc::connection_refused || error == std::errc::network_unreachable ||
    error == std::errc::host_unreachable || error == std::errc::address_not_available;
}

inline bool unknown_shards(const Failure &failure)
{
  if (failure.code != "ERR") {
    return false;
  }

  const auto message = std::string_view{failure.message};
  if (equal_command(message, "ERR WRONG CLUSTER SUBCOMMAND OR NUMBER OF ARGUMENTS")) {
    return true;
  }

  constexpr std::array prefixes{"ERR UNKNOWN SUBCOMMAND", "ERR UNKNOWN CLUSTER SUBCOMMAND"};
  for (auto prefix : prefixes) {
    const auto size = std::string_view{prefix}.size();
    if (message.size() >= size && equal_command(message.substr(0, size), prefix) &&
      message.find("'SHARDS'") != std::string_view::npos) {
      return true;
    }
  }

  constexpr std::string_view command = "ERR UNKNOWN COMMAND";
  return message.size() >= command.size() && equal_command(message.substr(0, command.size()), command) &&
    message.find("'CLUSTER'") != std::string_view::npos;
}

} // namespace weave::redis::detail
