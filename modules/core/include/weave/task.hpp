#pragma once

#include <weave/core/detail/frame_allocator.hpp>
#include <weave/core/detail/invoke.hpp>
#include <weave/core/detail/monostate.hpp>
#include <weave/cancellation.hpp>
#include <array>
#include <coroutine>
#include <cstdlib>
#include <optional>
#include <utility>
#include <concepts>
#include <cstdio>
#include <expected>
#include <source_location>
#include <system_error>
#include <tuple>
#include <type_traits>

namespace weave {

/// Operational failure code; Weave does not throw exceptions to report these failures.
using Error = std::error_code;
/// Synchronous value-or-error result. Check before dereferencing; it is not awaitable.
/// Inside a Task, co_await unwrap(result) takes the value or fails the Task. A Task<T> can also co_return a Result<T>.
template <class T>
using Result = std::expected<T, Error>;
/// Move-only lazy computation yielding T or failing with Error. Awaiting consumes the Task;
/// cooperating parent Tasks propagate failure automatically. Use as_result() for recovery.
/// Reference parameters and coroutine-lambda captures are not owned merely by owning a Task.
template <class T = void>
class Task;

namespace detail {

#if !defined(_MSC_VER)
[[noreturn]]
#if defined(__GNUC__) || defined(__clang__)
[[gnu::cold, gnu::noinline]]
#endif
inline void contract_failed(std::source_location location) noexcept
{
  std::fprintf(stderr, "Weave contract: %s:%u\n", location.file_name(), location.line());
  std::abort();
}

[[noreturn]]
#if defined(__GNUC__) || defined(__clang__)
[[gnu::cold, gnu::noinline]]
#endif
inline void contract_failed(const char *reason, std::source_location location) noexcept
{
  std::fprintf(stderr, "Weave contract: %s (%s:%u)\n", reason, location.file_name(), location.line());
  std::abort();
}
#endif

inline void require(bool condition, std::source_location location = std::source_location::current()) noexcept
{
#if defined(_MSC_VER)
  // Outlining this failure path increases measured MSVC coroutine-frame sizes.
  if (!condition) {
    std::fprintf(stderr, "Weave contract: %s:%u\n", location.file_name(), location.line());
    std::abort();
  }
#else
  if (!condition) {
    contract_failed(location);
  }
#endif
}

// Contracts that application code can break say what went wrong.
inline void require(
  bool condition,
  const char *reason,
  std::source_location location = std::source_location::current()) noexcept
{
#if defined(_MSC_VER)
  if (!condition) {
    std::fprintf(stderr, "Weave contract: %s (%s:%u)\n", reason, location.file_name(), location.line());
    std::abort();
  }
#else
  if (!condition) {
    contract_failed(reason, location);
  }
#endif
}

template <class F>
concept ErrorObserver = std::is_nothrow_move_constructible_v<F> && std::is_nothrow_invocable_v<F &, const Error &> &&
  std::same_as<std::invoke_result_t<F &, const Error &>, void>;

struct Owner;
struct TaskAccess;
enum class State {
  created,
  running,
  succeeded,
  failed
};

// Observe the current promise token synchronously; do not carry the reference across another await.
struct GetCancellationReference {};

struct PromiseBase {
  std::coroutine_handle<> self;
  std::coroutine_handle<> continuation = std::noop_coroutine();
  PromiseBase *failure_parent = nullptr;
  Owner *child = nullptr;
  std::coroutine_handle<> (*completion)(void *) noexcept = nullptr;
  void *completion_state = nullptr;
  Error error;
  State state = State::created;
  CancelToken cancellation;
  bool cancellation_bound = false;
};

inline std::coroutine_handle<> propagate(PromiseBase &origin, Error error) noexcept
{
  auto *current = &origin;
  for (;;) {
    current->error = error;
    current->state = State::failed;

    if (!current->failure_parent) {
      if (current->completion) {
        return current->completion(current->completion_state);
      }

      return current->continuation;
    }

    current = current->failure_parent;
  }
}

// The owner at a recovery boundary reclaims the failed chain inside-out, without
// recursive destructor calls. Detach each child before destroying its parent.
struct Owner {
  PromiseBase *promise = nullptr;

  explicit Owner(PromiseBase *p = nullptr) noexcept : promise(p)
  {
  }

