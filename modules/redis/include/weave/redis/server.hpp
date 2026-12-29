#pragma once

#include <weave/types.hpp>
#include <string>

namespace weave::redis {

/// Owning Redis endpoint. host is a DNS name or numeric address, never a URL or host:port string.
struct Server {
  std::string host = "127.0.0.1";
  u16 port = 6379;
  bool operator==(const Server &) const = default;
};

} // namespace weave::redis
