# Build And Install

## What You Need

Everything needs a C++23 compiler, CMake 3.25+ and Git.

- **Windows:** x64 and Visual Studio 2022 with the C++ workload.
- **Linux:** kernel 5.11+ with io_uring allowed, GCC 14+, glibc, liburing 2.3+ and pkg-config.

macOS is not supported. Some modules need more:

| Module | Also needs |
| --- | --- |
| TLS, MySQL, Redis | OpenSSL 3.5+ |
| HTTP | OpenSSL 3.5+, zlib and a C compiler |
| PostgreSQL | OpenSSL 3.5+, ICU 70+ and a C compiler; on Linux also MIT Kerberos (`krb5`, `krb5-gssapi`) |
| Tests | Python 3.11+ |
| Tokio benchmark | Rust |

No database client library is needed. To build PostgreSQL without Kerberos on Linux, set
`WEAVE_POSTGRES_GSSAPI=OFF`. Keep OpenSSL patched.

## Include Only What You Need

```cmake
set(WEAVE_MODULES "tcp;runtime" CACHE STRING "" FORCE)
add_subdirectory(external/weave)

target_link_libraries(my_app PRIVATE weave::tcp weave::runtime)
```

Weave builds the modules you list and whatever they depend on.

| Module | Header | CMake target |
| --- | --- | --- |
| Tasks, results, streams | `<weave/core.hpp>`, `<weave/stream.hpp>` | `weave::core` |
| Context and timers | `<weave/io.hpp>` | `weave::io` |
| Worker threads | `<weave/runtime.hpp>` | `weave::runtime` |
| TCP | `<weave/tcp.hpp>` | `weave::tcp` |
| UDP | `<weave/udp.hpp>` | `weave::udp` |
| Local sockets | `<weave/local.hpp>` | `weave::local` |
| Channels and semaphores | `<weave/sync.hpp>` | `weave::sync` |
| TLS | `<weave/tls.hpp>` | `weave::tls` |
| HTTP | `<weave/http.hpp>` | `weave::http` |
| JSON | `<weave/json.hpp>` | `weave::json` |
| Database mapping and migrations | `<weave/database.hpp>` | `weave::database` |
| PostgreSQL | `<weave/postgres.hpp>` | `weave::postgres` |
| MySQL | `<weave/mysql.hpp>` | `weave::mysql` |
| Redis | `<weave/redis.hpp>` | `weave::redis` |

- Core, database and JSON are header-only. The rest are static libraries.
- Select both `http` and `json` to get `<weave/http/json.hpp>`.
- Tests, examples and benchmarks are off by default. Turn them on with `WEAVE_BUILD_TESTS`,
  `WEAVE_BUILD_EXAMPLES` and `WEAVE_BUILD_BENCHMARKS`.

If CMake can't find a dependency, set `OPENSSL_ROOT_DIR`, `ICU_ROOT` or `ZLIB_ROOT`.

## Keep Your Builds Fast

Precompile `<weave>` in your own targets, so an edit doesn't read every header again:

```cmake
target_precompile_headers(my_app PRIVATE <weave>)
```

- Add other headers that most of your files use, such as `<chrono>`, to the same line.
- Weave's headers avoid the slowest standard headers. Include `<chrono>` yourself for literals such as `10s`,
  dates or `system_clock`, `<format>` for `std::format`, and `<algorithm>`, `<charconv>` or `<functional>` when you
  use them.
- Weave precompiles its own headers while it builds, which never affects your targets. Configure with
  `-DCMAKE_DISABLE_PRECOMPILE_HEADERS=ON` to turn that off.
- JSON is the slowest module to compile, because the bundled Glaze library is all headers. Without precompiling,
  keep JSON code in as few source files as you can.

## Install

```sh
cmake -S . -B build/tcp -DWEAVE_MODULES=tcp
cmake --build build/tcp --config Release
cmake --install build/tcp --config Release --prefix C:/Libraries/weave
```