  Owner(Owner &&other) noexcept : promise(std::exchange(other.promise, nullptr))
  {
  }

  Owner(const Owner &) = delete;

  ~Owner()
  {
    reset();
  }

  void reset() noexcept
  {
    auto *current = std::exchange(promise, nullptr);
    if (current) {
      current->failure_parent = nullptr;
    }

    while (current) {
      require(current->state != State::running);
      auto *child = std::exchange(current->child, nullptr);

      if (child && child->promise) {
        auto *next = std::exchange(child->promise, nullptr);
        next->failure_parent = current;
        current = next;
      } else {
        auto *parent = current->failure_parent;
        current->self.destroy();
        current = parent;
      }
    }
  }
};

struct FailureAwaiter {
  // Tagged readiness avoids MSVC/ASan symmetric-transfer error C4737.
  Result<void> result;

  explicit FailureAwaiter(Error error) noexcept : result(std::unexpected(error))
  {
  }

  bool await_ready() const noexcept
  {
    return result.has_value();
  }

  template <class P>
  std::coroutine_handle<> await_suspend(std::coroutine_handle<P> parent) noexcept
  {
    return propagate(parent.promise(), result.error());
  }

  void await_resume() const noexcept
  {
    require(result.has_value());
  }
};

template <class T>
struct UnwrapAwaiter {
  Result<T> result;

  // Keep this constructor: with AddressSanitizer, MSVC can't compile the transfer out of an aggregate awaiter.
  explicit UnwrapAwaiter(Result<T> &&source) noexcept : result(std::move(source))
  {
  }

  bool await_ready() const noexcept
  {
    return result.has_value();
  }

  template <class P>
  std::coroutine_handle<> await_suspend(std::coroutine_handle<P> parent) noexcept
  {
    return propagate(parent.promise(), result.error());
  }

  T await_resume() noexcept
  {
    require(result.has_value());
    if constexpr (!std::is_void_v<T>) {
      return std::move(*result);
    }
  }
};

struct CancellationAwaiter {
  // This ready check cannot outlive its promise; it does not need another token owner.
  const CancelToken &token;

  bool await_ready() const noexcept
  {
    return !token.stop_requested();
  }

  template <class P>
  std::coroutine_handle<> await_suspend(std::coroutine_handle<P> parent) const noexcept
  {
    return propagate(parent.promise(), std::make_error_code(std::errc::operation_canceled));
  }

  void await_resume() const noexcept
  {
  }
};

template <class T, bool Capture>
class TaskAwaiter;

template <class T>
struct Return : PromiseBase {
  std::optional<T> value;

  template <class U>
    requires std::constructible_from<T, U &&>
  void return_value(U &&v) noexcept
  {
    static_assert(std::is_nothrow_constructible_v<T, U &&>);
    value.emplace(std::forward<U>(v));
  }

  void return_value(std::unexpected<Error> e) noexcept
  {
    error = e.error();
    state = State::failed;
  }

  // co_return of a Result<T> takes its value or fails the Task.
  template <class U>
    requires(std::same_as<std::remove_cvref_t<U>, Result<T>> && !std::constructible_from<T, U &&>)
  void return_value(U &&result) noexcept
  {
    if (result) {
      return_value(*std::forward<U>(result));
    } else {
      return_value(std::unexpected<Error>(result.error()));
    }
  }
};

template <>
struct Return<void> : PromiseBase {
  void return_void() noexcept
  {
  }
};

template <class T>
struct Promise : Return<T> {
  static void *operator new(std::size_t size)
  {
    return weave::detail::allocate_frame(size, alignof(Promise));
  }

  static void operator delete(void *memory, std::size_t size) noexcept
  {
    weave::detail::deallocate_frame(memory, size, alignof(Promise));
  }

  Task<T> get_return_object() noexcept;

  std::suspend_always initial_suspend() const noexcept
  {
    return {};
  }

  struct Final {
    bool await_ready() const noexcept
    {
      return false;
    }

    std::coroutine_handle<> await_suspend(std::coroutine_handle<Promise> handle) noexcept
    {
      auto &promise = handle.promise();
      if (promise.state == State::failed) {
        return propagate(promise, promise.error);
      }

      promise.state = State::succeeded;
      if (promise.completion) {
        return promise.completion(promise.completion_state);
      }

      return promise.continuation;
    }

    void await_resume() const noexcept
    {
    }
  };

