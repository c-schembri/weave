# Architecture

For people changing Weave. To use it, start with [Execution](../modules/io/README.md).

## Layout

```text
modules/<feature>/
  include/weave/       public headers
  include/weave/<feature>/detail/
                       installed template code, not a supported API
  src/                 private code, with windows/ and linux/ where they differ
  tests/  examples/  benchmarks/
  README.md  docs/     guides
  cmake/               build helpers
development/
  build/               shared CMake rules
  packaging/           install support and its tests
  testing/             cross-module tests and shared fixtures
  benchmarks/          shared benchmark tools
docs/                  overview, build guide and feature list
```

Everything about a feature lives in its module. Nothing in `development/` is installed.

## Dependencies

```text
core <- io <- runtime
           <- tcp   <- tls <- {http, postgres, mysql, redis}
           <- udp
           <- local <- postgres
           <- sync  <- tls
core <- database <- {postgres, mysql, redis}
core <- json     <- postgres (http + json adds an optional adapter)
```

- TCP and Runtime don't depend on each other.
- Protocol modules use public stream APIs, never IOCP or io_uring directly.
- Public headers contain no operating system, OpenSSL or ICU types.

## How I/O Runs

- A **Context** owns native I/O and runs on the thread that created it.
- A **Runtime** owns several worker threads, each with its own Context.
- **Windows** uses IOCP. Workers have separate completion ports by default and can share one instead.
- **Linux** gives each Context its own io_uring. Work from other threads is queued to the owner.

Three rules keep this safe:

1. Buffers and operation records stay alive until the kernel has finished with them, even after
   cancellation.
2. A finished operation resumes its task through that task's own Context or scheduler, never on the
   thread that cancelled it.
3. One task tree never runs on two threads at once, even when work stealing moves it.

When an awaited task fails, the error goes straight to its parent, which stops there. Child tasks are
cleaned up before their parents. `as_result` stops an error at that point.

## Databases

`weave::database` holds what the drivers share: row storage, column lookup, struct mapping, migration
descriptions and pool bookkeeping. It depends only on Core.

Each driver keeps its own wire protocol, authentication, types, transactions, cancellation and session
reset. Exact values and vendor details are kept rather than forced into a common type. Redis reuses
only the pool bookkeeping.

A pool cleans a session when it is **next checked out**, not when it is returned. Returning a
connection is therefore immediate.

Weave has no ORM, SQL rewriting or automatic query retry, by design.

## Where Code Goes

- Helpers used by one file go in an anonymous namespace.
- Internals shared between files go in the owning module's `detail` namespace.
- Public APIs go in `weave`, or a feature namespace such as `weave::tcp` or `weave::pg`.

See the [development rules](../AGENTS.md) for style and the full list of constraints.
