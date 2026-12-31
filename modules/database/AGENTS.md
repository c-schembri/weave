# Database Rules

For the shared database code, pools, migrations and JSON. Read the [general rules](../../AGENTS.md) first.

## Shared Code

- The foundation must suit PostgreSQL, MySQL, SQLite, Oracle and SQL Server. Don't treat PostgreSQL as the
  universal model.
- Storage, row selection and record mapping depend only on Core. Networking, execution and async pools are
  separate opt-ins.
- Database owns the portable templates, pool inventory and options. The build-only `weave_database_async` target
  adds async admission on Database and Sync. Never export it, or link a transport or vendor SDK to it.
- Embedded drivers must work without sockets or a Context, and may reuse the pool inventory alone. Never run a
  blocking engine on an I/O worker and call it async.
- Share pool admission and leases. Wire types, authentication, diagnostics, binding, transactions, reset, health,
  affinity and cancellation stay with each driver.
- Use compile-time codecs. No forced virtual calls, full materialization or per-row allocation.
- Keep exact numbers, NULL versus error, vendor details and each driver's borrowing rules. Owning a schema doesn't
  keep a cursor buffer or session-bound object alive.
- No ORM, SQL rewriting, automatic retry or placeholder drivers.

## Matching Driver APIs

- PostgreSQL and MySQL offer the same helpers: `params`, variadic `execute` and `stream`, `query_one`,
  `query_optional`, `query_all`, `scalar`, `transaction` and `unwrap_as`. Streams yield `db::NextRow`. Decoded
  results own their data. Values are always bound, never put into the SQL.
- Pools offer `execute`, `query_one`, `query_optional`, `query_all` and `scalar` too, each on its own lease, and
  `transaction(pool, body)`. Redis pools offer the everyday commands. Those Tasks own their inputs and keep the pool's
  state alive. Leave anything that needs session state to `acquire()`.
- `connect`, `Pool::create` and `BlockingConnection::connect` take a `db::ConnectionUrl` in every driver. A null or empty
  URL is an error. MySQL and Redis parse strictly: decode percent signs, reject unknown options, and keep passwords and
  the URL itself out of errors.
- `transaction(connection, body)` owns its body through cleanup, commits only on success and returns the body's
  error unchanged, with its server diagnostic.
  - Rollback is shielded from cancellation and limited in time. If it fails, the session closes.
  - Reject an open or nested transaction, and one that its body ended.
  - Never retry, add savepoints, or guess whether an interrupted COMMIT happened.
  - PostgreSQL also fails a body that ignored an SQL error. MySQL can't, because its error packets carry no
    status; only a deadlock clears its open flag.
- `command_timeout` (PostgreSQL, MySQL, Redis) and HTTP's `request_timeout` are off by default, use the normal
  timeout path and report `timed_out`. A command that times out closes its session.
- Don't apply `command_timeout` to row streams, COPY, PostgreSQL pipelines or exchanges, notification waits,
  blocking XREAD or XREADGROUP, or migrations.
- SQL errors name the SQLSTATE or MySQL condition. Server text can be private, so it stays in `last_error()` and
  `last_failure()`.

## Migrations

- Migrations describe explicit schema changes, not C++ objects. Keep descriptions and history checks
  vendor-neutral. Compiling, locking and transactions belong to drivers.
- Freeze or version the encoding before changing enum tags or serialization.
- Check the whole manifest before changing anything. Quote identifiers and literals separately, reject names that
  would be cut short, and never silently weaken a constraint or transaction.
- PostgreSQL holds one advisory lock across all migrations and cleanup, and keeps the session borrowed throughout.
- Cleanup is shielded from cancellation. If it fails, retire the session.
- A nontransactional migration writes a durable dirty marker first. Partial failure needs manual recovery.
- Raw SQL is a trusted, vendor-tagged single statement: no transaction control, history or lock changes, or
  encoding changes.
- Never guess a lost commit's outcome, retry blindly, or make up the down SQL.

## JSON

- Glaze is the official JSON library. Keep the pinned headers unmodified in the optional JSON module, without its
  networking or runtime parts. Core and TCP never depend on JSON.
- Reading and writing are synchronous. Keep the native error and byte offset, and never log the document.
- Typed decoding doesn't validate a protocol. PostgreSQL OAuth also rejects duplicate decoded keys, limits bytes,
  depth, nodes and containers, and wipes every decoded key and value. Keep that when upgrading, and never swap in
  ordinary strings or a lossy DOM.
