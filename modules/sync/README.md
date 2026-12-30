# Channels And Semaphores

Pass values between tasks, or limit how many run at once. Waiting suspends the task, not the thread.

Include `<weave/sync.hpp>` and link `weave::sync`. Both work within one Context, between Contexts and
across a Runtime.

## Channels

```cpp
weave::Channel<Message> messages(64);

co_await messages.send(std::move(message));
auto received = co_await messages.receive();
if (!received) {
  co_return; // Closed and empty.
}
```

- `send` waits while the channel is full. `receive` waits while it is empty.
- Values can be move-only, but moving them must not throw.
- `try_send` and `try_receive` don't wait. They fail with `resource_unavailable_try_again` instead, and a
  failed `try_send` leaves your value alone.

`close()` stops new sends. Receivers get what is left, then `nullopt`.

## Semaphores

```cpp
weave::Semaphore limit(32);

auto permit = co_await limit.acquire();
co_await process_request();
// The permit is returned when it goes out of scope.
```

- Tasks get permits in the order they asked.
- `permit.release()` gives one back early.
- `try_acquire` doesn't wait.
- `close()` stops new permits but doesn't take back existing ones.

## Lifetime And Cancellation

- A channel or semaphore must outlive every task using it. `close()` wakes those tasks but doesn't wait
  for them, so join them before destroying it. Getting this wrong ends the program.
- After `close()`, waiting senders and `acquire` calls fail with `SyncError::closed`.
- A cancelled wait fails with `operation_canceled`. If a value or permit had already been handed over,
  you get it instead.

See the [pipeline example](examples/pipeline.cpp) and [task lifetimes](../io/README.md).