  Final final_suspend() const noexcept
  {
    return {};
  }

  [[noreturn]] void unhandled_exception() const noexcept
  {
    std::abort();
  }

  template <class U>
  auto await_transform(Task<U> &&task) noexcept;

  auto await_transform(FailureAwaiter failure) noexcept
  {
    return failure;
  }

  auto await_transform(CancellationPoint) noexcept
  {
    return CancellationAwaiter{this->cancellation};
  }

  struct TokenAwaiter {
    const CancelToken &token;

    bool await_ready() const noexcept
    {
      return true;
    }

    void await_suspend(std::coroutine_handle<>) const noexcept
    {
    }

    CancelToken await_resume() const noexcept
    {
      return token;
    }
  };

  auto await_transform(GetCancellation) noexcept
  {
    return TokenAwaiter{this->cancellation};
  }

  struct TokenReferenceAwaiter : TokenAwaiter {
    const CancelToken &await_resume() const noexcept
    {
      return this->token;
    }
  };

  auto await_transform(GetCancellationReference) noexcept
  {
    return TokenReferenceAwaiter{TokenAwaiter{this->cancellation}};
  }

  template <class U>
  auto await_transform(Result<U>) noexcept = delete;

  template <class A>
  A &&await_transform(A &&awaiter) noexcept
  {
    return std::forward<A>(awaiter);
  }
};

} // namespace detail

/// Lazy, move-only T-or-error computation. Consuming awaits propagate errors unless wrapped in as_result().
/// The frame owns value parameters, not referenced data or an originating coroutine-lambda closure.
template <class T>
class [[nodiscard]] Task {
  static_assert(std::is_void_v<T> || (!std::is_reference_v<T> && std::is_nothrow_move_constructible_v<T>));
  detail::Owner owner_;
  friend struct detail::Promise<T>;
  friend struct detail::TaskAccess;
  template <class U, bool Capture>
  friend class detail::TaskAwaiter;

  explicit Task(detail::PromiseBase *promise) noexcept : owner_(promise)
  {
  }

  detail::Owner release() && noexcept
  {
    return std::move(owner_);
  }

public:
  /// Success type, void for a computation without a value.
  using value_type = T;
  /// Compiler coroutine protocol; not a public scheduling or manual-resumption interface.
  using promise_type = detail::Promise<T>;
  Task(Task &&) noexcept = default;
  Task(const Task &) = delete;
  Task &operator=(const Task &) = delete;

  /// Consume the unstarted Task and own a noexcept failure observer without changing its outcome.
  /// Captured references remain caller-owned; the observer runs on the executing thread after child cleanup.
  template <detail::ErrorObserver F>
  Task on_error(F observer) && noexcept;
};

namespace detail {

template <class T, bool Capture>
class TaskAwaiter {
  Owner owner_;
  PromiseBase *parent_ = nullptr;

  void detach() noexcept
  {
    if (parent_) {
      if (parent_->child == &owner_) {
        parent_->child = nullptr;
      }

      parent_ = nullptr;
    }
  }

public:
  explicit TaskAwaiter(Task<T> &&task) noexcept : owner_(std::move(task).release())
  {
  }

  TaskAwaiter(TaskAwaiter &&other) noexcept : owner_(std::move(other.owner_))
  {
    require(!other.parent_);
  }

  ~TaskAwaiter()
  {
    detach();
  }

  bool await_ready() const noexcept
  {
    return false;
  }

  template <class P>
  std::coroutine_handle<> await_suspend(std::coroutine_handle<P> parent) noexcept
  {
    require(owner_.promise != nullptr);
    auto &promise = *owner_.promise;
    require(promise.state == State::created);

    promise.state = State::running;
    promise.continuation = parent;

    if constexpr (std::derived_from<P, PromiseBase>) {
      parent_ = &parent.promise();
      if (!promise.cancellation_bound) {
        promise.cancellation = parent_->cancellation;
      }

      // Operand evaluation may defer one await_resume until another operand
      // has been awaited. Only an unfinished child would make that unsafe.
      auto *child = parent_->child;
      auto child_running = child && child->promise && child->promise->state == State::running;
      require(!child_running);

      parent_->child = &owner_;
      if constexpr (!Capture) {
        promise.failure_parent = parent_;
      }
    } else {
      static_assert(Capture, "Use as_result() at a non-Task boundary");
    }

    if (promise.cancellation.stop_requested()) {
      return propagate(promise, std::make_error_code(std::errc::operation_canceled));
    }
    return promise.self;
  }

