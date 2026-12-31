#pragma once

#include <weave/types.hpp>
#include <weave/core/detail/chrono.hpp>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace weave::redis {

/// Owning field/value pairs. Preserve wire order and duplicate names rather than imposing a map policy.
using Fields = std::vector<std::pair<std::string, std::string>>;

/// Conditional SET policy; the three-argument set() reports whether the write was applied.
enum class SetCondition {
  always,
  absent,
  present
};

/// SET options. Positive expiry uses PX milliseconds; expiry and keep_ttl are mutually exclusive.
struct SetOptions {
  SetCondition condition = SetCondition::always;
  std::optional<std::chrono::milliseconds> expiry;
  bool keep_ttl = false;
};

/// SCAN hints, not result-size guarantees. An empty optional pattern means no MATCH filter.
struct ScanOptions {
  std::optional<std::string> match;
  u64 count = 10;
};

/// Owning SCAN page. Continue with cursor until it is "0"; Redis may return duplicates or empty pages.
struct ScanPage {
  std::string cursor;
  std::vector<std::string> keys;
};

/// One sorted-set member and its score. ZADD accepts finite scores and infinities, but rejects NaN locally.
struct ScoredMember {
  f64 score = 0;
  std::string member;
};

/// XADD options. max_length uses MAXLEN; approximate selects '~' rather than exact '=' trimming.
struct StreamAddOptions {
  std::string id = "*";
  std::optional<u64> max_length;
  bool approximate = true;
};

/// One input stream and its Redis cursor. XREAD '$' and XREADGROUP '>' retain native server semantics.
struct StreamOffset {
  std::string key;
  std::string id;
};

/// Stream-read controls. count zero omits COUNT; no block is nonblocking, block zero waits indefinitely.
/// no_ack is only valid for XREADGROUP and explicitly disables pending-entry tracking.
struct StreamReadOptions {
  u64 count = 0;
  std::optional<std::chrono::milliseconds> block;
  bool no_ack = false;
};

/// Owning stream entry. deleted distinguishes a missing pending-entry payload from an empty field list.
struct StreamEntry {
  std::string id;
  Fields fields;
  bool deleted = false;
};

/// One stream's owning read results; no acknowledgement is implied by delivery.
struct StreamRead {
  std::string key;
  std::vector<StreamEntry> entries;
};

/// A consumer's count in an XPENDING summary.
struct PendingConsumer {
  std::string name;
  i64 count = 0;
};

/// Owning XPENDING summary; absent min/max IDs are distinct from an empty ID.
struct PendingSummary {
  i64 count = 0;
  std::optional<std::string> first_id;
  std::optional<std::string> last_id;
  std::vector<PendingConsumer> consumers;
};

/// Owning XAUTOCLAIM response. deleted_ids is absent before Redis 7, not a reported empty deletion list.
struct AutoClaim {
  std::string next_id;
  std::vector<StreamEntry> entries;
  std::optional<std::vector<std::string>> deleted_ids;
};

} // namespace weave::redis
