#include <weave/scope.hpp>

namespace weave {

void TaskScope::finished(void *state, Result<void> result) noexcept
{
  auto &scope = *static_cast<TaskScope *>(state);
  detail::Posted *waiting = nullptr;
  {
    std::lock_guard lock(scope.mutex_);
    detail::require(scope.active_ != 0);
    if (!scope.error_ && !result) {
      scope.error_.emplace(result.error());
    }
    if (--scope.active_ == 0) {
      waiting = std::exchange(scope.waiting_, nullptr);
    }
  }
  if (waiting) {
    detail::post(*waiting->target, *waiting);
  }
}

struct TaskScope::Drain {
  TaskScope &scope;
  detail::Posted event{};

  bool await_ready() const noexcept
  {
    return false;
  }

  bool await_suspend(std::coroutine_handle<> continuation) noexcept
  {
    detail::require(detail::current_context != nullptr, "a TaskScope needs a running Context");
    event.target = detail::current_context;
    event.executor = detail::current_executor;
    event.state = continuation.address();
    event.invoke = [](void *address) noexcept {
      std::coroutine_handle<>::from_address(address).resume();
    };

    std::lock_guard lock(scope.mutex_);
    scope.closing_ = true;
    detail::require(scope.waiting_ == nullptr);
    if (scope.active_ == 0) {
      return false;
    }
    scope.waiting_ = &event;
    return true;
  }

  Result<void> await_resume() noexcept
  {
    std::lock_guard lock(scope.mutex_);
    detail::require(scope.active_ == 0);
    if (scope.error_) {
      return std::unexpected(*scope.error_);
    }
    return {};
  }
};

Task<void> TaskScope::drain(TaskScope &scope)
{
  auto result = co_await Drain{scope};
  if (!result) {
    co_await fail(result.error());
  }
}

Task<void> TaskScope::join()
{
  auto task = drain(*this);
  detail::TaskAccess::bind(task, {});
  return task;
}

} // namespace weave
