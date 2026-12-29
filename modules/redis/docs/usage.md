# Redis Usage

## Commands And Replies

[Typed command families and Streams](commands.md) provide owning helpers on both
the asynchronous connection and its blocking facade. Raw commands retain the full
wire representation and all supported server options.

`connect(Options)` owns its configuration before its lazy Task starts. `execute`
owns a vector of binary-safe strings: command name first, then individual arguments.
No command-line splitting, quoting or interpolation is performed.

```cpp
auto reply = co_await db.execute({"MGET", "first", "second"});
for (const auto &value : reply.elements) {
  if (value.kind == weave::redis::ValueKind::bulk_string) {
    // value.text owns its bytes, including embedded NULs.
  }
}
```

`Value` preserves RESP2 types plus RESP3 nulls, booleans, doubles, exact big-number
text, bulk errors, verbatim format labels, maps, sets and push frames. Map elements
and attributes contain alternating key/value entries. Streamed encodings are
assembled under the same limits. Empty strings/arrays are not null.
Results survive later commands and connection destruction. Nested server errors
remain values, including errors returned by EXEC; no implicit transaction or retry.

A top-level simple/bulk error fails `execute()` with `ClientError::server_error`.
Use `as_result()` to recover and synchronous `last_failure()` for its owned code/message.
The next admitted command clears the diagnostic. Startup failures return the error
without a Connection; startup server diagnostic retention is not yet implemented.
On a standalone `Connection`, MOVED/ASK are ordinary server errors, not automatic
routing instructions. Use [Cluster](cluster.md) for bounded primary routing.

The basic helpers validate expected reply types: `ping()` requires PONG, `set()`
requires OK, and `get()` returns `optional<string>`. Unexpected successful reply
types retire the session rather than silently coercing values.

## Ownership And Cancellation

`pipeline(vector<Command>)` owns a bounded request window, sends and receives
concurrently to avoid duplex backpressure deadlocks, and returns every ordered reply.
Server errors are Values, not short-circuit Task failures; `last_failure()` retains
the last server error in the window. Wire-byte/value limits apply to the entire
window, not independently to each reply. There is no implicit transaction or retry.

`transaction(vector<Command>)` first validates MULTI, then pipelines the body and
EXEC. Queue errors drain EXECABORT before reuse; execution-time errors remain nested
Values. Redis transactions do not roll back earlier successful commands on a later
execution error. A null EXEC reply reports an aborted watched transaction, never
success or an automatic retry. Transaction control commands inside the body are rejected.
Unknown EXEC failures retire the connection because recovery is not established.

RESP3 requires `Options::protocol = Protocol::resp3` and successful HELLO 3; there
is no fallback. Interleaved pushes are separated from command replies and retained
under independent `max_pending_pushes` / `max_pending_push_bytes` limits. Use
synchronous `take_push()` for a queued value, or exclusive `next_push()` to pump the
idle transport. There is no background reader; a pending `next_push()` cannot overlap
a command. Buffered trailing pushes are drained before exchange completion and may
need further reads if fragmented. Attributes stay attached to their own value/push.

`BlockingConnection::connect` returns a checked synchronous facade with the same
commands, pipelines, transactions, diagnostics and pushes. It drives a private Context
on the caller's thread, not a helper thread. Call outside an executing Context and
coordinate one thread at a time. Blocking `next_push()` can wait indefinitely.

One protocol operation may execute at a time; an overlapping operation returns
`busy`. Serialize all access on the transport's Context or compatible Runtime domain.
Serialization is caller-owned; domain compatibility is not a thread-safety guarantee.
Every method Task borrows the connection immediately, even before execution.
Drain or destroy those Tasks before moving/destroying the Connection. Deferred
Tasks after local `close()` fail as closed; destroying an unstarted Task sends nothing.

Cancellation before request admission sends nothing and preserves the session.
After admission, cancellation, premature EOF, malformed RESP or reply limits retire
the connection after native I/O drains. A completed server error permits reuse.
Cancellation after a write does not establish whether a mutation happened.
Use caller `timeout()` for command deadlines; there is no command retry or reconnect.

