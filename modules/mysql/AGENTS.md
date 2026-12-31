# MySQL Rules

Read the [general](../../AGENTS.md) and [database](../database/AGENTS.md) rules first.

- MySQL owns its wire protocol, capabilities, authentication, and type, charset and status rules. Reuse Database,
  the public TCP and TLS APIs, and OpenSSL digests. Never depend on PostgreSQL, a native MySQL SDK or Runtime.
- Require TLS with a verified hostname by default, with no fallback. Never send a full password in explicit
  plaintext mode. Wipe owned secrets where possible.
- Limit logical packets and results, and check sequence wrap and continuations. Delivery budgets aren't exact heap
  limits, so don't claim they are.
- Run one protocol operation at a time, and keep the session borrowed for deferred Tasks.
- Cancellation, protocol and resource failures retire the session and drain advanced exchanges. A completed server
  error allows reuse.
- Drain every result set before reuse. Multiple statements need an explicit opt-in. `LOCAL INFILE` is unsupported.
  Never retry.
- Prepared and streamed handles take their session lease before suspending. An abandoned, undrained stream retires
  the session. A pooled session must be drained and reset before reuse.
- Schema changes aren't atomic in MySQL, so don't claim recovery. Migrations need an explicit nontransactional
  policy, a session lock and durable applying/reverting markers.
- Live tests use a private MySQL configured for them, never the user's own.
