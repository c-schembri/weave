# Execution

How Weave runs asynchronous code. Everything else builds on this page.

- [Tasks and errors](#tasks-and-errors)
- [Context](#context): run tasks on your own thread
- [Runtime](#runtime): run them on several threads
- [Starting background work](#background-work)
- [Running tasks together](#run-tasks-together)
- [Cancellation](#cancellation), [timers](#timers) and [Ctrl+C](#stop-on-ctrlc)
- [Lifetime rules](#lifetime-rules)

## Tasks And Errors

An asynchronous function returns `Task<T>`. Nothing runs until you await it.

```cpp
weave::Task<void> echo(weave::TcpStream client)
{
  std::array<std::byte, 4096> buffer;

  while (auto received = co_await client.read(buffer)) {
    co_await client.write_all(std::span{buffer}.first(received));
  }
}
```

If `read` fails, `echo` stops there and passes the error to its caller. You don't check each call. To
handle an error yourself, use `as_result`:

```cpp
auto result = co_await weave::as_result(operation());
if (!result) {
  WEAVE_LOG_ERROR("Operation: {}", result.error());
}
```

Synchronous functions return `Result<T>`, which is `std::expected<T, std::error_code>`. **You can't await
one** directly. Check it, or inside a Task use `unwrap` to take the value or pass the error up:

```cpp
auto listener = co_await weave::unwrap(weave::tcp::listen(ctx, "127.0.0.1", 8080));
```

Weave doesn't use exceptions. Breaking a documented rule or running out of memory ends the program.
Your own code can use them, but must catch them before they leave a task or callback.

## Start A Program

Include `<weave>` and link `weave::io`:

```cpp
int main()
{
  return weave::run_main(serve(8080));
}
```

`run_main` runs one task to the end. It prints an error and returns 1 if the task fails. Ctrl+C cancels the
task, waits for its cleanup and returns 0. A second Ctrl+C ends the program at once. A `Task<int>` sets its
own exit code.

To use several worker threads, link `weave::runtime` and pass the number of workers. Zero means one per
hardware thread:

```cpp
return weave::run_main(serve(8080), {.workers = 4});
```

Independent tasks, such as the clients of a server, then run in parallel, so protect data they share.

For more control, use a Context or Runtime yourself.

## Context

A Context runs tasks on the thread that created it. Include `<weave>` and link `weave::io`:

```cpp
auto ctx = weave::Context::create();
if (!ctx) {
  return weave::report_error(ctx);
}

auto result = ctx->run(operation());
if (!result) {
  return weave::report_error(result);
}
```

- `run(task)` returns when that task finishes. Other tasks you started may still be unfinished.
- `run()` keeps going until something calls `request_stop()`, then finishes the remaining work.

You can handle many connections on one Context. Add a Runtime only when you need more CPU.

## Runtime

A Runtime runs tasks on several worker threads. Include `<weave>` and link `weave::runtime`:

```cpp
auto runtime = weave::Runtime::create({
  .workers = 4,
  .scheduler = weave::Scheduler::work_stealing,
});
if (!runtime) {
  return weave::report_error(runtime);
}

auto result = runtime->run(operation());
```

| Scheduler | Behavior |
| --- | --- |
| `work_stealing` | Idle workers take tasks from busy ones |
| `worker_affine` | A task stays on the worker it started on |

- `workers = 0` uses one worker per hardware thread.
- A task never runs in parallel with the tasks it awaits directly. Separately spawned tasks can.
- `spawn_on` and `detach_on` choose the worker.
- Don't call `run` from inside a task. Spawn the work and await its handle instead.
- Long calculations hold up a worker. Call `co_await ctx.yield()` now and then.

| To stop | Effect |
| --- | --- |
| `join()` | Finish all work |
| `request_stop()` | Ask all work to cancel |
| `shutdown()` | Cancel, then wait. Destroying the Runtime does the same |

On Windows, workers can share one completion port instead of having one each. It is
[faster in some cases and slower in others](../runtime/benchmarks/README.md), so it is off by default.
Linux doesn't support it.

## Background Work

| Call | Use it when |
| --- | --- |
| `spawn(task)` | You want the result later. Returns a `JoinHandle` |
| `detach(task)` | You don't. Pass an error handler to hear about failures |
| `weave::detach(task)` | The same, from inside a task |

```cpp
auto job = co_await weave::unwrap(ctx->spawn(operation()));
auto value = co_await std::move(job);
```

- Dropping a handle doesn't cancel the work.
- From normal code outside any task, `std::move(*job).get()` blocks until the result is ready.
- `detach` without a handler ignores errors.

Prefer a named coroutine that takes its arguments by value. **Don't call a capturing lambda coroutine and
let the lambda go away**: its captures die with it. Pass the lambda itself instead, as in
`ctx->spawn([value]() -> weave::Task<void> { ... })`, and Weave keeps it alive. Anything it captures by
reference is still up to you.

## Run Tasks Together

| Call | If one fails |
| --- | --- |
| `when_all(a, b)` | Waits for the rest, then fails |
| `try_join(a, b)` | Cancels the rest, waits for them, then fails |

Both return the values, in the same order:

```cpp
auto [user, items] = co_await weave::when_all(load_user(id), load_items(id));
```

`Task<void>` children on their own return nothing. Mixed with others, each gives an empty `std::monostate`.

Use `try_join` for work that belongs together, such as reading and writing one connection.

`with_cleanup` runs a second step afterwards, even on failure or cancellation:

```cpp
co_await weave::with_cleanup(
  weave::try_join(read_loop(session), write_loop(session)), session.disconnect());
```

Pass a function instead if cleanup shouldn't be prepared up front:
`co_await weave::with_cleanup(serve(pool), [&] { pool.close(); })`.

For a varying number of children, use a scope. It waits for all of them before returning:

```cpp
co_await weave::scope([&](weave::TaskScope &tasks) -> weave::Task<void> {
  for (auto &item : items) {
    co_await weave::unwrap(tasks.spawn(process(item)));
  }
});
```

- If the scope body fails or is cancelled, its children are cancelled. A failing child doesn't cancel the
  others.
- Variables inside the body are destroyed before the children finish. Declare anything they borrow
  outside the scope.
- If a child fails, the scope fails once every child has finished.

## Cancellation

```cpp
weave::CancelSource stop;
auto job = runtime->spawn(operation(), {.cancel = stop.token()});
if (!job) {
  return weave::report_error(job);
}

stop.cancel();
auto result = std::move(*job).get();
```

- A cancelled task fails with `operation_canceled`.
- Tasks you await are cancelled with their parent. Tasks you `spawn` or `detach` are not, unless you pass
  a token.
- `job->cancel()` cancels a single job.
- Cancelling is a request. Weave waits for running I/O to finish before cleaning up.
- It doesn't undo anything. Bytes may already have been sent.
- CPU loops must check for themselves with `co_await weave::cancellation_point()`.

## Timers

```cpp
#include <chrono>
using namespace std::chrono_literals;

co_await weave::sleep_for(250ms);
auto received = co_await weave::timeout(5s, client.read(buffer));
```

- A timeout fails with `timed_out`, after cancelling the operation and waiting for it.
- That wait means a timeout can run late if the operation is slow to stop.
- `sleep_until` and `timeout_at` take a steady-clock time.
- Timers never fire early, and usually fire within a millisecond. Windows before 10 (1803) can be 16 ms late.

To give every read and write its own limit, use a `TimedStream`:

```cpp
weave::TimedStream stream{socket, {.read = 5s, .write = 2s}};
unsigned char header[8];
co_await stream.read_exactly(weave::bytes(header));
co_await stream.write_all(weave::bytes(payload, length));
```

Zero turns a limit off. After a timeout, some data may already have moved, so usually you should close the
connection.

`weave::bytes` views an array or buffer as bytes. For a string literal, that includes the final NUL.

## Stop On Ctrl+C

[`run_main`](#start-a-program) does this for you. With your own Context:

```cpp
#include <weave>

weave::Task<void> stop_on_interrupt(weave::Context &ctx)
{
  co_await weave::wait_for_interrupt();
  ctx.request_stop();
}
```

Start it next to your service with `ctx->detach(stop_on_interrupt(*ctx))`. It catches Ctrl+C and
Ctrl+Break on Windows, and SIGINT and SIGTERM on Linux. Only one task can wait at a time. It doesn't
handle Windows service events.

## Lifetime Rules

Breaking these ends the program or causes undefined behavior:

- **Keep a Context or Runtime alive** until every socket and task using it is gone. They can't be moved.
- **Join tasks before destroying what they use**, such as buffers, streams and arguments.
- **Don't move or destroy a stream** while an operation is running on it.
- **Use a socket where it was opened:** on its own Context, or any worker of the same work-stealing
  Runtime. Two Contexts on one thread are not interchangeable.
- **Call `weave::detach` only from inside a task.** Elsewhere, use the Context's or Runtime's own method.

Other coroutine libraries' awaitables don't pass errors or cancellation along automatically. To use a
Weave Task from another library's coroutine, wrap it in `as_result`.
