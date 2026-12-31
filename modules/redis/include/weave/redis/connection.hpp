#pragma once

#include <weave/database/url.hpp>
#include <weave/redis/error.hpp>
#include <weave/redis/value.hpp>
#include <weave/redis/commands.hpp>
#include <weave/redis/message.hpp>
#include <weave/tls/context.hpp>
#include <weave/core/detail/chrono.hpp>
#include <memory>
#include <optional>
#include <string_view>

namespace weave::redis {

namespace detail {

struct PoolAccess;

} // namespace detail

class Subscription;
class Cluster;
class Sentinel;

/// Explicit wire version. RESP3 requires successful HELLO 3; it never silently falls back to RESP2.
enum class Protocol {
  resp2,
  resp3
};

/// Owned credential snapshot. Copies share immutable bytes, best-effort cleansed after the last owner dies.
/// Caller strings, allocator history and TLS-provider copies are not erased by this guarantee.
class Password {
  struct Storage;
  std::shared_ptr<const Storage> storage_;
  friend class Connection;
  std::string_view view() const noexcept;

public:
  /// No authentication. Construct from an empty string to request an explicitly empty password instead.
  Password() = default;
  /// Copy the password immediately, including when its lazy connect Task never starts.
  Password(std::string_view password);
  /// Copy a NUL-terminated password; nullptr leaves authentication unconfigured.
  Password(const char *password);
};

/// Owned standalone-server configuration, with no ambient environment or file lookup.
/// TLS verifies the certificate and hostname by default; plaintext is an explicit unauthenticated-only opt-in.
struct Options {
  std::string host = "127.0.0.1";
  u16 port = 6379;
  /// Empty selects password-only AUTH; named users require Redis 6+ ACL support.
  std::string user;
  Password password;
  u32 database = 0;
  std::optional<TlsContext> tls;
  bool plaintext = false;
  Protocol protocol = Protocol::resp2;
  /// One positive deadline covering DNS, TCP, TLS, AUTH, HELLO and SELECT. See command_timeout for later commands.
  std::chrono::milliseconds connect_timeout{10000};
  /// Limit for each command, pipeline or transaction, including waiting for its reply. Zero disables.
  /// Reaching it fails with timed_out and closes the connection, because the reply may still arrive.
  /// Pushes, pub/sub and xread/xreadgroup calls that block are not limited; other blocking commands are.
  std::chrono::milliseconds command_timeout{0};
  std::size_t max_request_bytes = 16 * 1024 * 1024;
  /// Wire-byte delivery budget, not an exact heap/RSS cap. Replies additionally obey value/depth limits.
  std::size_t max_response_bytes = 64 * 1024 * 1024;
  std::size_t max_arguments = 1024;
  std::size_t max_values = 100000;
  std::size_t max_depth = 32;
  std::size_t max_line_bytes = 65536;
  /// Pipeline/transaction admission limit; all commands share request/reply byte and value budgets.
  std::size_t max_batch_commands = 512;
  /// Retained RESP3 push queue limits, independent of the current exchange's wire/value budgets.
  std::size_t max_pending_pushes = 256;
  std::size_t max_pending_push_bytes = 4 * 1024 * 1024;
  /// Dedicated pub/sub inventory bounds. Its message queue uses max_pending_pushes/max_pending_push_bytes.
  std::size_t max_subscriptions = 1024;
  std::size_t max_subscription_bytes = 4 * 1024 * 1024;

  /// Read "rediss://user:password@host:port/database". rediss means verified TLS and redis means plaintext, which
  /// never sends a password. Percent-encode characters such as '@', ':' and '/' in names and passwords. Add
  /// "?protocol=3" for RESP3. Other options fail with ClientError::invalid_options rather than being ignored.
  static Result<Options> parse(std::string_view url);
};

/// Move-only, serialized RESP session on its original transport Context; no concurrent protocol calls.
/// Lazy method Tasks borrow before suspension and must drain before movement/destruction. A busy call fails.
/// Cancellation before admission preserves the session. I/O/protocol/limit failure after admission closes it;
/// completed server errors permit reuse. No retries, reconnects, cluster redirection or background readers.
class Connection {
  struct Impl;
  std::unique_ptr<Impl> impl_;

  struct Borrow {
    Impl *impl;
    explicit Borrow(Connection &connection) noexcept;
    Borrow(Borrow &&other) noexcept;
    Borrow(const Borrow &) = delete;
    ~Borrow();
  };

