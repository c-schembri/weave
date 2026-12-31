# PostgreSQL Rules

Read the [general](../../AGENTS.md), [database](../database/AGENTS.md) and [TLS](../tls/AGENTS.md) rules first.

## General

- Weave implements the wire protocol over public transport APIs. It may privately link OpenSSL Crypto and ICU.
  libpq is only for optional comparisons and tests.
- Keep the feature matrix honest.
- Most synchronous inspection needs an idle, serialized session. A **borrow** is a private lease that a Task takes
  in its coroutine parameters, before it first suspends. Dropped, rejected and unstarted Tasks must release it.
- Callbacks are owning, noexcept, synchronous and run on the connection's own tasks. Never hold a lock across an
  await, or let a callback re-enter the session. Callbacks don't make a Connection thread-safe.
- Keep callback receivers across startup, host attempts, reset and failed resets, unless a rule below says
  otherwise.
- Don't add wrapper Tasks, shared allocations or helper threads just to guard or inspect something.

## Connection And Advanced Calls

- `Connection` holds the everyday calls. Put anything rarer on `AdvancedConnection`, which `advanced()` returns, and do
  the same for the blocking pair. Both are one object: no second handle, allocation or lock.

## Connecting, Reset And Failover

- Reset needs fresh Options and rejects outstanding Tasks, including deferred ones. It takes its own borrow, and
  releases it before replacing the old Impl. Never free a session that a frame still references, or keep old
  sessions forever.
- Cancellation stops host failover. Authentication, TLS verification and protocol errors never try another host or
  weaken security.
- Explicit TLS `allow` and `prefer` are the only exceptions. Retries stay on the same endpoint and deadline:
  - `allow` upgrades after SQLSTATE 28000, before any credentials.
  - `prefer` retries after a transport or handshake failure, or accepts an `N` reply.
  - Verification, revocation, malformed negotiation, provider errors, rejection and cancellation still end it.
- Callback timeouts, disconnects and target-session errors in credential setup must not cause host failover,
  including for ping and reset. Copy key-passphrase providers before the Task first suspends.
- Cancellation Tasks are independent. Capture the backend and security settings before suspending, never a
  Connection pointer, so a reset can't redirect them. Blocking cancellation runs outside a running Context. Copied
  handles share immutable state, not the query stream.

## Pool

- Leases return by themselves. Recycle a session only after its Tasks, callbacks and leases drain.
- Restore with a separate ROLLBACK if needed, then DISCARD ALL. Never put DISCARD in a transaction or replay SQL.
- Clear observers, queued notices and notifications, and large object state between borrowers.
- Keep reconnect credentials wiped and only for the pool's lifetime. Close a discarded session before giving back
  its place. Permits must be safe to cancel.
- Closing wakes waiters and closes idle sessions, but doesn't revoke or join borrowers.
- A pool belongs to its Context or work-stealing domain, so affine workers need one each. Reject resetting a pooled
  Connection or moving it out of its lease. Keep the Context alive until everything drains.

## Configuration

- Parsing is synchronous and has no side effects. `Options::load` and `Options::defaults` read files and the
  environment, only when called. Connecting never reads them silently.
- Connection strings override services, which override environment defaults. Limit input and host counts, and
  reject unsupported settings. Never map an insecure libpq TLS mode to something else.
- `libpq_compatibility` is an explicit loader-only migration profile. Normal parsing keeps secure defaults.
- Read only regular files, with limits. On Linux, check password file permissions on the open descriptor. Windows
  paths are UTF-8 and become wide paths; say that we rely on file permissions there rather than check them.
- Own secrets per host, and keep only the selected host's password in the live session. Decode URIs and service
  files in wiped buffers, even for bad input. Keep shared option and secret helpers private.
- The system service folder is compiled in, set at build time, and overridden only during `Options::load`. Never
  guess it from the program's path or run `pg_config`. Tests never change real system files. Automatic discovery can
  be turned off, leaving explicit paths and chosen overrides working.
- LDAP lookup is an opt-in, synchronous part of `Options::load` with an optional build dependency. Never hide it on
  a worker.
  - Keep anonymous plaintext, no referrals or aliases, limited values and native timeouts. Those don't limit DNS or
    native message allocation, so don't claim it.
  - Fall back only if the server is unavailable before the search. Loaded values still get normal security checks.

