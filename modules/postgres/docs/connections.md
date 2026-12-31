# PostgreSQL Connections

- [Configuration](#configuration) and [loading settings](#explicit-loading)
- [TLS modes](#tls-modes)
- Authentication: [passwords](#passwords), [Kerberos](#gss), [OAuth](#oauth)
- [LDAP services](#ldap-services)
- [Several hosts and health checks](#host-selection-and-liveness)
- [Cancelling and resetting](#cancellation-and-reset)

`change_password`, `password_verifier`, `cancel_handle` and `reset` are on `db.advanced()`.

## Configuration

```cpp
auto options = co_await weave::unwrap(
  weave::pg::Options::parse("postgresql://app@db.example/app?sslmode=verify-full&sslrootcert=ca.pem"));

options.password = password;
auto database = co_await weave::pg::connect(std::move(options));
```

`parse` accepts URIs and `key=value` strings. It reads no files or environment variables. Unknown settings
fail instead of being ignored.

| Default | Value |
| --- | --- |
| Host | `localhost` over TCP, on Linux too |
| User | None, so you must set one |
| Database | Same as the user |
| TLS | Required, with certificate and hostname checked |
| Connect timeout | 30 seconds per host |
| Command timeout | None |
| Protocol | 3.0 to 3.2 |
| Encoding | UTF8 |

Set `options.command_timeout` to limit each command. Reaching it fails with `timed_out` and closes the
connection. To cancel a slow statement but keep the connection, use the server's own limit instead:
`options.settings = {{"statement_timeout", "5s"}}`. Neither COPY, streams, pipelines nor migrations count
towards `command_timeout`.

If a server can't negotiate protocol 3.2, set the maximum to 3.0.

`option_schema()` lists every supported setting. `Options::info()` shows your current settings without
passwords. The result can still contain private text, so take care when logging it.

### Explicit Loading

`Options::load` also reads the usual PostgreSQL sources:

```cpp
auto options = weave::pg::Options::load("service=app", {
  .environment = false,
  .user_files = false,
  .service_file = "services.conf",
  .password_file = "passwords.conf",
  .system_files = false,
});
```

Environment variables, user files and system files are all on by default. If a setting appears twice, the
first of these wins:

1. The connection string
2. The selected service
3. Environment variables
4. Defaults

| File | Linux | Windows |
| --- | --- | --- |
| Passwords | `~/.pgpass` | `%APPDATA%\postgresql\pgpass.conf` |
| Services | `~/.pg_service.conf` | `%APPDATA%\postgresql\.pg_service.conf` |

- `PGPASSFILE`, `PGSERVICEFILE` and `PGSYSCONFDIR` change these locations.
- The password file is read only if you don't set a password.
- On Linux, a password file that others can read **fails** instead of being skipped. On Windows, you must
  protect it yourself.
- If you don't set a user, your system account name is used.
- Loading blocks the thread, so do it before you start workers.

### libpq Migration Profile

`Options::load(text, {.libpq_compatibility = true})` uses libpq's looser defaults: `sslmode=prefer`,
protocol 3.0, and certificates from `~/.postgresql` or `%APPDATA%\postgresql`. It makes moving from libpq
easier, but doesn't copy all of its behavior.

## TLS Modes

| `sslmode` | Encrypted | Checks who the server is |
| --- | --- | --- |
| `verify-full` (default) | Yes | Certificate and hostname |
| `verify-ca` | Yes | Certificate only |
| `require` | Yes | Only if you supply a root certificate |
| `prefer` | If possible | No |
| `allow` | Only if the server insists | No |
| `disable` | No | No |

Use `verify-full` unless you have a reason not to. The others can let someone impersonate your server.

- To trust a private CA, set `sslrootcert`.
- `prefer` falls back to plain text only if the server refuses TLS or the handshake fails. A bad
  certificate or a rejected password never causes a fallback.
- `sslnegotiation=direct` starts TLS straight away and needs at least `require`.
- You can supply a prepared `TlsContext` in `Options::tls` instead. See [TLS](../../tls/README.md) for
  client certificates, revocation and key logging.

On Linux and Windows, a host that is a directory path uses a local socket. This needs `sslmode=disable`. On
Linux, `requirepeer` also checks which account runs the server. It needs `Options::load`.

## Authentication

Weave uses the method the server asks for, if your settings allow it.

| Method | Allowed |
| --- | --- |
| SCRAM-SHA-256, with or without channel binding | Yes. The server must prove it knows the password too |
| MD5 | Only if you opt in. It is outdated |
| Plain password | Only if you opt in, and only over verified TLS or Kerberos encryption |
| Kerberos, OAuth | Only if you supply a provider |

`require_auth` limits the methods further. `ChannelBinding::require` insists on a login tied to the TLS
connection.

### Passwords

`change_password(user, password)` hashes the new password on your side, so the server and its logs never see
it. `password_verifier(user, password)` only creates the hash.

- Both use SCRAM-SHA-256 with 4,096 iterations by default. MD5 needs an opt-in.
- Hashing uses CPU and holds up the thread briefly.
- If the call is interrupted, the password may already have changed.

Connection pooling software can log in with a `ScramKey` pair instead of a password. A client key alone
isn't enough.

### GSS

Kerberos needs a `GssContext`, created during setup. Use the server's real hostname, not an IP address.

- **Linux:** uses the default credential cache or a file. Build with `WEAVE_POSTGRES_GSSAPI=ON`, the
  default.
- **Windows:** uses the calling thread's account. NTLM is refused.

Kerberos login doesn't encrypt traffic. For that, use TLS, or set `gssencmode` to `prefer` or `require`.
`prefer` falls back only if the server says no.

Test it on your own domain before you rely on it. Weave's tests can't cover your service accounts and
delegation rules.

### OAuth

OAuth needs an `OAuthProvider`: either your own function that returns a token, or the built-in device flow.

- The issuer must be an HTTPS address, and match the server's exactly.
- For the device flow, your prompt must show the user the address **and the code**. Weave doesn't open a
  browser.
- Tokens are sent only over a protected connection.
- To reuse tokens, supply a cache lookup. It must return at once. A rejected token isn't refreshed for you.

Weave doesn't check token signatures or handle refresh tokens.

### LDAP Services

Connection settings can come from an LDAP directory. Turn on both `WEAVE_POSTGRES_LDAP=ON` and
`ConfigSources.ldap = true`.

**The lookup is anonymous and unencrypted**, so use it only on a trusted network. It blocks the thread, for
up to a minute per lookup plus any DNS delay.

## Host Selection And Liveness

List several hosts and Weave tries them in order, or shuffled. It connects to the first suitable one.

- `target_session_attrs` picks the kind of server: any, read-write, read-only, primary, standby, or
  prefer-standby.
- An unreachable or unsuitable server means trying the next. **A failed login or certificate check stops
  the search.**
- The timeout applies to each host. Wrap `connect` in `weave::timeout` to limit the whole search.
- `Host.address` sets the IP address while still checking the certificate against the hostname.
- Queries are never moved to another server.

`ping` tells you whether a server accepts connections, without logging in. TCP keepalive is on by default.

## Cancellation And Reset

```cpp
auto cancel = co_await weave::unwrap(database.advanced().cancel_handle());

// Elsewhere, while a query is running:
co_await cancel.request();
```

Then keep waiting for the original query. It fails if it was cancelled in time, but may already have
finished.

`reset(options)` closes the session and connects again, with fresh options. Finish all Tasks first. Weave
never reconnects by itself, and pooled connections can't be reset.

To see which hosts were tried and why they failed, pass a
[`ConnectionReport`](observability.md#diagnostics).