`disconnect()` is asynchronous for TLS close_notify and then closes locally.
It does not send [QUIT, deprecated by Redis](https://redis.io/docs/latest/commands/quit/).
`close()` is immediate, local and synchronous when idle. Destruction also closes locally.

## Security And Bounds

TLS is required by default, with certificate and hostname verification, no fallback.
Pass a `TlsContext` for private trust/mTLS; certificate-only or unverified contexts
are rejected. Explicit `plaintext` cannot be combined with TLS or authentication.
AUTH credentials are never sent on plaintext. `Password` owns immutable, shared,
best-effort-cleansed bytes before suspension, including dropped connect Tasks.
Encoded request buffers are cleansed after completion/cancellation; caller strings,
TLS internals and allocator history are outside that guarantee. Do not log credentials
or sensitive command/result values.

`connect_timeout` covers DNS, TCP, TLS, AUTH, HELLO and SELECT. Invalid options fail before
network setup. `max_request_bytes` includes all request framing; response wire bytes,
total reply-tree values, nesting depth and header-line bytes have independent limits.
Declared lengths/counts are checked before allocation. Budgets are not exact heap/RSS
caps, and application-retained replies remain the application's responsibility.
An over-budget request is rejected before sending and preserves the connection;
an over-budget reply closes it. Cancellation/deadlines require cooperative cleanup.

## Scope And Verification

The client supports standalone request/reply RESP2 and opt-in RESP3, using the
[Redis protocol specification](https://redis.io/docs/latest/develop/reference/protocol-spec/)
and [AUTH forms](https://redis.io/docs/latest/commands/auth/).
Mode-changing commands AUTH, HELLO, RESET, CLIENT, subscriptions, MONITOR, replication
commands, SHUTDOWN and QUIT are rejected. Configure authentication through Options.
Other raw commands must preserve ordinary request/reply behavior;
debugger modes, custom modules with push behavior and reply suppression are unsupported.
Use explicit pipelines for batching. Standalone connections have no background
readers, transparent pipelines, automatic routing or hidden retries; use the
separate [Cluster client](cluster.md) for MOVED/ASK routing.
Use the [Sentinel client](sentinel.md) for named-service primary discovery and
explicit failover without replaying a failed operation.

Synthetic private TCP/TLS peers cover fragmentation, coalesced nested replies,
binary arguments, integer boundaries, null/empty distinctions, server-error recovery,
limits, malformed/truncated input, deferred calls, cancellation, HELLO negotiation,
push budgets, pipeline backpressure, transactions and the blocking facade. The private
transport-independent parser also runs 10,000 deterministic mutation cases and
fragmented/truncated RESP2/RESP3 corpus cases. Synthetic tests alone do not establish
vendor compatibility; the separate [owned live matrix](../tests/live/README.md)
records qualified deployments. Neither is an independent security audit.
An opt-in [coverage-guided Clang/ASan target](../tests/fuzz/README.md) also checks
parser invariants and fragmented/contiguous decoding equivalence.

Build the example with `WEAVE_BUILD_EXAMPLES=ON`. `redis_key_value [port]` uses
verified TLS and reads optional `REDIS_USER`/`REDIS_PASSWORD` only in the executable,
not inside the library. `redis_key_value 6379 --plaintext` is for an explicitly
configured unauthenticated private server. The example overwrites
`weave:example:recipient`; it is not run automatically against a user service.
`redis_batch [port] [--plaintext]` uses the same environment inputs, requires RESP3,
and demonstrates the blocking facade, explicit pipelines and MULTI/EXEC. It overwrites
`weave:example:counter`; it also runs only when explicitly launched.
`redis_streams [port] [--plaintext]` appends, reads and removes one entry in
`weave:example:events`, leaving any pre-existing entries untouched. The stream key
may remain after entry removal. It uses the same TLS/environment policy and is not
an automatic test against a user service.

`redis_pubsub [port] [--plaintext]` uses two dedicated connections to publish and
receive one message on `weave:example:messages`, then unsubscribes. It has a ten-second
outer timeout and the same TLS/environment policy; pub/sub is not durable storage.
See [subscription contracts](pubsub.md).
