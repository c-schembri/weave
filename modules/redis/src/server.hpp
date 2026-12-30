#pragma once

#include <weave/redis/server.hpp>
#include <weave/address.hpp>

namespace weave::redis::detail {

inline bool valid_server(const Server &server)
{
  if (server.host.empty() || server.host.size() > 1024 || server.port == 0) {
    return false;
  }
  for (auto letter : server.host) {
    const auto byte = static_cast<unsigned char>(letter);
    if (byte <= 32 || byte == 127 || letter == '/' || letter == '\\' || letter == '?' || letter == '[' ||
      letter == ']') {
      return false;
    }
  }
  if (server.host.find(':') != std::string::npos) {
    auto address = IpAddress::parse(server.host);
    if (!address || !address->is_v6()) {
      return false;
    }
  }
  return true;
}

} // namespace weave::redis::detail