  auto await_resume() noexcept -> std::conditional_t<Capture, Result<T>, T>
  {
    detach();
    auto &promise = static_cast<Promise<T> &>(*owner_.promise);

    if constexpr (Capture) {
      auto result = [&]() -> Result<T> {
        if (promise.state == State::failed) {
          return std::unexpected(promise.error);
        }

        require(promise.state == State::succeeded);
        if constexpr (std::is_void_v<T>) {
          return {};
        } else {
          return std::move(*promise.value);
        }
      }();

      owner_.reset();
      return result;
    } else {
      require(promise.state == State::succeeded);
      if constexpr (std::is_void_v<T>) {
        owner_.reset();
      } else {
        T result = std::move(*promise.value);
        owner_.reset();
        return result;
      }
    }
  }
};

template <class T>
Task<T> Promise<T>::get_return_object() noexcept
{
  this->self = std::coroutine_handle<Promise>::from_promise(*this);
  return Task<T>{this};
}

template <class T>
template <class U>
auto Promise<T>::await_transform(Task<U> &&task) noexcept
{
  return TaskAwaiter<U, false>{std::move(task)};
}

// Roots can fail at an ordinary await, so handle.done() is not a completion test.
struct TaskAccess {
  template <class T>
  static void bind(Task<T> &task, CancelToken token) noexcept
  {
    auto *promise = task.owner_.promise;
    require(promise && promise->state == State::created);
    promise->cancellation = std::move(token);
    promise->cancellation_bound = true;
  }

  template <class T>
  static void inherit(Task<T> &task, CancelToken token) noexcept
  {
    if (!task.owner_.promise->cancellation_bound) {
      task.owner_.promise->cancellation = std::move(token);
    }
  }

  template <class T>
  static void start(
    Task<T> &task,
    void *state = nullptr,
    std::coroutine_handle<> (*completed)(void *) noexcept = nullptr) noexcept
  {
    auto *promise = task.owner_.promise;
    require(promise && promise->state == State::created);

    promise->state = State::running;
    promise->completion = completed;
    promise->completion_state = state;
    if (promise->cancellation.stop_requested()) {
      propagate(*promise, std::make_error_code(std::errc::operation_canceled)).resume();
    } else {
      promise->self.resume();
    }
  }

  template <class T>
  static bool done(const Task<T> &task) noexcept
  {
    require(task.owner_.promise != nullptr);
    const auto state = task.owner_.promise->state;
    return state == State::succeeded || state == State::failed;
  }

  template <class T>
  static bool failed(const Task<T> &task) noexcept
  {
    require(done(task));
    return task.owner_.promise->state == State::failed;
  }

