#pragma once

#include <weave/redis/connection.hpp>
#include <weave/redis/server.hpp>

namespace weave::redis {

/// Cluster seeds and shared connection policy. Each discovered endpoint retains the same TLS/authentication policy;
/// connection.host/port are replaced by the endpoint. Only database zero is valid. No ambient configuration lookup.
struct ClusterOptions {
  std::vector<Server> seeds{{}};
  Options connection;
  /// Bound both retained primary routes and cached connections; idle cached connections may be evicted locally.
  std::size_t max_nodes = 256;
  /// Maximum MOVED/ASK resends per command, never retries after transport loss, TRYAGAIN or CLUSTERDOWN.
  std::size_t max_redirections = 8;
};

/// Owning primary routing range, inclusive. Missing ranges in topology() represent currently unassigned slots.
struct SlotRange {
  u16 first = 0;
  u16 last = 0;
  Server primary;
};

/// Redis CRC16/XMODEM slot. Hash the first {...} pair only when nonempty; otherwise hash the whole binary key.
u16 key_slot(std::string_view key) noexcept;

/// Serialized primary-routing client on its creating Context/work-stealing domain. No replica reads or background work.
/// Owns configuration and cached connections. Deferred Tasks borrow before suspension; drain before move/destruction.
/// Only explicit, validated MOVED/ASK replies permit resending a command. Transport uncertainty is never retried.
class Cluster {
  struct Impl;
  std::unique_ptr<Impl> impl_;
  explicit Cluster(std::unique_ptr<Impl> impl) noexcept;

  struct Borrow {
    Impl *impl;
    explicit Borrow(Cluster &cluster) noexcept;
    Borrow(Borrow &&other) noexcept;
    Borrow(const Borrow &) = delete;
    ~Borrow();
  };

  static Task<Cluster> establish(ClusterOptions options);
  template <class T>
  static Task<T> command_impl(
    Borrow borrow,
    Command command,
    std::vector<std::size_t> key_indexes,
    Result<T> (*decode)(Value));
  static Task<void> refresh_impl(Borrow borrow);
  static Task<void> disconnect_impl(Borrow borrow);

public:
  /// Own seeds, credentials and limits now; one connect_timeout covers all seed attempts and topology discovery.
  /// Discover with CLUSTER SHARDS (Redis 7+), falling back to SLOTS only on an explicit unsupported-subcommand error.
  /// Authentication, TLS validation, protocol and caller-cancellation failures never fall through to another seed.
  static Task<Cluster> connect(ClusterOptions options = {});
  /// Transfer an idle client; outstanding deferred/active Tasks make movement a contract violation.
  Cluster(Cluster &&) noexcept;
  Cluster(const Cluster &) = delete;
  /// Close all cached transports locally. Borrowed Tasks must already be drained.
  ~Cluster();
  /// Own command/indexes now. List every key argument's zero-based index (never index zero); empty means keyless.
  /// The caller identifies keys for arbitrary/native module commands. All listed keys must share one slot.
  /// No scatter/gather or broadcast. Session/transaction controls are rejected; results own their data.
  Task<Value> execute(Command command, std::vector<std::size_t> key_indexes);
  /// Routed GET; nullopt is absent, not an empty binary string.
  Task<std::optional<std::string>> get(std::string key);
  /// Routed unconditional SET, validating its OK response. No retry after an uncertain write outcome.
  Task<void> set(std::string key, std::string value);
  /// Explicitly reload the primary slot map. Commit only a completely validated discovery response.
  /// Failed discovery preserves the last map; there is no polling or automatic application-command replay.
  Task<void> refresh();
  /// Own a compressed primary routing snapshot, including MOVED updates. Busy during protocol work.
  Result<std::vector<SlotRange>> topology() const;
  /// Close all cached connections, sending TLS close_notify where applicable; no QUIT exchange.
  Task<void> disconnect();
  /// Immediately close idle transports. Deferred Tasks later observe closed.
  Result<void> close() noexcept;
  /// Local client state, not the health of every node. Serialize inspection with protocol work.
  bool open() const noexcept;
  /// Own the last server diagnostic observed by the failed operation; hop-limit failures retain the last redirection.
  Result<std::optional<Failure>> last_failure() const;
};

/// Caller-thread Cluster facade over the same engine, with a private Context and no helper thread.
/// Call outside a running Context on one coordinated thread; all returned data owns its storage.
class BlockingCluster {
  struct Driver;
  std::unique_ptr<Driver> driver_;
  explicit BlockingCluster(std::unique_ptr<Driver> driver) noexcept;

public:
  /// Copy/move configuration and discover primary routing before returning.
  static Result<BlockingCluster> connect(ClusterOptions options = {});
  BlockingCluster(BlockingCluster &&) noexcept;
  BlockingCluster(const BlockingCluster &) = delete;
  /// Close cached transports locally, without a network exchange.
  ~BlockingCluster();
  /// Route one owned command using explicit key argument indexes; no uncertain-outcome retry.
  Result<Value> execute(Command command, std::vector<std::size_t> key_indexes);
  /// Routed GET, preserving absent versus empty values.
  Result<std::optional<std::string>> get(std::string key);
  /// Routed unconditional SET.
  Result<void> set(std::string key, std::string value);
  /// Explicitly reload the primary slot map.
  Result<void> refresh();
  /// Own a compressed primary routing snapshot.
  Result<std::vector<SlotRange>> topology() const;
  /// Send TLS close_notify where applicable and close all cached connections.
  Result<void> disconnect();
  /// Immediately close all cached transports.
  Result<void> close() noexcept;
  /// Local client state, not a liveness probe.
  bool open() const noexcept;
  /// Own the last terminal server diagnostic.
  Result<std::optional<Failure>> last_failure() const;
};

} // namespace weave::redis
