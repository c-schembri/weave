#pragma once

#include <optional>
#include <string>

namespace weave::redis {

/// One fixed subscription family per dedicated session. Sharded channels require Redis 7+.
enum class SubscriptionMode {
  channels,
  patterns,
  sharded
};

/// Owning binary-safe delivery. pattern is present only for pattern subscriptions, including an empty pattern.
/// Delivery is at-most-once, not durable and not an application acknowledgement.
struct Message {
  std::string channel;
  std::string payload;
  std::optional<std::string> pattern;
};

} // namespace weave::redis