Then point your project's `CMAKE_PREFIX_PATH` at the install folder:

```cmake
find_package(weave CONFIG REQUIRED COMPONENTS tcp)
target_link_libraries(my_app PRIVATE weave::tcp)
```

### Copy DLLs On Windows

`weave_copy_runtime_dlls` copies the OpenSSL, ICU and zlib DLLs next to your program after each build.
Call it after linking, in the same directory that defines the program:

```cmake
target_link_libraries(my_app PRIVATE weave::http weave::postgres)
weave_copy_runtime_dlls(my_app)
```

- If you link Weave indirectly, name the modules: `weave_copy_runtime_dlls(my_app http postgres)`.
- If the DLLs aren't found, set `WEAVE_TLS_RUNTIME_DIR`, `WEAVE_POSTGRES_RUNTIME_DIR` or
  `WEAVE_HTTP_RUNTIME_DIR` to their folder.
- It copies whatever it finds when CMake configures, so check the versions before you ship.
- It does nothing on Linux.

## Develop On Windows

```sh
cmake --preset windows-postgres -DOPENSSL_ROOT_DIR=C:/Libraries/openssl -DICU_ROOT=C:/Libraries/icu
cmake --build --preset postgres-debug --parallel 4
ctest --preset postgres-debug --label-exclude benchmark --no-tests=error
```

| Configure preset | Build and test presets | Contents |
| --- | --- | --- |
| `windows-ci` | `ci-debug`, `ci-release` | Base networking |
| `windows-tls` | `tls-debug`, `tls-release` | Adds TLS |
| `windows-postgres` | `postgres-debug`, `postgres-release` | Adds PostgreSQL, MySQL and Redis |
| `asan-postgres` | `asan-postgres` | The same, with AddressSanitizer |
| `windows` | `debug`, `release` | Base networking, with benchmarks and library comparisons |
| `windows-runtime-bench` | `runtime-bench` (build only) | Runtime scaling benchmark |

No Windows preset includes HTTP yet, so add it with `-DWEAVE_MODULES=http`. AddressSanitizer needs its
Visual Studio component installed.

## Develop On Linux Or WSL

```sh
sudo apt-get install g++ cmake ninja-build liburing-dev libssl-dev libicu-dev libkrb5-dev zlib1g-dev pkg-config git python3
cmake --preset linux-full-debug
cmake --build --preset linux-full-debug --parallel 4
ctest --preset linux-full-debug --no-tests=error
```

- `linux-full-debug`, `linux-full-release` and `linux-full-asan` include every module.
- `linux-debug`, `linux-release` and `linux-asan` stop at TLS, for a faster build.
- Run `ulimit -s 65536` before the AddressSanitizer tests.
- In unoptimized GCC builds, a long loop of awaits that finish at once, such as reading thousands of buffered
  rows, can overflow the stack. Compile with `-foptimize-sibling-calls` to prevent it. `-O2` includes it.
- GCC 15.2 leaks memory when one coroutine has two `auto [a, b] = co_await ...` lines on a `std::tuple` or
  `std::pair` and the second one waits. Structs are fine, and `when_all` returns one. For a tuple, store it
  first: `auto pair = co_await ...; auto &[a, b] = pair;`.
- Your distribution may ship an older OpenSSL than 3.5.

In WSL, builds are faster on the Linux filesystem:

```sh
cmake --preset linux-full-debug -B ~/.cache/weave
cmake --build ~/.cache/weave --parallel 4
ctest --test-dir ~/.cache/weave --output-on-failure --no-tests=error
```

## If Something Fails

- **Context creation fails on Linux:** io_uring is probably blocked. Containers often do this.
  Weave has no epoll fallback.
- **Link errors with liburing 2.6+:** programs that link Weave's static libraries need liburing 2.4+ too.

Next: [testing](../development/testing/README.md) and [benchmarks](../development/benchmarks/README.md).
