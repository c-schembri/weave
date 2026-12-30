# Testing

## Run The Tests

Windows:

```sh
cmake --preset windows-postgres
cmake --build --preset postgres-debug --parallel 4
ctest --preset postgres-debug --label-exclude benchmark --no-tests=error
```

Linux:

```sh
cmake --preset linux-full-debug
cmake --build --preset linux-full-debug --parallel 4
ctest --preset linux-full-debug --no-tests=error
```

The [build guide](../../docs/build.md) lists the other presets and required packages.

- **On Windows, run tests one at a time.** Many use real connections and deadlines, and can fail when
  the machine is busy.
- **Linux AddressSanitizer needs a bigger stack.** Run `ulimit -s 65536` first. GCC 15.2's sanitized
  build overflows the usual 8 MiB stack in one 20,000-level coroutine test.
- Packaging tests build and install Weave several times. Skip them with `ctest -LE packaging`.

## What CI Runs

Debug, Release and AddressSanitizer builds on both platforms, without benchmarks.

- **Windows:** every module except HTTP.
- **Linux:** every module, on Ubuntu 26.04.

## Optional Tests

These need extra software, so they are off by default. They start their own temporary servers and never
touch an existing one.

| Option | Needs |
| --- | --- |
| `WEAVE_POSTGRES_SERVER_TESTS` | PostgreSQL server programs, in `WEAVE_POSTGRES_SERVER_BIN` |
| `WEAVE_POSTGRES_RESULT_LIBPQ_TESTS` | libpq, to compare results |
| `WEAVE_POSTGRES_TLS_LIBPQ_TESTS` | libpq, to compare TLS behavior |
| `WEAVE_POSTGRES_PASSWORD_LIBPQ_TESTS` | libpq, to compare password handling |
| `WEAVE_POSTGRES_KERBEROS_TESTS` | Linux Kerberos tools |
| `WEAVE_POSTGRES_SSPI_TESTS` | Windows Kerberos |
| `WEAVE_POSTGRES_OAUTH_SERVER_TESTS` | Linux and PostgreSQL 18; add `WEAVE_POSTGRES_KEYCLOAK_TESTS` for a real Keycloak server |
| `WEAVE_POSTGRES_LDAP_SERVER_TESTS` | Linux and OpenLDAP |
| `WEAVE_HTTP_INTEROP` | Go 1.24+; see [HTTP](../../modules/http/docs/usage.md#optional-tests) |
| MySQL server tests | See [MySQL](../../modules/mysql/docs/usage.md#test-against-a-server) |
| Redis and Valkey tests | See [Redis](../../modules/redis/tests/live/README.md) |
| Redis parser fuzzing | See [fuzzing](../../modules/redis/tests/fuzz/README.md) |

## Deployment Limits

Weave is experimental. Passing tests is not a security audit, and can't cover every server, OpenSSL
provider or company network. Before you deploy, know that:

- **Patching is yours.** Keep OpenSSL, ICU, liburing and system security libraries up to date.
- **Windows trust is basic.** Weave imports the Windows root certificates, but doesn't apply Windows'
  full trust and revocation rules. Configure your own CA and revocation settings if you need them.
- **Memory is not fully capped.** Protocol limits bound single messages and results, not the whole
  process. Limit clients and the results you keep.
- **Kerberos needs testing on your domain.** Weave's own tests can't cover your service accounts and
  delegation rules.
- **OAuth trust is yours.** Weave fetches tokens but doesn't verify JWTs or refresh tokens.
- **LDAP service lookup is anonymous and unencrypted.** Use it only on a trusted network.
- **PostgreSQL replication is transport only.** Storing WAL, sending feedback and following timelines
  are up to you.
- **Not supported:** legacy OpenSSL ENGINE, access to native handles, and cancelling from a signal
  handler.