## Local Sockets

- A local host is a folder. Add PostgreSQL's socket file name, with a length limit, and use Local transport. No
  blocking fallback.
- Require explicit plaintext instead of ignoring TLS settings. Reject ambiguous `hostaddr` and TCP-only tuning.
- Check a required Linux UID before startup, and check the real peer again before sending a cancellation secret.
- Look up a `requirepeer` user name only in `Options::load`, with limited, reentrant forward and reverse lookups. The
  UID then stays fixed for connect and reset. Never hide that lookup or continue after it fails. Unsupported on
  Windows.

## Passwords And Authentication

- Tasks that own credentials take a wiping owner in their parameters before suspending. Cover dropped and rejected
  connect and reset Tasks, and wipe moved-from sources.
- Authentication text, ICU buffers and wire responses use the private wiping allocator. Keep cryptographic values in
  move-only wiping arrays on every path. Never build secrets in ordinary strings, or change ordinary query storage
  for this.
- Limiting methods never enables a weak one. Cleartext needs an explicit opt-in, plus verified TLS or mutually
  authenticated GSS encryption.
- Require one complete authentication exchange. Reject a disallowed method before sending credentials, and accept
  version negotiation only before authentication. Keep protocol limits and version-specific cancellation keys.
- SCRAM keys:
  - They own fixed-size bytes, wiped on move and destruction. Drop the session's copies after startup.
  - They never skip server proof, channel binding, nonce or iteration checks.
  - Derive missing keys only from the selected password. Reject client-only keys without one before responding.
  - Middleware keys stay explicit and are never logged. Don't claim libpq behaves the same without testing it.
- Password APIs take user, then password. The free verifier is synchronous; policy lookup and changes are Tasks.
  - Copy the password into a wiping owner first. Keep one lease across the lookup and ALTER.
  - Resolve identifier encoding after the policy reply, and build the SQL in wiping storage.
  - Never show typed password changes to tracing. Automatic MD5 needs its own opt-in.
  - Hashing uses CPU and can't be interrupted. Cancelling after sending doesn't prove the change was undone.

## GSSAPI And SSPI

- Native engines stay private. `GssContext` owns a limited set of worker threads. Provider calls can contact a
  server, so never run them on an I/O thread.
- Capture the Linux credential cache or the Windows caller's token when the context is created. Never switch
  identity on a worker, accept too low an impersonation level, or fall back after a failed capture.
- Never resume a cancelled Task before native work finishes. Deadlines can't interrupt it. Limit admission, capture
  errors on the provider thread, and keep frame, Context and executor alive until completion is published.
- A GSS major failure is a failure even if its minor code is zero. SSPI mutual authentication needs confirmed
  Kerberos, not just the flag, because local NTLM reports it too.
- Reserve each session's cleanup in advance and shield it from cancellation and shutdown.
  - Retiring a session hands its idle native context over through a preallocated record. Never destroy one on an I/O
    thread, or keep a pool owner on a worker.
  - The last pool owner joins and drains that work before freeing identity and worker storage.
- Borrowers must drain before cleanup. Diagnostics are owning, synchronized copies.
- Non-mutual authentication needs verified TLS. GSS authentication alone isn't encryption. Local NTLM results don't
  prove Windows domain login.
- GSS encryption is opt-in with an explicit provider, and takes priority over TLS:
  - It requires Kerberos with mutual authentication, confidentiality, integrity, replay and sequence protection.
  - Read exactly one reply byte, and never show unauthenticated server text.
  - `prefer` falls back only after an explicit `N`, to the configured TLS or plaintext policy. For direct TLS, close
    the socket, reconnect to the same endpoint and reapply socket options. A failure there ends it.
  - Never retry after a proof, record, socket or framing failure.
  - Limit records to 16 KiB including framing, and reject signed-only input. EOF is valid only between records.
  - Each connection keeps its provider slot. Cancellation needs another, and its snapshot requires encryption even
    after `prefer`. Never cancel in plaintext.
  - Finish and reset drain native cleanup before reusing the slot. Closing the socket keeps the native context until
    cleanup. Never destroy one that is borrowed.