  template <class T>
  static Result<T> take(Task<T> &task) noexcept
  {
    require(done(task));
    auto &promise = static_cast<Promise<T> &>(*task.owner_.promise);

    auto result = [&]() -> Result<T> {
      if (promise.state == State::failed) {
        return std::unexpected(promise.error);
      }

      if constexpr (std::is_void_v<T>) {
        return {};
      } else {
        return std::move(*promise.value);
      }
    }();

    task.owner_.reset();
    return result;
  }
};

} // namespace detail

/// co_await to fail the enclosing Task without exceptions; subsequent body statements are skipped.
/// This routes failure, rather than performing I/O or adapting a synchronous Result.
inline auto fail(Error error) noexcept
{
  return detail::FailureAwaiter{error};
}

/// Fail the enclosing Task with a standard error condition; use as co_await fail(condition).
inline auto fail(std::errc error) noexcept
{
  return fail(std::make_error_code(error));
}

/// co_await to take the value of a synchronous Result, or fail the enclosing Task with its error.
/// Use it for calls that return Result, such as row["id"].as<int>(). It never suspends on success and
/// performs no asynchronous work. Moves rvalue results; pass std::move(result) to avoid copying an lvalue.
template <class T>
[[nodiscard]] auto unwrap(Result<T> result) noexcept
{
  return detail::UnwrapAwaiter<T>(std::move(result));
}

/// Consume and await a Task, returning Result<T> for recovery instead of propagating failure.
/// Still drains the child; does not turn a synchronous Result into an asynchronous operation.
template <class T>
auto as_result(Task<T> task) noexcept
{
  return detail::TaskAwaiter<T, true>{std::move(task)};
}

namespace detail {

template <class T, ErrorObserver F>
Task<T> observe_error(Task<T> task, F observer)
{
  auto result = co_await as_result(std::move(task));
  if (!result) {
    detail::invoke(observer, std::as_const(result).error());
  }

  if (!result) {
    co_await fail(result.error());
  }

  if constexpr (!std::is_void_v<T>) {
    co_return std::move(*result);
  }
}

// Void children contribute no value; mixed joins mark their position with an empty std::monostate.
template <class T>
using JoinValue = std::conditional_t<std::is_void_v<T>, std::monostate, T>;

// Values of a finished join, for auto [a, b] = co_await when_all(...).
// Plain structs rather than std::tuple: GCC 15 leaks the first of two tuple bindings in one coroutine
// when the second one suspends, and handles struct bindings correctly.
template <class... T>
struct Joined {
  static_assert(sizeof...(T) == 0, "A join returns at most eight values; nest joins or use a TaskScope");
};

template <class A>
struct Joined<A> {
  A first;
};

template <class A, class B>
struct Joined<A, B> {
  A first;
  B second;
};

template <class A, class B, class C>
struct Joined<A, B, C> {
  A first;
  B second;
  C third;
};

template <class A, class B, class C, class D>
struct Joined<A, B, C, D> {
  A first;
  B second;
  C third;
  D fourth;
};

template <class A, class B, class C, class D, class E>
struct Joined<A, B, C, D, E> {
  A first;
  B second;
  C third;
  D fourth;
  E fifth;
};

template <class A, class B, class C, class D, class E, class F>
struct Joined<A, B, C, D, E, F> {
  A first;
  B second;
  C third;
  D fourth;
  E fifth;
  F sixth;
};

template <class A, class B, class C, class D, class E, class F, class G>
struct Joined<A, B, C, D, E, F, G> {
  A first;
  B second;
  C third;
  D fourth;
  E fifth;
  F sixth;
  G seventh;
};

template <class A, class B, class C, class D, class E, class F, class G, class H>
struct Joined<A, B, C, D, E, F, G, H> {
  A first;
  B second;
  C third;
  D fourth;
  E fifth;
  F sixth;
  G seventh;
  H eighth;
};

template <class... T>
using JoinResult = std::conditional_t<(std::is_void_v<T> && ...), void, Joined<JoinValue<T>...>>;

template <class T>
JoinValue<T> join_value(Result<T> &result) noexcept
{
  if constexpr (std::is_void_v<T>) {
    return {};
  } else {
    return std::move(*result);
  }
}

template <class... T>
struct AllAwaiter {
  std::tuple<Task<T>...> operations;
  std::size_t remaining = sizeof...(T);
  std::coroutine_handle<> continuation{};
  bool armed = false;

  bool await_ready() const noexcept
  {
    return sizeof...(T) == 0;
  }

  static std::coroutine_handle<> complete(void *state) noexcept
  {
    auto &self = *static_cast<AllAwaiter *>(state);
    --self.remaining;
    return self.remaining == 0 && self.armed ? self.continuation : std::noop_coroutine();
  }

  template <class P>
  bool await_suspend(std::coroutine_handle<P> caller) noexcept
  {
    continuation = caller;
    auto start = [&](auto &operation) {
      TaskAccess::inherit(operation, caller.promise().cancellation);
      TaskAccess::start(operation, this, complete);
    };
    std::apply(
      [&](auto &...operation) {
        (start(operation), ...);
      },
      operations);

    armed = true;
    return remaining != 0;
  }

