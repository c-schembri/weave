# Coming From libpq

Find a libpq function and see what to use instead. This covers all 193 functions in libpq 18's `libpq-fe.h`
and `libpq-events.h`.

Weave isn't a drop-in replacement. The main differences:

- **Nothing to free.** Results, connections and options clean up after themselves.
- **No polling.** Await a Task, or use `BlockingConnection`.
- **TLS is verified by default**, and environment variables are read only by `Options::load`.

| Status | Functions | Meaning |
| --- | ---: | --- |
| Mapped | 130 | Weave has an equivalent. Names and error handling differ |
| Different | 47 | Weave does this another way, on purpose |
| Partial | 8 | Weave covers some of it. The row says what is missing |
| External | 8 | Only makes sense inside libpq |

In the tables, `Connection` also means the matching `BlockingConnection` method, and methods that `Connection` itself
doesn't have are on `db.advanced()`. Functions were taken from
the libpq 18.4 (Windows) and 18.6 (Linux) headers on 2026-10-08.

- [Connecting](#connect-and-configuration)
- [Cancellation](#cancellation)
- [Connection Status And Security](#connection-status-and-security)
- [Diagnostics, Notices And Tracing](#diagnostics-notices-and-tracing)
- [Commands And Streaming Results](#commands-and-streaming-results)
- [COPY, Progress And Fast Path](#copy-progress-and-fast-path)
- [Result Inspection](#result-inspection)
- [Prepared Statements And Portals](#prepared-statements-and-portals)
- [Result Ownership And Construction](#result-ownership-and-construction)
- [Escaping And Display](#escaping-and-display)
- [Large Objects](#large-objects)
- [Utilities And Authentication Hooks](#utilities-and-authentication-hooks)
- [Lifecycle Events](#lifecycle-events)
- [Compatibility Macros](#compatibility-macros)
- [Capability Boundaries](#capability-boundaries)

## Connect And Configuration

Guide: [connections](connections.md). PostgreSQL docs: [connecting](https://www.postgresql.org/docs/18/libpq-connect.html).

| libpq function | Status | In Weave |
| --- | --- | --- |
| `PQconnectStart` | Different | Lazy `pg::connect(Options)` Task; parse/load are explicit, no independently pollable startup object |
| `PQconnectStartParams` | Different | Typed `Options` and lazy connect; keyword/URI expansion is not the C array API |
| `PQconnectPoll` | Different | Await connect through Context/Runtime; no startup readiness states or caller-driven native polling |
| `PQconnectdb` | Mapped | `BlockingConnection::connect`; explicit `Options::parse/load` chooses ambient configuration behavior |
| `PQconnectdbParams` | Mapped | Typed Options and blocking connect; not literal keyword-array/expand-dbname processing |
| `PQsetdbLogin` | Mapped | Typed host/port/user/database/password/server_options fields and blocking connect |
| `PQfinish` | Mapped | Owning destruction or `close`; `disconnect` also awaits protocol termination, and borrowers must drain |
| `PQconndefaults` | Partial | `option_schema()` and `Options::defaults`. Not every libpq keyword is covered, and defaults are stricter |
| `PQconninfoParse` | Partial | Owning `Options::parse`, with documented supported/rejected keywords; not every libpq option |
| `PQconninfo` | Partial | `configuration()`. Leaves out passwords and provider details, and not every libpq keyword is covered |
| `PQconninfoFree` | Different | Options own their storage and use normal C++ destruction |
| `PQresetStart` | Different | Lazy `reset(fresh_options)` Task; credentials are not retained for implicit reuse |
| `PQresetPoll` | Different | Await reset; no exposed native polling state machine |
| `PQreset` | Mapped | Blocking reset with explicit fresh Options and optional startup Diagnostic |

## Cancellation

Guide: [cancellation](connections.md#cancellation-and-reset). PostgreSQL docs: [cancelling](https://www.postgresql.org/docs/18/libpq-cancel.html).

| libpq function | Status | In Weave |
| --- | --- | --- |
| `PQcancelCreate` | Mapped | `Connection::cancel_handle()` captures an owning immutable backend/security snapshot |
| `PQcancelStart` | Mapped | `CancelHandle::request()` returns an independent lazy Task |
| `PQcancelBlocking` | Mapped | `CancelHandle::request_blocking()` outside an executing Context |
| `PQcancelPoll` | Different | Await the request; native connect/send/drain states are not exposed |
| `PQcancelStatus` | Different | Request Task/Result completion; no mutable cancellation-connection status object |
| `PQcancelSocket` | Different | No native descriptor export; Context owns completion handling |
| `PQcancelErrorMessage` | Mapped | Request error_code; no libpq-formatted borrowed error buffer |
| `PQcancelReset` | Different | Construct another request from the immutable handle; capture a fresh handle after query-session reset |
| `PQcancelFinish` | Different | RAII handle/Task ownership; active request completion still must drain |
| `PQgetCancel` | Mapped | Same owning cancel_handle capability without a legacy separate representation |
| `PQfreeCancel` | Different | Ordinary handle destruction |
| `PQcancel` | Partial | Blocking cancellation exists, but is not async-signal-safe; do not call Weave from a signal handler |
| `PQrequestCancel` | Mapped | `Connection::request_cancel()` captures before suspension; no deprecated shared-session mutation |

## Connection Status And Security

Guides: [metadata](observability.md#metadata), [Kerberos](connections.md#gss). PostgreSQL docs: [status](https://www.postgresql.org/docs/18/libpq-status.html).

| libpq function | Status | In Weave |
| --- | --- | --- |
| `PQdb` | Mapped | Owning `info().database` effective startup database |
| `PQuser` | Mapped | Owning `info().user` login identity, not later SQL SET ROLE |
| `PQpass` | Different | Selected authentication secrets are cleared after startup, not retained/exported |
| `PQhost` | Mapped | Owning `info().host` selected configured host |
| `PQhostaddr` | Mapped | Typed actual TCP `info().endpoint`; absent for local sockets |
| `PQport` | Mapped | Selected numeric `info().port`; no borrowed string |
| `PQtty` | External | Obsolete libpq compatibility accessor; no Weave tty connection concept |
| `PQoptions` | Mapped | `info().server_options`. The text sent at startup, not current settings |
| `PQstatus` | Partial | Connect Result and `open`; no startup phases, failed PGconn analogue or proactive remote health check |
| `PQtransactionStatus` | Mapped | `transaction()`. Pipelines count as in progress until the last Sync, unlike libpq |
| `PQparameterStatus` | Mapped | `parameter(name)` returns your own copy, or empty if not reported. Needs an idle connection |
| `PQprotocolVersion` | Mapped | Typed `protocol_version`; not libpq's major-only integer representation |
| `PQfullProtocolVersion` | Mapped | Typed negotiated v30/v32 wire value; not libpq's decimal major/minor encoding |
| `PQserverVersion` | Mapped | `info().server_version_number`. Zero if the version is malformed |
| `PQerrorMessage` | Partial | `last_failure()`, and `ConnectionReport` for connection attempts. There is no shared message buffer |
| `PQsocket` | Different | No native socket export or manual readiness integration |
| `PQbackendPID` | Mapped | `backend_process` getter or owning info snapshot |
| `PQpipelineStatus` | Mapped | `pipeline_status()` reports off, on or aborted. It says nothing about connection health |
| `PQconnectionNeedsPassword` | Mapped | `authentication.password_missing` in the connection report |
| `PQconnectionUsedPassword` | Mapped | `authentication.password_requested`. Like libpq, this means the server asked, not that a password was used |
| `PQconnectionUsedGSSAPI` | Mapped | Negotiated authentication method; independent of GSS transport encryption |
| `PQclientEncoding` | Mapped | Typed synchronous client_encoding Result |
| `PQsetClientEncoding` | Mapped | Typed setter confirms server-reported encoding before success |
| `PQsslInUse` | Mapped | Presence of `info().tls` identifies actual TLS transport |
| `PQsslStruct` | Different | No mutable native SSL export; owning TLS attributes/authenticated peer DER instead |
| `PQsslAttribute` | Mapped | Typed TlsInfo library/version/cipher/key_bits/compression/ALPN fields |
| `PQsslAttributeNames` | Different | Fixed typed fields, not a runtime string-key schema or null-connection library probe |
| `PQgetssl` | Different | No OpenSSL handle export |
| `PQinitSSL` | External | No libpq initialization state; OpenSSL 3 engine setup is library-managed |
| `PQinitOpenSSL` | External | No libpq initialization state or caller-provided libpq initialization flags |
| `PQgssEncInUse` | Mapped | `gss_encrypted` reflects actual protected transport |
| `PQgetgssctx` | Different | No raw native GSS context export; provider identity/diagnostic APIs are owning |

## Diagnostics, Notices And Tracing

Guides: [notices](observability.md#notices-and-notifications), [tracing](observability.md#protocol-tracing).
PostgreSQL docs: [control functions](https://www.postgresql.org/docs/18/libpq-control.html).

| libpq function | Status | In Weave |
| --- | --- | --- |
| `PQsetErrorVerbosity` | Different | `DiagnosticFormat.verbosity`, set per call |
| `PQsetErrorContextVisibility` | Different | `DiagnosticFormat.context`, set per call |
| `PQsetNoticeReceiver` | Mapped | Owning noexcept on_notice callback, replacement/save/restore and reset retention |
| `PQsetNoticeProcessor` | Mapped | A notice handler that calls `Diagnostic::format` |
| `PQregisterThreadLock` | External | No libpq internal lock registration; native provider interoperability still needs its own qualification |
| `PQtrace` | Mapped | Owning on_trace observer with metadata default and explicit bounded application-body disclosure |
| `PQuntrace` | Mapped | Empty Trace replacement disables observation and returns prior registration |
| `PQsetTraceFlags` | Different | `TraceOptions`. Login messages are never shown |

## Commands And Streaming Results

Guides: [usage](usage.md), [pipelines](advanced.md#pipelines), [mixed exchanges](advanced.md#mixed-exchanges).
PostgreSQL docs: [running commands](https://www.postgresql.org/docs/18/libpq-exec.html), [asynchronous commands](https://www.postgresql.org/docs/18/libpq-async.html).

| libpq function | Status | In Weave |
| --- | --- | --- |
| `PQexec` | Mapped | Blocking query returns all successful result sets, not only libpq's final result; SQL failures propagate |
| `PQexecParams` | Mapped | Blocking execute with owned nullable text/binary parameters, OIDs and result format |
| `PQprepare` | Mapped | Blocking prepare with parameter OIDs; success is void rather than synthetic command result |
| `PQexecPrepared` | Mapped | Blocking execute_prepared with owned parameter values and format |
| `PQsendQuery` | Different | Lazy query/start_rows/exchange Tasks; no standalone write-only ordinary-command acceptance API |
| `PQsendQueryParams` | Mapped | Async execute or synchronous Pipeline::execute queueing with explicit progress |
| `PQsendPrepare` | Mapped | Async prepare or Pipeline::prepare queueing |
| `PQsendQueryPrepared` | Mapped | Async execute_prepared or Pipeline::execute_prepared queueing |
| `PQsetSingleRowMode` | Mapped | stream, or start_rows/read_row; pipeline RowOptions.chunk_rows = 1 for extended-query delivery |
| `PQsetChunkedRowsMode` | Mapped | `RowOptions::chunk_rows` on pipelines and `exchange`. Set it before sending |
| `PQgetResult` | Mapped | Await query, Exchange::next, Pipeline::next or read_row; owning typed events replace PGresult/null cycles |
| `PQisBusy` | Different | Task completion and busy admission errors, not a pollable ordinary-session progress flag |
| `PQconsumeInput` | Different | Await operations drive input; no arbitrary nonblocking consume-only call |
| `PQenterPipelineMode` | Mapped | Synchronous pipeline() returns an owning exclusive session lease |
| `PQexitPipelineMode` | Mapped | Pipeline::finish requires synchronization, consumed results and drained borrowing Tasks |
| `PQpipelineSync` | Mapped | Queue sync then drive flush/send and consume its correlated barrier; queueing alone is not dispatch |
| `PQsendFlushRequest` | Mapped | `Pipeline::request_flush`. Only queues the request; `send` or `flush` sends it |
| `PQsendPipelineSync` | Mapped | Synchronous Pipeline::sync queueing without implicit transport flush |
| `PQnotifies` | Mapped | Owning take_notifications, explicit wait_notification or consuming on_notification observer |

## COPY, Progress And Fast Path

Guides: [COPY](usage.md#streaming-and-copy), [replication](advanced.md#replication). PostgreSQL docs:
[COPY](https://www.postgresql.org/docs/18/libpq-copy.html).

| libpq function | Status | In Weave |
| --- | --- | --- |
| `PQputCopyData` | Mapped | Await write_copy/Exchange::write; borrowed input survives actual transport completion |
| `PQputCopyEnd` | Mapped | end_copy(error) or Exchange::finish_send(error); finish_copy_send provides COPY BOTH send-half closure |
| `PQgetCopyData` | Mapped | Owning optional chunk from read_copy or Exchange::next; await rather than async flag/zero status |
| `PQgetline` | Different | Modern chunk API; legacy line splitting and terminator handling are not reproduced |
| `PQputline` | Different | Modern write_copy with explicit byte span |
| `PQgetlineAsync` | Different | Modern owning awaited chunks; no legacy line/readiness interface |
| `PQputnbytes` | Mapped | write_copy accepts an explicit byte span |
| `PQendcopy` | Mapped | end_copy drains command/ReadyForQuery; owning terminal results retained |
| `PQsetnonblocking` | Different | Choose Connection Tasks or BlockingConnection; no mode mutation on a shared session |
| `PQisnonblocking` | Different | API type identifies execution model; no mutable mode bit |
| `PQisthreadsafe` | External | No libpq global predicate; Connection remains single execution owner, not a shared thread-safe session |
| `PQping` | Mapped | `ping` or `ping_blocking`, after parsing or loading `Options` |
| `PQpingParams` | Mapped | `ping` with typed `Options`. Bad settings and security failures are errors, not ping results; see [health checks](connections.md#host-selection-and-liveness) |
| `PQflush` | Different | Await writes or Pipeline send/duplex flush; no ordinary-session partial-write polling status |
| `PQfn` | Mapped | call_function with owned nullable values and text/binary formats; SQL failures preserve SQLSTATE |

## Result Inspection

Guide: [results](observability.md#results). A `SELECT` that finds nothing still has columns, so check the
result kind rather than the row count.

| libpq function | Status | In Weave |
| --- | --- | --- |
| `PQresultStatus` | Mapped | `ResultSet` kind and `Outcome`. Errors are not results |
| `PQresStatus` | Mapped | `status_name()`. Uses Weave's names, not `PGRES_*` |
| `PQresultErrorMessage` | Mapped | Diagnostics from `query_outcomes` and similar, or `last_error()` |
| `PQresultVerboseErrorMessage` | Mapped | `Diagnostic::format` with verbosity, context and an optional query. Labels are always in English |
| `PQresultErrorField` | Mapped | Diagnostic::field with owning Diagnostic lifetime; SQLSTATE also encoded in error_code |
| `PQntuples` | Mapped | ResultSet.rows.size() |
| `PQnfields` | Mapped | ResultSet.columns.size() |
| `PQbinaryTuples` | Mapped | Inspect Column/Value Format; no legacy aggregate flag |
| `PQfname` | Mapped | Column.name |
| `PQfnumber` | Mapped | `column_index()`. Same quoting and case rules, but folds only ASCII and rejects malformed quoting |
| `PQftable` | Mapped | Column.table OID |
| `PQftablecol` | Mapped | Column.attribute |
| `PQfformat` | Mapped | Column.format |
| `PQftype` | Mapped | Column.type OID |
| `PQfsize` | Mapped | Column.type_size |
| `PQfmod` | Mapped | Column.modifier |
| `PQcmdStatus` | Mapped | Owning ResultSet.command |
| `PQoidStatus` | Mapped | Checked borrowed inserted_oid_text() preserves INSERT OID spelling; empty for non-INSERT |
| `PQoidValue` | Mapped | Checked synchronous inserted_oid() rejects malformed or overflowing tags; zero for non-INSERT |
| `PQcmdTuples` | Mapped | affected_rows gives checked numeric count instead of borrowed decimal text |
| `PQgetvalue` | Mapped | Value.bytes/data; explicit text/binary handling |
| `PQgetlength` | Mapped | Value.bytes().size(); distinguish NULL through is_null |
| `PQgetisnull` | Mapped | Value::is_null with nullable owned storage |
| `PQnparams` | Mapped | Description ResultSet.parameter_types.size() |
| `PQparamtype` | Mapped | Description parameter_types[index] OID |

## Prepared Statements And Portals

| libpq function | Status | In Weave |
| --- | --- | --- |
| `PQdescribePrepared` | Mapped | Connection::describe, including parameter/column metadata |
| `PQdescribePortal` | Mapped | Connection/BlockingConnection::describe_portal returns owning metadata without executing the portal |
| `PQsendDescribePrepared` | Mapped | Async describe or Pipeline::describe queueing |
| `PQsendDescribePortal` | Mapped | Awaited Connection::describe_portal or Pipeline::describe_portal queueing |
| `PQclosePrepared` | Mapped | close_prepared; success is void rather than synthetic result |
| `PQclosePortal` | Mapped | close_portal; success is void rather than synthetic result |
| `PQsendClosePrepared` | Mapped | Async close_prepared or pipeline queueing |
| `PQsendClosePortal` | Mapped | Async close_portal or pipeline queueing |

## Result Ownership And Construction

Guide: [copies and storage](observability.md#copies-and-storage).

| libpq function | Status | In Weave |
| --- | --- | --- |
| `PQclear` | Different | Owning ResultSet destruction; results can outlive the Connection |
| `PQfreemem` | Different | Standard owning values/deleters instead of public C allocations |
| `PQmakeEmptyPGresult` | Different | Build a `ResultSet`, or use `Outcome::failure(Diagnostic)` for errors |
| `PQcopyResult` | Mapped | `ResultSet::copy()` with `ResultCopyOptions`. Keeps the real result kind instead of forcing `TUPLES_OK` |
| `PQsetResultAttrs` | Mapped | Application-owned columns can be populated directly |
| `PQresultAlloc` | Different | Application-owned C++ allocations; no public result arena allocator |
| `PQresultMemorySize` | Mapped | `ResultSet::memory_size()`. An estimate that counts differently from libpq; see [storage](observability.md#copies-and-storage) |
| `PQsetvalue` | Mapped | Application-owned Row/Value storage can be populated directly |

## Escaping And Display

Guide: [encoding](observability.md#encoding). Escaping needs the right client encoding.

| libpq function | Status | In Weave |
| --- | --- | --- |
| `PQescapeStringConn` | Different | Complete quoted escape_literal, not unquoted fragments dependent on standard_conforming_strings |
| `PQescapeLiteral` | Mapped | Encoding-aware Connection::escape_literal |
| `PQescapeIdentifier` | Mapped | Encoding-aware Connection::escape_identifier |
| `PQescapeByteaConn` | Different | encode_bytea produces hex value text, not an SQL-escaped literal; bind it or quote separately |
| `PQunescapeBytea` | Mapped | Bounded owning decode_bytea accepts hex and legacy bytea representations |
| `PQescapeString` | Different | Standalone escape_literal requires explicit/default UTF8 encoding; no ambient mutable encoding |
| `PQescapeBytea` | Different | Bounded owning encode_bytea; no legacy C SQL-fragment allocation |
| `PQprint` | Different | `ResultSet::format`. No pager, and output differs from libpq |
| `PQdisplayTuples` | Different | Owning table/expanded display; encoding-width policy and safe control rendering differ |
| `PQprintTuples` | Different | Owning configurable headings/separators/NULL/count display; no native output stream mutation |

## Large Objects

Guide: [large objects](advanced.md#large-objects). Importing and exporting files always blocks. PostgreSQL docs:
[large objects](https://www.postgresql.org/docs/18/lo-interfaces.html).

| libpq function | Status | In Weave |
| --- | --- | --- |
| `lo_open` | Mapped | lo::open with typed Access |
| `lo_close` | Mapped | lo::close |
| `lo_read` | Mapped | Owning chunk or caller-owned writable span overload |
| `lo_write` | Mapped | lo::write returns count; write_all handles the complete span |
| `lo_lseek` | Mapped | Checked 64-bit lo::seek supports narrower positions too |
| `lo_lseek64` | Mapped | lo::seek with i64 offset/position and typed Seek |
| `lo_creat` | Mapped | lo::create without requested OID; no obsolete creation-mode argument |
| `lo_create` | Mapped | lo::create with optional requested OID |
| `lo_tell` | Mapped | lo::tell returns i64; caller can check a narrower conversion |
| `lo_tell64` | Mapped | lo::tell |
| `lo_truncate` | Mapped | lo::truncate with checked nonnegative i64 size |
| `lo_truncate64` | Mapped | lo::truncate |
| `lo_unlink` | Mapped | lo::remove |
| `lo_import` | Mapped | Blocking lo::import_file, in `<weave/postgres/large_object_file.hpp>` |
| `lo_import_with_oid` | Mapped | Blocking import_file with requested OID |
| `lo_export` | Mapped | Blocking lo::export_file, in `<weave/postgres/large_object_file.hpp>` |

## Utilities And Authentication Hooks

Guides: [passwords](connections.md#passwords), [OAuth](connections.md#oauth). PostgreSQL docs:
[utilities](https://www.postgresql.org/docs/18/libpq-misc.html), [OAuth](https://www.postgresql.org/docs/18/libpq-oauth.html).

| libpq function | Status | In Weave |
| --- | --- | --- |
| `PQlibVersion` | External | Weave does not wrap/link libpq and has no libpq runtime version to report |
| `PQsocketPoll` | External | No native libpq descriptor; Weave uses IOCP/io_uring rather than a caller polling helper |
| `PQgetCurrentTimeUSec` | External | std::chrono supplies time; no libpq socket-poll deadline format |
| `PQmblen` | Mapped | Bounded character_size with typed encoding; invalid/truncated inputs are Result errors |
| `PQmblenBounded` | Mapped | character_size takes an explicit bounded string_view |
| `PQdsplen` | Partial | character_width exists; UTF8 uses installed ICU rather than identical libpq Unicode tables |
| `PQenv2encoding` | Different | Explicit Options::load/parse_encoding; no hidden environment lookup in encoding helpers |
| `PQencryptPassword` | Mapped | Free password_verifier with explicitly selected legacy MD5 |
| `PQencryptPasswordConn` | Mapped | Connection/blocking password_verifier; explicit or server policy, MD5 needs opt-in |
| `PQchangePassword` | Mapped | Connection/blocking change_password; cleansed owned input and trace payload suppression |
| `PQsetAuthDataHook` | Different | Per-provider owning OAuth callbacks and prompts, not mutable process-global hooks |
| `PQgetAuthDataHook` | Different | Application retains its provider; no process-global registration getter |
| `PQdefaultAuthDataHook` | Partial | Native HTTPS/device provider exists; not every libpq default hook/deployment behavior is qualified |
| `pg_char_to_encoding` | Mapped | parse_encoding returns typed supported encoding |
| `pg_encoding_to_char` | Mapped | encoding_info supplies canonical name |
| `pg_valid_server_encoding_id` | Mapped | encoding_info.server distinguishes frontend-only encodings |
| `PQgetSSLKeyPassHook_OpenSSL` | Different | No global native password-hook registration; explicit owned TLS credential options |
| `PQsetSSLKeyPassHook_OpenSSL` | Different | `TlsPasswordProvider`, set per credential rather than for the whole process; see [credentials](../../tls/README.md#credentials) |
| `PQdefaultSSLKeyPassHook_OpenSSL` | Different | Credential factory never prompts on stdin; applications supply credentials explicitly |

## Lifecycle Events

Guide: [lifecycle events](observability.md#lifecycle-events). PostgreSQL docs: [events](https://www.postgresql.org/docs/18/libpq-events.html).

| libpq function | Status | In Weave |
| --- | --- | --- |
| `PQregisterEventProc` | Mapped | on_event with unique name, owning noexcept handler and stable EventId |
| `PQsetInstanceData` | Mapped | Connection::set_event_data with owning application state |
| `PQinstanceData` | Mapped | Connection::event_data |
| `PQresultSetInstanceData` | Mapped | ResultSet::set_event_data |
| `PQresultInstanceData` | Mapped | ResultSet::event_data |
| `PQfireResultCreateEvents` | Mapped | `attach_events` on a result you built. Skips handlers it already has and retries ones that refused |

## Compatibility Macros

| libpq macro | Status | In Weave |
| --- | --- | --- |
| `PQsetdb` | Mapped | Typed Options and BlockingConnection::connect |
| `PQfreeNotify` | Different | Owning Notification destruction |
| `PQnoPasswordSupplied` | Different | `authentication.password_missing` in the connection report |

Weave has its own types for libpq's status constants. Feature-test macros have no equivalent.

## Capability Boundaries

The partial rows come down to these differences:

- Configuration never reads the environment unless you ask it to.
- Cancelling isn't safe inside a signal handler.
- Connection status and errors are snapshots, not objects you poll.
- Text width and OAuth callbacks follow different rules.

Your own Kerberos domain, hardware keys and FIPS setup need their own testing. See the
[deployment limits](../../../development/testing/README.md#deployment-limits).