## OAuth

- Tokens and responses use the wiping allocator. Check token syntax and size before allocating.
- Providers keep their callable and request from before the first suspension. Copies may run the same callable at
  once, and `const` doesn't synchronize captured state. Drain cancelled children before releasing a provider.
- Never send a token in plaintext, or fail over or weaken security after rejection.
- Startup sends a protected empty token, gets the token under a separate deadline, then reconnects to the same
  endpoint and security policy.
  - Check the configured issuer before any outside request. Drain and close the discovery socket first.
  - Reject duplicate JSON keys and changed issuers before calling the provider. A rejected exchange never becomes a
    success.
  - If discovery used GSS encryption, the reconnect requires it. If encryption is declined, send no startup or token
    bytes, and don't try another host.
- Explicit well-known addresses give a literal issuer and pin the exact discovery URL. Never normalize them or accept
  middle-position forms.
- The token cache is synchronous, in memory and controlled by the application. Use it only once a protected server
  offers OAUTHBEARER, and check cancellation again before sending. A miss continues discovery. An error or rejected
  token ends it, with no automatic refresh. Keep missing and empty scopes distinct. Copies don't synchronize a
  mutable cache.
- HTTPS uses Weave TLS with embedded, proven HTTP and URI parsers.
  - Prefix their symbols, don't export them, and install their licenses. Only PostgreSQL source builds need C.
  - Keep the issuer literal. Reject ambiguous numeric hosts and bad framing. Limit headers, body and total bytes.
  - Never follow redirects or decode unsupported encodings. Don't claim to check every later unread byte.
- Device sign-in keeps prompts, secrets and callbacks alive through cancellation and unstarted Tasks.
  - Copies of a client secret share one allocation, wiped by the last owner. Request credentials come before provider
    defaults, and explicit `none` rejects secrets.
  - Check the issuer, HTTPS endpoints and confidential credentials before sending any. Form-encode Basic credentials
    before base64, and never change method after a failure.
  - Count request and prompt time against the code's expiry. Wait before every poll, keep `slow_down` and timeout
    backoff, and never show the private device code.
- Keep HTTPS and PostgreSQL's TLS and ALPN policies separate.
- Test tools (server headers, libpq, validators, Java) stay private and opt-in. Run libpq controls in a separate
  process, and never hide leaks from Weave's own checks.
- Fake providers and the opaque-token validator don't prove a real deployment. Release checks use pinned, verified
  tools, a fresh deployment, real device approval and signed-token introspection. Never replace that with a password
  grant or weaker TLS. Drain the processes and delete their data on every exit.
- Passing against Keycloak doesn't make Weave a JWT validator or a security audit.
- Combined GSS and OAuth tests check the server's encryption and authentication separately. The principal it reports
  doesn't prove identity when OAuth signed in. Cancellation tests wait until the query is really active.

## Inspecting A Connection

These calls are synchronous and return owned copies. Unless noted, they reject outstanding Tasks, leases and
callbacks without closing the connection. Copies are history: not thread-safe polling, live revocation or permission.

- **Connection and TLS info** describes what was negotiated, not what was configured. Export only authenticated peer
  certificates; never passwords, keys, tickets or native handles.
- **Parameters** return `Result<optional<string>>`, so missing and empty differ. Numeric versions use limited
  libpq-compatible parsing, giving zero for bad input and keeping the raw text. `server_options` is the startup text,
  not current settings. It isn't cleaned, so never log it.
- **`option_schema`** is static. Derive keywords and normal environment names from it, and keep the service-file and
  old-alias paths separate. Describe Weave's defaults and limits, not libpq's. Mark SCRAM keys and key logging as
  secret. Don't enable an unsupported setting, or keep Options with credentials, just to list it.
- **`OptionsInfo`** is a list of nonsecret settings, not session state.
  - `Options::info` only inspects. `Connection::configuration` also works after closing.
  - Never copy Options and then erase the secrets, or keep TLS, GSS or OAuth providers. A provider being present
    doesn't mean it is valid.
  - Origin records the policy and chosen paths, not where each field came from or whether a password file was read.
    Keep the configured hosts separate from the one selected.
