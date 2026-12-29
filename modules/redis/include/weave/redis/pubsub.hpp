#pragma once

#include <weave/redis/connection.hpp>

namespace weave::redis {

/// Dedicated serialized pub/sub session; ordinary commands use a separate Connection.
/// No background reader, reconnect or replay. Deferred Tasks borrow immediately; drain before move/destruction.
/// Cancel a pending next() and drain it before another operation; admitted failures retire the session.
class Subscription {
  Connection connection_;
  SubscriptionMode mode_;
  explicit Subscription(Connection connection, SubscriptionMode mode) noexcept;
  static Task<Subscription> establish(Options options, std::vector<std::string> names, SubscriptionMode mode);
  friend Task<Subscription> subscribe(Options, std::vector<std::string>, SubscriptionMode);

public:
  /// Transfer an idle session only; outstanding deferred or active Tasks make movement a contract violation.
  Subscription(Subscription &&) noexcept;
  Subscription(const Subscription &) = delete;
  /// Close locally. All borrowed Tasks must already be drained.
  ~Subscription();
  /// Own channel/pattern names now and wait for every acknowledgement, including duplicate inputs.
  /// Messages interleaved with acknowledgements use the bounded queue; nothing is silently discarded.
  Task<void> subscribe(std::vector<std::string> names);
  /// Own names now; empty unsubscribes all. Already queued messages remain deliverable after the last removal.
  Task<void> unsubscribe(std::vector<std::string> names = {});
  /// Return one owning delivery, or nullopt when unsubscribed and the queue is drained. Exclusive, no read-ahead.
  /// Pre-cancellation preserves queued data; cancellation after transport admission retires the session.
  Task<std::optional<Message>> next();
  /// Take an already queued delivery without I/O; busy while another protocol call executes.
  Result<std::optional<Message>> take_message();
  /// Send TLS close_notify then close locally, without requiring an unsubscribe exchange.
  Task<void> disconnect();
  /// Close locally when idle; deferred Tasks later observe closed.
  Result<void> close() noexcept;
  /// Local transport state, not a health check. Serialize inspection with protocol calls.
  bool open() const noexcept;
  /// Own the last diagnostic; busy during protocol work.
  Result<std::optional<Failure>> last_failure() const;
};

/// Own options and names before suspension; connect and acknowledge a nonempty initial subscription.
/// Options retain secure defaults. Setup has one connect_timeout covering negotiation and subscription.
Task<Subscription> subscribe(
  Options options,
  std::vector<std::string> names,
  SubscriptionMode mode = SubscriptionMode::channels);

/// Caller-thread pub/sub facade over the same engine, with a private Context and no helper thread.
/// Call outside a running Context on one coordinated thread; results own their data.
class BlockingSubscription {
  struct Driver;
  std::unique_ptr<Driver> driver_;
  explicit BlockingSubscription(std::unique_ptr<Driver> driver) noexcept;

public:
  /// Connect and acknowledge all initial names. Configuration and strings copy/move into the session.
  static Result<BlockingSubscription> subscribe(
    Options options,
    std::vector<std::string> names,
    SubscriptionMode mode = SubscriptionMode::channels);
  BlockingSubscription(BlockingSubscription &&) noexcept;
  BlockingSubscription(const BlockingSubscription &) = delete;
  /// Close locally, without a network exchange.
  ~BlockingSubscription();
  /// Add names and drain all acknowledgements; interleaved deliveries stay queued.
  Result<void> subscribe(std::vector<std::string> names);
  /// Remove names, or all names for an empty input. Queued deliveries remain available.
  Result<void> unsubscribe(std::vector<std::string> names = {});
  /// Wait for one owning delivery, or nullopt when unsubscribed and drained.
  Result<std::optional<Message>> next();
  /// Take a queued delivery without performing I/O.
  Result<std::optional<Message>> take_message();
  /// Send TLS close_notify when encrypted, then close locally.
  Result<void> disconnect();
  /// Immediately close the idle transport.
  Result<void> close() noexcept;
  /// Local transport state, not a liveness probe.
  bool open() const noexcept;
  /// Own the last server diagnostic.
  Result<std::optional<Failure>> last_failure() const;
};

} // namespace weave::redis
