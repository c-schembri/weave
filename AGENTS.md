# Weave Development Rules

These rules apply everywhere. **Before changing an area below, read its own rules too:**

| Area | Rules |
| --- | --- |
| Tasks, Context, Runtime, cancellation, timers, TCP, UDP, DNS, local sockets, Sync | [modules/io/AGENTS.md](modules/io/AGENTS.md) |
| TLS | [modules/tls/AGENTS.md](modules/tls/AGENTS.md) |
| Shared database code, pools, migrations, JSON | [modules/database/AGENTS.md](modules/database/AGENTS.md) |
| MySQL | [modules/mysql/AGENTS.md](modules/mysql/AGENTS.md) |
| PostgreSQL | [modules/postgres/AGENTS.md](modules/postgres/AGENTS.md) |
| Benchmarks | [development/benchmarks/AGENTS.md](development/benchmarks/AGENTS.md) |

[Architecture](docs/architecture.md) explains the layout and how I/O runs.

## Goals

- Simple APIs come first. Correctness is not negotiable.
- Keep common work obvious and ownership clear. Prefer one clear name per operation over aliases.
- Base performance decisions on measurements. Prefer compact hot state, batched work and explicit
  ownership; no speculative class hierarchies or per-operation shared ownership.

## Language And Platforms

- C++23 and CMake. Windows uses IOCP; Linux uses liburing/io_uring. No epoll or macOS backend.
- Exceptions are off in our targets through the private `weave_no_exceptions`. Never export those flags:
  consumers may use exceptions.
- Don't write TLS, cryptography, or HTTP parsing from scratch. Use proven libraries.

## Errors And Tasks

- Asynchronous functions return `Task<T>`. Synchronous functions that can fail return `Result<T>`.
  No throwing operational APIs, and no legacy Async layer.
- Awaiting a Task passes its error up. Use `as_result()` to recover.
- A `Result` is never awaited. That covers spawn, listen with an explicit Context, `no_delay`,
  `shutdown_send`, `cancel` and `close`. Check it, or inside a Task:
  - `co_await fail(error)` fails the Task.
  - `co_await unwrap(result)` takes the value or fails the Task. It never suspends on success, and is the
    only explicit Result adapter.
  - `co_return result` in a Task that returns a value takes the value or fails the Task.
  - `co_await row["id"].unwrap_as<int>()` is `unwrap(as<int>())` for database values, fields and rows.
- `report_error(result)` prints a failed Result's error and returns 1. Don't pass `result.error()`.
- `WEAVE_LOG_*` uses `std::format` syntax. Pass values as they are, including a `std::error_code`: no casts,
  `.c_str()` or `.message()`.
- A failing HTTP handler answers 500, or the status in `http::status_error`, without the reason. Never send an error's
  text to the client. A broken body read or cancellation still ends the connection or stream.
- Prefer `unwrap` and `unwrap_as` in examples and docs over a check followed by `fail()`.
- Contracts that application code can break use `require(condition, reason)`, naming the misuse in plain
  words. Never put payloads, SQL, credentials or endpoints in a reason.

## Modules

- Each feature lives in `modules/<name>/`: its CMakeLists, `include/weave/`, `src/`, tests, examples,
  benchmarks and guides. Shared build, packaging, test and benchmark code belongs in
  `development/<component>/`, never in the public API.
- Don't recreate root `scripts/`, `tests/` or `test_support/`. Don't add empty directories, empty modules or
  hierarchies for features that don't exist yet.
- Dependencies go one way:
  - `core <- io <- {runtime, tcp, udp, local, sync}`
  - TLS depends on TCP and Sync, not Runtime. TCP and Runtime never depend on each other.
  - Core has no operating system dependencies. Stream concepts and helpers belong there.
- Protocol modules use public transport APIs, never IOCP or the scheduler directly.
- Keep optional integrations separate. WebSocket framing, for example, must not need a full HTTP stack.
- Export one `weave::<name>` target per module, and no monolithic library. `WEAVE_MODULES` selects what to
  build; `find_package` components select what to import.
- `<weave>` is the one-line include for users. It covers exactly the linked modules, through the
  `WEAVE_HAS_<MODULE>` definitions that `weave_module` exports, never through installed files.
  - Add every new public module header to it.
  - It stays in `modules/core/umbrella`, because it can't sit beside the `weave/` folder.
  - Examples and docs use it. Library sources, tests and benchmarks use focused headers.
- Public headers compile on their own and contain no operating system, OpenSSL, ICU or libpq types.
- Keep public headers fast to compile. The layout test checks the first rule:
  - They never include `<chrono>`, `<format>`, `<filesystem>`, `<functional>`, `<charconv>`, `<algorithm>` or stream
    headers. Use `chrono`, `format`, `function`, `invoke` and `number` from `weave/core/detail/`.
  - Include `<variant>` only where a public type is a `std::variant`. `monostate.hpp` covers `std::monostate`.
  - Put code that isn't a template in a source file, and add an `extern template` for the usual instantiation.
  - Files that use `10s`, dates or `std::format` include those headers themselves.
