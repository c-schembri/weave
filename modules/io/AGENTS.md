# Execution And I/O Rules

For Core, IO, Runtime, TCP, UDP, Local and Sync. Read the [general rules](../../AGENTS.md) first.

## Running Tasks

- `Context::run(task)` runs the calling thread's loop until that task finishes, and returns `Result<T>`.
  `Context::run()` serves submissions until `request_stop()`, then drains.
- `Runtime::run(task_or_factory)` runs the root on workers and blocks the caller. Never call it from a running
  Context; await a spawn handle instead.
- Neither `run` joins independent tasks. Join their handles before borrowed data dies, or let each task own its
  data.
- A Runtime isn't needed for concurrency. It coordinates Contexts and worker threads.
- `run_main(task)` only combines Context, `wait_for_interrupt` and `report_error`. Add no policy those can't
  express. An interrupt that cancels the root returns 0, and cleanup always drains.
- `run_main(task, {.workers = N})` lives in Runtime, not IO. It always steals work, because one root on a
  worker-affine Runtime uses only one worker.
- Create with `Context::create(options)` and `Runtime::create(options)`. No unchecked construction and no
  separate `status()`. A failed start stops and joins its workers before returning the error.
- Contexts, Runtimes and their Results can't move, because sockets and tasks borrow their addresses. Keep them
  alive until borrowers are gone and work has drained.
- `shutdown()` and destruction cancel and drain. Never free or silently destroy an active frame. Examples don't
  need to call `shutdown()`.

## Submitting Work

- `spawn` returns a JoinHandle. `detach` is for work nobody joins; it returns void and is never awaited. Both
  own the task.
- Never implement detach by dropping a temporary join handle: a fast result could be destroyed on the wrong
  thread.
- `detach` takes an optional noexcept error handler, for rejected submissions and failed tasks. Without one,
  errors are deliberately dropped.
  - Rejection calls it on the submitting thread, outside admission locks.
  - Failure calls it on the execution thread, after the frame is cleaned up.
- Use `Task::on_error` to observe a failure without changing the result.
- `weave::detach` inside a task inherits its scope: local for a standalone Context or worker-affine runtime,
  stealable for a work-stealing one. Outside a running scope it is a fatal contract violation.
- Submission takes an owning Task, or a factory returning one. Prefer the `Context &` form of a factory when
  both are callable. Tasks are built on the caller; factories build theirs on the executor.
- Keep a factory's closure alive until its task completes. A Task never owns the closure of the coroutine lambda
  that made it. Prefer named coroutines for simple owned work.
- Rejection destroys unstarted tasks on the caller.
- `spawn`, `detach` and `request_stop` are thread-safe, so external runtimes can drive a Context through public
  APIs. Share the spawn and JoinHandle code in IO; don't copy it into Runtime.
- IO and TCP never depend on Runtime. Keep the submission hook generic, and never silently pin stealable
  children.

## Joining

- `when_all` and `try_join` return a plain struct in argument order, void when every child is void, and
  `std::monostate` for void among values. Never return `std::tuple` or `std::pair` from an awaited public API:
  GCC 15 leaks repeated tuple bindings.

## Where I/O May Run

- Contextless `tcp::listen` and `connect` find the active Context when they run, not when they're built. Running
  without one is a fatal contract violation. Keep the overloads that take a Context.
- A socket keeps its original Context when its task moves. Don't look it up again on read, write or accept.
- Check that a Task may run here before any native setup, even for empty buffers or immediate results. Its
  Context must be running on this thread, or the scheduler must route within one work-stealing domain. A
  matching thread ID isn't enough: unrelated Contexts on one thread must fail, not hang.
- Context tasks stay on their thread. I/O across Contexts needs the Runtime's routing hook.
- Synchronous listener setup and socket cleanup work outside a running scope.
- Borrowed endpoint strings must survive setup.

## Native Completions

- Buffers and OVERLAPPED records stay alive until completion, including after cancellation.
- **Linux:** touch SQ and CQ only on the Context's owner, and route migrated submissions through its queue. Keep
  a cancelled operation until both its own and its cancellation CQE arrive. Shared I/O layout is unsupported.
- **Windows:** keep the sharded IOCP default until evidence justifies shared IOCP. A shared port belongs to the
  runtime, not a worker. Completions keep their original Context for accounting and lifetime.
- I/O layout and scheduling are independent. Never run an affine continuation on whichever thread collected it.
- APC wakes only interrupt a wait. They never resume user code.
- No polling timeouts, helper threads or per-operation `shared_ptr`.
- Shared IOCP and drained native Linux completions may run an idle movable root directly on a collector in the
  same runtime:
  - Pinned roots stay on their worker, and each root stays serialized.
  - Existing batch and fairness budgets apply. Submission and frame cleanup are deferred.
  - Clear the collector's idle flag before running the root.
  - Sharded IOCP, Linux command-only and immediate completions stay queued.
- A batch steal publishes its remaining work before waking a thief. Never hold two worker queue locks, or skip a
  busy queue lock before parking.
- Drain dispatch guards and shared-collector accounting before destroying any worker Context.

## Cancellation, Scopes And Timers

- Cancellation is cooperative. Direct children inherit the token. Independent work needs
  `SpawnOptions.cancel` or a TaskScope. Dropping a JoinHandle doesn't cancel.
- `JoinHandle::cancel` requests and doesn't wait. Report cancellation as `operation_canceled`, and drain native
  work before cleanup. Use standard stop-token synchronization, never forced destruction.
- Scope and timeout cleanup is shielded from the parent's cancellation. Keep a failed body and its closure until
  children drain. A scope doesn't extend a body's locals past a successful `co_return`, so don't claim it does.
- Timers live in IO, use the steady clock and wait for the nearest deadline. No timer threads or polling.
- On Windows, near deadlines post to the port through a high-resolution timer. Far ones only shorten the wait, so
  a cancelled timeout costs nothing extra.
- A timeout cancels and drains the loser. It is not a hard limit on CPU work or foreign awaiters.

## Addresses, TCP And Local Sockets

- Addresses, endpoints and DNS belong to IO. Numeric input skips DNS. IPv6 listeners are v6-only unless
  dual-stack is requested.
- Resolver callbacks go through the Context, keep the query and results until completion, and synchronize with
  cancellation before freeing storage. Test races through a private per-query hook, not a global override.
- `serve` takes `(where, handler, options, on_error)` in every module. Keep that order.
- `tcp::serve` is built on TaskScope. Handlers own their TcpStream and return `Task<void>`. The optional noexcept
  observer isolates handler errors. Accept or submission failure and cancellation drain all clients before
  returning. Keep the shared handler alive until then, keep the submission policy, and never use detached work.
- `tcp::on_data` keeps one reusable buffer per client and awaits each callback before reusing it. EOF doesn't
  call it. No read-ahead, implied framing or detached work. Reject calling a temporary adapter directly.
- Local streams share IO's private socket awaiters and TCP's contracts. Own paths and abstract names through
  setup. Never delete an existing file to make bind work.
- Linux peer credentials come from `SO_PEERCRED`. Report unsupported security features; never invent IDs. Windows
  abstract sockets are unsupported, with no blocking fallback or helper threads.

## Sync

- Waiters live in coroutine frames. Register cancellation before publishing a waiter, settle grants, delivery,
  close and cancel under the primitive's lock, and resume through the captured executor.
- Disarm callbacks outside the lock before freeing them.
- Close wakes waiters but doesn't join them. A primitive must outlive its waiters and owned permits.