  explicit Connection(std::unique_ptr<Impl> impl) noexcept;
  enum class ConnectPhase {
    setup,
    transport,
    tls,
    authentication,
    negotiation,
    selection,
    ready
  };
  static Result<void> configure(Options &options);
  static bool retryable_connect_failure(Error error, ConnectPhase phase) noexcept;
  static Task<Connection> establish(Options options, ConnectPhase *phase = nullptr);
  static Task<Value> execute_impl(Borrow borrow, std::vector<std::string> arguments);
  static Task<void> ping_impl(Borrow borrow);
  static Task<std::optional<std::string>> get_impl(Borrow borrow, std::string key);
  static Task<void> set_impl(Borrow borrow, std::string key, std::string value);
  static Task<void> disconnect_impl(Borrow borrow);
  static Task<void> reset_impl(Borrow borrow, Password password);
  static Task<std::vector<Value>> pipeline_impl(Borrow borrow, std::vector<Command> commands);
  static Task<Value> transaction_impl(Borrow borrow, std::vector<Command> commands);
  static Task<Value> next_push_impl(Borrow borrow);
  static Task<void> subscription_update_impl(
    Borrow borrow,
    std::vector<std::string> names,
    SubscriptionMode mode,
    bool remove);
  static Task<std::optional<Message>> subscription_next_impl(Borrow borrow);
  Result<std::optional<Message>> take_message();
  template <class T>
  static Task<T> bounded(Impl *impl, Task<T> operation);
  template <class T>
  static Task<T> typed_run(Borrow borrow, Result<Command> command, Result<T> (*decode)(Value, const Command &));
  template <class T>
  static Task<T> typed_impl(
    Borrow borrow,
    Result<Command> command,
    Result<T> (*decode)(Value, const Command &),
    bool blocking = false);
  friend Task<Connection> connect(Options options);
  friend class Subscription;
  friend class Cluster;
  friend class Sentinel;
  friend struct detail::PoolAccess;

public:
  /// Transfer an idle, unpooled session; outstanding deferred/active Tasks make movement a contract violation.
  Connection(Connection &&other) noexcept;
  Connection(const Connection &) = delete;
  /// Close without a protocol exchange. All borrowed Tasks must already be drained.
  ~Connection();

  /// Own binary-safe arguments now: lvalues copy, rvalues transfer. The first element is the command name.
  /// Return one owned reply in the selected protocol. Top-level errors fail with server_error and retain
  /// last_failure(). Mode-changing commands (AUTH, HELLO, RESET, CLIENT, subscriptions, replication, MONITOR, QUIT) are
  /// rejected. Other raw commands must preserve ordinary request/reply operation; RESP3 pushes are queued separately.
  Task<Value> execute(std::vector<std::string> arguments);
  /// Own all commands now and send/read concurrently under one session lease. Return every ordered reply,
  /// including server errors as Values; I/O/protocol/cancellation failures close the session and fail the Task.
  /// No implicit transaction or retry. The whole window obeys configured byte/value/admission bounds.
  Task<std::vector<Value>> pipeline(std::vector<Command> commands);
  /// Own commands and execute one explicit MULTI/EXEC transaction. Queue errors drain EXECABORT before failure;
  /// per-command execution errors remain nested Values. Transaction control commands inside the body are rejected.
  /// Cancellation after MULTI retires the session; loss after EXEC never proves rollback and is never retried.
  Task<Value> transaction(std::vector<Command> commands);
  /// Await one owning RESP3 push, pumping the idle transport if the bounded queue is empty. Exclusive like execute();
  /// no background reader. Cancellation during a pending read retires the session. RESP2 returns unsupported.
  Task<Value> next_push();
  /// Synchronously take an already queued owning RESP3 push. Busy during protocol work; does not perform I/O.
  Result<std::optional<Value>> take_push();
  /// PING and validate PONG; malformed successful reply types retire the session.
  Task<void> ping();
  /// Own the key now; return an owned binary string, or nullopt for a missing key (not an empty value).
  Task<std::optional<std::string>> get(std::string key);
  /// Own the key/value now and perform an unconditional SET, validating its OK reply.
  Task<void> set(std::string key, std::string value);
  /// Conditional/expiring SET: own inputs now and return false for a valid NX/XX non-application, not an error.
  Task<bool> set(std::string key, std::string value, SetOptions options);

  /// DEL all supplied keys; require at least one key. Return the server's removal count.
  Task<i64> del(std::vector<std::string> keys);
  /// EXISTS over supplied keys; repeated keys retain Redis's native counting behavior.
  Task<i64> exists(std::vector<std::string> keys);
  /// INCRBY by the exact signed amount; overflow remains a recoverable server error.
  Task<i64> increment(std::string key, i64 amount = 1);
  /// EXPIRE in seconds; nonpositive durations explicitly request deletion. Return whether a key was affected.
  Task<bool> expire(std::string key, std::chrono::seconds lifetime);
  /// TTL in seconds, preserving Redis's -1 (no expiry) and -2 (absent) sentinel values.
  Task<i64> ttl(std::string key);
  /// MGET in input order; absent keys stay nullopt and empty values remain present strings.
  Task<std::vector<std::optional<std::string>>> mget(std::vector<std::string> keys);
  /// MSET one or more owning key/value pairs; this is the server's single MSET operation, not a client transaction.
  Task<void> mset(Fields values);

  /// HGET an owning field value, or nullopt when absent.
  Task<std::optional<std::string>> hget(std::string key, std::string field);
  /// HSET one or more field/value pairs; return the count of newly added fields.
  Task<i64> hset(std::string key, Fields fields);
  /// HGETALL into owning ordered pairs from RESP2 arrays or RESP3 maps.
  Task<Fields> hgetall(std::string key);
  /// HDEL one or more fields, returning the server's removal count.
  Task<i64> hdel(std::string key, std::vector<std::string> fields);