- Modules with many sources use `weave_precompile`. Sources still include what they use: the `linux-full-release` and
  `asan-postgres` presets build without precompiled headers to check that.
- Installed template code goes in `<name>/detail/`. Private headers stay in `src/` and are never installed.
- Platform code goes in the owner's `src/windows/` and `src/linux/`.
- Tests, examples and benchmarks are opt-in for consumers. A library-only build fetches nothing. Example and
  benchmark dependencies stay private to their targets.
- Keep the include paths in `.vscode/settings.json` matching the modules. Never use a recursive one.

## Examples

- An example belongs to the feature it shows, not to everything it uses. Split files that show several.
- Group a family under `examples/<scenario>/` with one README. Let folders carry repeated names, and keep each
  source self-contained.
- Keep executable names and output paths when only moving source.
- The Trantor TCP comparison turns exceptions on, because that library needs them, and uses only Core's port
  header. Keep that isolated.

## Tests

- Run CTest in Debug and Release. An empty selection is a failure: use `--no-tests=error`.
- Run the packaging tests when changing modules, public headers or the build.
- Cover immediate failure, pending completion, EOF, partial I/O and cancellation when changing those paths.
- Add permanent tests once a feature or fix is confirmed. Delete scratch tests, probes and scripts before
  committing.
- Failed `REQUIRE` assertions don't stop a test here, because exceptions are off. Return before using a failed
  Result.
- Tests that wait for real time must allow for crossing a second boundary, then still verify expiry.
- Tests use made-up fixtures, never local results, public DNS or a service belonging to the user.
- Cross-module tests go in `development/testing/integration/`, shared fixtures in
  `development/testing/support/`, and packaging tests in `development/packaging/tests/`.
- Rerun the gates in [development/testing/README.md](development/testing/README.md) after security-sensitive
  changes. Never call automated tests a security audit.

## Automation

- Write automation in Python 3.11+ with only the standard library. No shell scripts or pip packages. Use CMake
  presets and CTest rather than repeating them in a task runner.
- Python is for development only. Look for it only when tests are enabled.
- Generate migration manifests in CMake, in the build folder. That feature must not need Python or parse C++.
- Start programs with argument lists, never `shell=True`. Use `wsl --exec` for Linux.
- Test tools with `unittest` and synthetic data, registered with CTest.
- Keep Windows process ownership and metadata collection in isolated helpers.
- Don't commit build products or benchmark results.

## Documentation

- Write short, plain docs for people. Keep the README to entry points, with one guide per topic beside its
  module, linked from [docs/README.md](docs/README.md). Root `docs/` is for the whole repository.
- Update the existing guide instead of adding a status page or diary. Old investigations belong in Git history.
- Give public types and functions a short `///` comment: what it does, then threads, failure, cancellation and
  ownership where they matter. Say what is copied, moved or borrowed, and what a lazy Task keeps. Skip trivial
  members.
- Check comments against the code. Be honest about unsupported features, limits and fatal contracts.

## C++ Style

- Use the checked-in `.clang-format` (clang-format 23, bundled with the VS Code C++ extension): two spaces, 120
  columns, pointer and reference markers next to the name, function braces on their own line and other braces
  attached. Don't sort includes automatically.
- Always brace `if`, `else`, `for`, `while` and `do`, including in docs. clang-format skips macros and code
  around preprocessor branches, so brace those by hand.
- Write for people. Leave a blank line between definitions and around namespace bodies, and between logical
  steps in a function. No compressed one-line definitions.
- Prefer named values and predicates to nested calls, long ternaries and dense conditions. When extracting one,
  keep short-circuit order, null checks and conditional side effects, and capture OS errors before another call
  can replace them.
- Start an `if` condition on the same line. Wrap long argument lists one per line with a two-space indent.
- Name a collection before looping over it, instead of writing a list in the loop header.
- Use `auto` when the initializer makes the type clear. Keep explicit types where width or an external API
  matters.
- Name a factory's result after the object: `auto ctx = Context::create()`. Check `ctx`, use `ctx->`, and pass
  `*ctx`. Don't add `ctx_result` variables or reference aliases. The same goes for runtimes.
- Put file-local helpers in an anonymous namespace inside `weave`, before member definitions, without extra
  `static`. `weave::detail` is only for internals shared between files or needed by headers. Private nested
  `Impl` definitions stay in their enclosing namespace. Explain exceptions, such as friend hooks. Examples,
  tests and benchmarks may use `static`.
- Use the types in `modules/core/include/weave/types.hpp` (`i32`, `u64`, `f64`) for sized Weave data. Keep
  `std::size_t` for sizes, `std::uintptr_t` for pointer arithmetic, and native types at OS boundaries.
- `b8` to `b64` store booleans: zero is false, anything else is true. They aren't bitmasks. Use `bool` for
  predicates, and don't change layouts just to use them.
- Asio, libuv, uSockets and other standalone comparison code keeps standard types.
- Don't reformat fetched dependencies, generated files or archived evidence, or churn unrelated files.
