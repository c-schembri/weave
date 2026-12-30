# TLS

TLS 1.2 and 1.3 over TCP and other Weave streams, using OpenSSL 3.5+. Include `<weave/tls.hpp>` and link
`weave::tls`.

## Client

```cpp
auto credentials = weave::TlsContext::client();
if (!credentials) {
  co_await weave::fail(credentials.error());
}

auto client = co_await weave::tls::connect(*credentials, "example.com", 443);
co_await client.write_all(request);
co_await client.shutdown();
```

The server's certificate and hostname are checked by default. To trust a private CA, set `ca_file`. This
replaces the default trusted roots.

On Windows, the default trust is the system's root certificates. Windows' own revocation and enterprise
rules are not applied.

## Server

```cpp
auto credentials = weave::TlsContext::server({
  .certificate_file = "server.pem",
  .private_key_file = "server-key.pem",
});
```

Accept a TCP connection and pass it to `weave::tls::server` to add TLS. The
[echo server](examples/echo/README.md) is a complete example.

### Client Certificates

To require a certificate from clients, add their CA to the server options:

```cpp
  .client_auth = weave::TlsClientAuth::required,
  .ca_file = "client-ca.pem",
```

Clients supply their own `certificate_file` and `private_key_file`. A valid certificate tells you who
connected. Deciding what they may do is up to you.

## I/O And Lifetime

TLS streams read and write like [TCP streams](../tcp/README.md#reading-and-writing), with these differences:

- `shutdown` and `shutdown_send` send messages, so you await them.
- `read` returns zero only after the peer ends TLS properly. If the connection is just cut, you get
  `TlsError::truncated`.
- Cancelling a read or write that has started breaks the connection. Close it afterwards.
- Destroying a stream doesn't end TLS politely. Call `shutdown` first.

The handshake has 30 seconds by default, and at most 24 hours. Each connection keeps about 17 KiB for
reading and 17 KiB for writing, or up to 51 KiB for large writes. `TlsLimits` sets the other buffer limits.

## Credentials

A `TlsContext` is a cheap, read-only copy of your settings.

- **Create it before starting workers.** Loading files blocks the thread.
- **To rotate certificates, create a new one.** Existing connections keep the old one.
- Keys can be PEM, DER or a configured OpenSSL STORE location. Hardware ENGINE plugins aren't supported.
- For an encrypted key, supply a password or a `TlsPasswordProvider` callback, not both. Weave never
  prompts for one.
- Weave wipes its own copies of passwords where it can, but can't wipe yours.

## Choosing A Protocol (ALPN)

Set `alpn` to the protocols you support, such as `{"h2", "http/1.1"}`. For a single connection,
`required_protocol` offers one protocol and fails if the peer doesn't choose it.

## Weaker Checks

You can skip the hostname check (`certificate`) or all checks (`none`). With `none`, the connection is
encrypted but **you don't know who you are talking to**. `TlsInfo` reports which checks were made.

Turning off SNI only stops the hostname being sent. It doesn't weaken checking.

`TlsCipherPolicy` changes ciphers, groups and signatures. OpenSSL security levels below 2 are refused.

## Revocation

Nothing is checked unless you ask for it.

- **CRL:** checks files or a hashed directory you supply. A missing, stale or invalid list fails the
  handshake. Weave never downloads one.
- **OCSP:** the server attaches a signed status, which you must keep fresh. The client can require it.

You can't combine enforced OCSP with session resumption.

## Session Resumption

Resumption makes reconnecting faster, and is off by default.

- Clients save a `TlsSession`, which works once and only for the same server and settings.
- With TLS 1.3 it may not be available until you have read some data.
- Check `session_reused()` to see whether it worked.
- Servers use tickets or a cache. Sessions last 10 minutes by default.
- `clear_sessions()` clears the cache, but not tickets already sent. To cancel those, create new
  credentials.

## Decrypting Traffic For Debugging

`key_log_file` writes keys that let Wireshark decrypt your traffic. **Anyone with the file can read those
connections**, so never use it in production.

- The `SSLKEYLOGFILE` environment variable doesn't turn it on.
- The file must be private to you. Weave refuses unsafe permissions and symbolic links.
- If writing fails, TLS fails too.

## Key Exporters

The exporter API derives keys for your own protocol from a TLS connection. Treat its output as secret.