- **Transaction state** may be read inside query callbacks. `active` is an open transaction, `in_progress` is pending
  protocol work, and closed or moved is unknown. Deferred Tasks and idle notification waits aren't progress. Mark
  commands before tracing them. Only a valid ReadyForQuery settles them, without clearing later pipeline work. Sync
  results keep their own state.
- **`pipeline_status`** is neither connection health nor transaction state. It is off only without a lease, and
  aborted only between a server abort and its Sync. I/O failure doesn't invent an abort or release the lease. It works
  inside callbacks.
- **`ConnectionReport`** is optional, limited failure history. Record each failed address in order, and say when some
  were left out. A full history never changes retries or replaces the main error.
  - It is borrowed until its Task finishes, and untouched by unstarted or rejected Tasks. Timings update as stages
    change; they aren't CPU time. Attribute a timeout correctly after draining. Never keep Options or credentials.
- **`AuthenticationInfo`** keeps facts per attempt, and the latest even when history is full.
  - `password_requested` doesn't mean one was sent. `password_missing` is recorded before cleanup, and can be true
    after a SCRAM key login. `complete` means AuthenticationOK, not ready or authorized.
  - Never invent a request from bad input.
- **`last_failure`** also works after the connection fails.
  - Keep the local error separate from the server's. Keep the first cause through later cancellation and closed
    retries. Errors from before the session started work stay in their own Task or Result.
  - Record through the existing guards, tied only to the guard's own error slot, and destroy the guard before its
    promise. Never keep a child's handle or error slot.

## Observers

- **Notices** come from validated server messages. The diagnostic is borrowed for the call only. Setting a handler
  returns the old one, and needs an idle session. An empty handler restores the limited queue.
- **Notifications** go to the handler instead of the queue. Setting one doesn't replay or drop what is queued.
  `wait_notification` still returns the event, calling the handler once for new data and not for old. No hidden
  readers or automatic resubscribing.
- **Tracing** is opt-in and shows only metadata by default. It never shows startup, authentication or cancellation-key
  bodies, even in malformed messages. Payloads need an explicit, limited opt-in, and aren't cleaned.
  - Trace whole logical messages, not encrypted records or confirmed writes. Take the observer before suspending.
    Disabled tracing costs no Task, buffer or allocation.
- **Lifecycle observers** keep connection and result data separately. Results never hold a live Connection.
  - Moves are silent. Each accepted observer decides how to copy its data. Rejected registration or copies release
    data without a later destroy call.
  - Reset reports success only, and an observer error can't stop it or cleanup. Serialize callbacks per registration,
    allow concurrent copies of an unchanged source, and forbid nested dispatch before locking.
  - Don't invent a ResultSet for raw rows, COPY or errors just to match libpq.
- **`attach_events`** uses an idle Connection's observers on a finished ResultSet. Keep accepted ones, retry only
  missing or rejected ones, continue past failures and return the first, even if its code is zero. Reject nested
  dispatch before locks. Never keep a Connection pointer.

## Results And Rows

- Result kinds come from protocol messages, never from row counts, columns or command tags. Publish the kind before
  callbacks, and keep it through copies. Descriptions, empty queries, finished rows, partial chunks and
  acknowledgments stay distinct.
- Ordinary queries fail the Task on an SQL error. Outcome-returning methods own the results and SQL errors, and drain
  to ReadyForQuery. Transport, protocol, cancellation and resource failures still fail the Task. Limit stored
  outcomes, and reject duplicate errors or extra outcomes.
- Selective copies are owned. Rows include columns; kind, command, parameter types and suspended state are always
  kept. Fill the copy before calling observers. With observers off, keep and call none, but still obey active
  dispatch.
- Rows return borrowed, checked Fields. Names, indexes, handles, helpers, `get`, `as` and `unwrap_as` share one
  conversion path.
  - Keep NULL separate from failure, check binary types and widths, and reject ambiguous names and foreign handles.
  - Schemas survive streaming, moves and copies. Raw `values()` is explicit, and changing storage invalidates borrowed
    Fields, readers and views.
  - Owning conversions are explicit, so a lazy coroutine can't borrow a temporary. Take `string_view` or `span` for
    borrowed input.