  Result<JoinResult<T...>> await_resume() noexcept
  {
    Result<void> status;
    auto take = [&](auto &operation) {
      auto child = TaskAccess::take(operation);
      if (status && !child) {
        status = std::unexpected(child.error());
      }
      return child;
    };

    if constexpr (std::is_void_v<JoinResult<T...>>) {
      std::apply(
        [&](auto &...operation) {
          (static_cast<void>(take(operation)), ...);
        },
        operations);
      return status;
    } else {
      // Braced initialization drains children in argument order.
      auto children = std::apply(
        [&](auto &...operation) {
          return std::tuple<Result<T>...>{take(operation)...};
        },
        operations);
      if (!status) {
        return std::unexpected(status.error());
      }
      return std::apply(
        [](auto &...child) {
          return JoinResult<T...>{join_value(child)...};
        },
        children);
    }
  }
};

} // namespace detail

template <class T>
template <detail::ErrorObserver F>
Task<T> Task<T>::on_error(F observer) && noexcept
{
  detail::require(owner_.promise && owner_.promise->state == detail::State::created);
  // This entry point is not a coroutine: the adapter must not borrow a temporary Task's this pointer.
  return detail::observe_error(std::move(*this), std::move(observer));
}

/// Start every child and wait for all of them, then propagate the first failure in argument order.
/// Values arrive in order, up to eight: auto [user, items] = co_await when_all(load_user(), load_items()).
/// Joining only Task<void> yields nothing; a Task<void> among value tasks yields std::monostate.
/// Failure does not cancel siblings. Children inherit cancellation and form one serialized coroutine graph,
/// not independently scheduled roots; keep borrowed resources alive until the entire join completes.
template <class... T>
Task<detail::JoinResult<T...>> when_all(Task<T>... operations)
{
  auto result = co_await detail::AllAwaiter<T...>{{std::move(operations)...}};
  if (!result) {
    co_await fail(result.error());
  }
  if constexpr (!std::is_void_v<detail::JoinResult<T...>>) {
    co_return std::move(*result);
  }
}

/// Like when_all(), but the first observed failure cancels the siblings and is the one reported.
/// Drains all children before returning. A cancelled, not-yet-started child skips its body.
/// Parent cancellation is forwarded. Keep all borrowed resources alive through the join.
template <class... T>
  requires(sizeof...(T) > 0)
Task<detail::JoinResult<T...>> try_join(Task<T>... operations)
{
  CancelSource siblings;
  auto parent = co_await detail::GetCancellation{};
  detail::CancelLink link(parent.native_token(), detail::ForwardCancel{siblings});
  std::optional<Error> first;

  auto watch = [&](auto task) {
    auto child = std::move(task).on_error([&](Error error) noexcept {
      if (!first) {
        first = error;
        siblings.cancel();
      }
    });
    detail::TaskAccess::bind(child, siblings.token());
    return child;
  };

  auto result = co_await detail::AllAwaiter<T...>{{watch(std::move(operations))...}};
  if (first) {
    co_await fail(*first);
  }
  if (!result) {
    co_await fail(result.error());
  }
  if constexpr (!std::is_void_v<detail::JoinResult<T...>>) {
    co_return std::move(*result);
  }
}

/// Once started, await body and then run cleanup without inheriting cancellation. Body failure takes
/// precedence; otherwise cleanup failure propagates. An unstarted wrapper performs no cleanup.
/// Own both Tasks; resources borrowed by cleanup must live outside body and survive the entire operation.
template <class T>
Task<T> with_cleanup(Task<T> body, Task<void> cleanup)
{
  auto result = co_await as_result(std::move(body));
  detail::TaskAccess::bind(cleanup, {});
  auto cleaned = co_await as_result(std::move(cleanup));
  if (!result) {
    co_await fail(result.error());
  }
  if (!cleaned) {
    co_await fail(cleaned.error());
  }
  if constexpr (!std::is_void_v<T>) {
    co_return std::move(*result);
  }
}

namespace detail {

template <class F>
Task<void> invoke_cleanup(F cleanup)
{
  using Return = std::invoke_result_t<F &>;
  if constexpr (std::same_as<Return, Task<void>>) {
    co_await detail::invoke(cleanup);
  } else if constexpr (std::same_as<Return, Result<void>>) {
    auto result = detail::invoke(cleanup);
    if (!result) {
      co_await fail(result.error());
    }
  } else {
    static_assert(std::same_as<Return, void>, "Cleanup must return void, Result<void> or Task<void>");
    detail::invoke(cleanup);
  }
  co_return;
}

} // namespace detail

/// Defer invoking cleanup until the body drains. The owned callable may return void, Result<void>
/// or Task<void>; references it captures must remain valid through cleanup. Same error precedence
/// and cancellation shielding as the two-Task overload.
template <class T, class F>
  requires std::invocable<F &>
Task<T> with_cleanup(Task<T> body, F cleanup)
{
  return with_cleanup(std::move(body), detail::invoke_cleanup(std::move(cleanup)));
}

} // namespace weave