  /// LPUSH one or more owning values, preserving Redis's argument-order insertion semantics.
  Task<i64> lpush(std::string key, std::vector<std::string> values);
  /// RPUSH one or more owning values and return the resulting list length.
  Task<i64> rpush(std::string key, std::vector<std::string> values);
  /// LRANGE with inclusive signed indexes; negative indexes retain native Redis semantics.
  Task<std::vector<std::string>> lrange(std::string key, i64 first, i64 last);

  /// SADD one or more members, returning the addition count.
  Task<i64> sadd(std::string key, std::vector<std::string> members);
  /// SREM one or more members, returning the removal count.
  Task<i64> srem(std::string key, std::vector<std::string> members);
  /// SMEMBERS as owning strings; ordering is server-defined, not sorted by the client.
  Task<std::vector<std::string>> smembers(std::string key);

  /// ZADD exact round-trip double scores; own member strings now and reject NaN before network I/O.
  Task<i64> zadd(std::string key, std::vector<ScoredMember> members);
  /// ZRANGE by inclusive signed rank indexes, without WITHSCORES.
  Task<std::vector<std::string>> zrange(std::string key, i64 first, i64 last);
  /// ZSCORE as a double or nullopt; infinities are preserved, malformed/NaN replies retire the session.
  Task<std::optional<f64>> zscore(std::string key, std::string member);

  /// SCAN one bounded response page. Own cursor/options now; COUNT is a server hint, not a delivery cap.
  Task<ScanPage> scan(std::string cursor = "0", ScanOptions options = {});

  /// PUBLISH a binary-safe payload; the receiver count is not application processing acknowledgement.
  Task<i64> publish(std::string channel, std::string payload);
  /// SPUBLISH on Redis 7+ sharded pub/sub, without automatic cluster routing on this standalone connection.
  Task<i64> spublish(std::string channel, std::string payload);

  /// XADD owning fields and return the exact generated ID; optional trimming is a server operation.
  Task<std::string> xadd(std::string key, Fields fields, StreamAddOptions options = {});
  /// XRANGE owning entries; count zero omits COUNT. Bounds retain native Redis ID syntax.
  Task<std::vector<StreamEntry>> xrange(
    std::string key,
    std::string first = "-",
    std::string last = "+",
    u64 count = 0);
  /// XREAD one or more streams; empty results mean no data/timeout. Never acknowledges or retries delivery.
  Task<std::vector<StreamRead>> xread(std::vector<StreamOffset> streams, StreamReadOptions options = {});
  /// XGROUP CREATE with optional MKSTREAM. Existing groups remain a recoverable BUSYGROUP server error.
  Task<void> xgroup_create(std::string key, std::string group, std::string id = "$", bool make_stream = false);
  /// XREADGROUP retains native pending/consumer semantics. Missing pending payloads have StreamEntry::deleted set.
  Task<std::vector<StreamRead>> xreadgroup(
    std::string group,
    std::string consumer,
    std::vector<StreamOffset> streams,
    StreamReadOptions options = {});
  /// XACK only explicitly supplied IDs; successful reads never acknowledge automatically.
  Task<i64> xack(std::string key, std::string group, std::vector<std::string> ids);
  /// XDEL supplied IDs; pending-entry references retain the server's native lifecycle.
  Task<i64> xdel(std::string key, std::vector<std::string> ids);
  /// XLEN of one stream.
  Task<i64> xlen(std::string key);
  /// XPENDING summary; does not claim, acknowledge or alter delivery ownership.
  Task<PendingSummary> xpending(std::string key, std::string group);
  /// XAUTOCLAIM on Redis 6.2+. Explicitly transfer pending ownership, but never acknowledge automatically.
  Task<AutoClaim> xautoclaim(
    std::string key,
    std::string group,
    std::string consumer,
    std::chrono::milliseconds minimum_idle,
    std::string start = "0-0",
    u64 count = 100);
  /// Close the connection, sending TLS close_notify when encrypted. Does not send deprecated Redis QUIT.
  /// Idempotent when closed; cancellation during TLS shutdown retires the transport.
  Task<void> disconnect();
  /// Immediate local close when idle. Deferred Tasks remain borrowed and later observe closed.
  Result<void> close() noexcept;
  /// Local state, not a liveness probe; serialize inspection with protocol work.
  bool open() const noexcept;
  /// Own a diagnostic snapshot, or nullopt. Busy during protocol work; cleared by the next admitted command.
  Result<std::optional<Failure>> last_failure() const;
};

/// Own options before suspension and establish the selected protocol on the active Context.
/// No active Context is a contract error; RESP3 requires HELLO 3 and never falls back silently.
/// Secure by default, with no TLS fallback. AUTH is never sent on plaintext; setup cancellation drains transport.
Task<Connection> connect(Options options = {});

/// Connect with a URL: co_await redis::connect("rediss://user:password@host:6379/0"). Copies what it needs before
/// returning, so a temporary is fine. A missing or invalid URL fails the Task. See Options::parse.
Task<Connection> connect(db::ConnectionUrl url);

} // namespace weave::redis