- Result containers aren't exact standard containers. Substrings and joins return ordinary strings.
- `memory_size` estimates distinct storage in use. It isn't process memory or an exclusive total, may allocate, and
  needs nothing else changing the data. Keep it separate from delivery limits.
- Struct decoding is in `record.hpp`. Keep reflection out of the row and connection headers.
  - Use the pinned, isolated Boost.PFR, never a homemade parser. Keep its license and source record. `RowTraits` stays
    optional.
  - Members convert as `Field::as<T>` does. A missing optional column is an error, not NULL. Decoders keep the schema,
    never row data.
  - Check mapping ownership, null member pointers and writable types at compile time, even if only a decoder is used.
- Describing a portal owns its name and takes a borrow. It accepts one RowDescription or NoData, runs nothing and
  invents no result. In a pipeline, describing only queues.

## Encodings And Escaping

- Encoding follows what the server reports. Setters are real Tasks that confirm it before succeeding.
- Keep validation, quoting and conversion separate. Validators follow PostgreSQL's byte rules, not character tables.
- Copy whole multibyte characters, reject NUL and quotes in continuation bytes, and limit the escaped size.
- Standalone helpers need the real client encoding. Keep the server's conversion and SQL_ASCII errors.
- UTF-8 column width uses the installed ICU, and may differ from libpq.

## Pipelines

- A pipeline leases one session. Queueing and Sync are synchronous. `flush` sends and reads together, adds a backend
  Flush and never adds a Sync.
- Match every result and Sync, and keep an abort until its Sync, across flushes. Recovery isn't a rollback.
- Unread results count against the limits. A chunk owns its metadata, but only completion frees its command's place.
- Limit queued deliveries and staging. Release a charge when data is consumed, including from unstarted Tasks, and
  never make the reader wait for itself. Drain deliveries before destroying the budget.
- `finish` needs a confirmed Sync, no unread results, no queued or reserved bytes, and no Tasks.
- Never hold a pipeline lock across an await or while passing up an error.
- Streaming needs a joined consumer that makes progress. If it fails, cancel and drain the producer.
- Blocking `start` owns a lazy Context, `next` drives it and joins at the end, and destruction cancels and drains.
  Buffered blocking flush is unchanged. No helper thread.
- Split mode has one sender and one receiver, and can't mix with `flush`. Send confirms only the write. Receive never
  writes, may reserve a limited batch for its sender, and keeps later Syncs pending. Blocking split allows one window
  and rejects reading what wasn't sent; use `start` for bulk work.
- `request_flush` only queues a limited Flush: no ID, result, slot or Sync, and it never clears an abort. Guard empty
  queues before `back()`.
- On a Runtime, keep both directions in one `when_all`. Separate spawned tasks must not share a Connection. The
  consumer touches only pipeline channels.

## COPY And Exchanges

- COPY BOTH has independent directions. Serialize whole sends without blocking the one reader. Receiving CopyDone
  never closes our sending side.
  - `finish_copy_send` closes sending; `end_copy` drains the final results before reuse. Keep every completion result.
  - A failed active stream ends the session.
  - Weave doesn't decode WAL or acknowledge it. Callers own that.
- Methods that borrow input keep views without copying, so the caller's storage must last until completion or
  cancellation.
- Reading COPY into a caller's buffer keeps message boundaries, empty messages and EOF, without allocating the whole
  message. Reject owning reads or a new tracer mid-message, without closing the session. Trace each message
  once, keeping only the limited prefix.
- A mixed query and COPY exchange leases the session until `finish`, after ReadyForQuery. Events arrive in wire order,
  with no invented tags or WAL replies.
  - Deferred COPY Tasks remember their phase, and never apply to a later COPY.
  - Record that sending closed before awaiting it, because the server may answer first. After a received CopyDone,
    accept only valid keepalives.
- `RowOptions` covers the whole exchange. Zero buffers everything; `chunk_rows` is a maximum.
  - Send chunks with their schema, then an empty result with the real command tag. A chunk doesn't mean the query
    succeeded.
  - Reserve staging and schema space, send early when space is short, and reject a row or schema that can't fit.
  - On an SQL error, drop undelivered rows and drain to ReadyForQuery.
  - Cancelling before a reader starts must not consume a result or retire the session.
