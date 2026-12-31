#pragma once

#include <weave/core/detail/invoke.hpp>
#include <weave/task.hpp>
#include <concepts>
#include <cstddef>
#include <memory>
#include <new>

// Owning callables for Weave's public callback types. They stand in for std::move_only_function and std::function,
// because including <functional> costs every user more than this header does.
namespace weave::detail {

// Everything that does not depend on the signature, so it is compiled once per file.
class FunctionStorage {
protected:
  enum class Action {
    move,
    copy,
    destroy
  };

  static constexpr std::size_t capacity = 4 * sizeof(void *);
  using Manager = void (*)(Action action, void *target, void *source);
  using Erased = void (*)();

  alignas(void *) std::byte storage_[capacity];
  Manager manage_ = nullptr;
  Erased invoke_ = nullptr;

  // Larger callables, and those whose move could fail, live on the heap.
  template <class F>
  static constexpr bool stored_inline = sizeof(F) <= capacity && alignof(F) <= alignof(void *) &&
    std::is_nothrow_move_constructible_v<F>;

  template <class F>
  static F &target(void *storage) noexcept
  {
    if constexpr (stored_inline<F>) {
      return *std::launder(static_cast<F *>(storage));
    } else {
      return **std::launder(static_cast<F **>(storage));
    }
  }

  template <class F, class Source>
  static void construct(void *storage, Source &&source)
  {
    if constexpr (stored_inline<F>) {
      ::new (storage) F(std::forward<Source>(source));
    } else {
      auto *owned = new (std::nothrow) F(std::forward<Source>(source));
      require(owned != nullptr);
      ::new (storage) F *(owned);
    }
  }

  template <class F, bool Copyable>
  static void manage(Action action, void *destination, void *source)
  {
    if (action == Action::destroy) {
      if constexpr (stored_inline<F>) {
        std::destroy_at(&target<F>(destination));
      } else {
        delete &target<F>(destination);
      }
    } else if (action == Action::move) {
      if constexpr (stored_inline<F>) {
        auto &moved = target<F>(source);
        ::new (destination) F(std::move(moved));
        std::destroy_at(&moved);
      } else {
        ::new (destination) F *(&target<F>(source));
      }
    } else if constexpr (Copyable) {
      construct<F>(destination, std::as_const(target<F>(source)));
    }
  }

  FunctionStorage() noexcept
  {
  }

  void take(FunctionStorage &other) noexcept
  {
    if (other.manage_) {
      other.manage_(Action::move, storage_, other.storage_);
      manage_ = std::exchange(other.manage_, nullptr);
      invoke_ = std::exchange(other.invoke_, nullptr);
    }
  }

  void copy(const FunctionStorage &other)
  {
    if (other.manage_) {
      other.manage_(Action::copy, storage_, const_cast<std::byte *>(other.storage_));
      manage_ = other.manage_;
      invoke_ = other.invoke_;
    }
  }

  void reset() noexcept
  {
    if (auto manage = std::exchange(manage_, nullptr)) {
      invoke_ = nullptr;
      manage(Action::destroy, storage_, nullptr);
    }
  }

  ~FunctionStorage()
  {
    reset();
  }

public:
  explicit operator bool() const noexcept
  {
    return manage_ != nullptr;
  }

  friend bool operator==(const FunctionStorage &function, std::nullptr_t) noexcept
  {
    return !function;
  }
};

template <bool Copyable>
class FunctionOwner : public FunctionStorage {
protected:
  FunctionOwner() noexcept = default;

  FunctionOwner(FunctionOwner &&other) noexcept
  {
    take(other);
  }

  FunctionOwner(const FunctionOwner &) = delete;

  FunctionOwner &operator=(FunctionOwner &&other) noexcept
  {
    if (this != &other) {
      reset();
      take(other);
    }
    return *this;
  }

  ~FunctionOwner() = default;
};

template <>
class FunctionOwner<true> : public FunctionStorage {
protected:
  FunctionOwner() noexcept = default;

  FunctionOwner(FunctionOwner &&other) noexcept
  {
    take(other);
  }

  FunctionOwner(const FunctionOwner &other) : FunctionStorage()
  {
    copy(other);
  }

  FunctionOwner &operator=(FunctionOwner &&other) noexcept
  {
    if (this != &other) {
      reset();
      take(other);
    }
    return *this;
  }

  FunctionOwner &operator=(const FunctionOwner &other)
  {
    return *this = FunctionOwner{other};
  }

  ~FunctionOwner() = default;
};

// Const says whether the callable is invoked as const, like the qualifier of std::move_only_function's signature.
template <bool Copyable, bool Const, bool Noexcept, class R, class... Args>
class Function : public FunctionOwner<Copyable> {
  template <class F>
  using Callable = std::conditional_t<Const, const F, F>;

  template <class F>
  static constexpr bool accepts = Noexcept ? std::is_nothrow_invocable_r_v<R, Callable<F> &, Args...>
                                           : std::is_invocable_r_v<R, Callable<F> &, Args...>;

  // Pointers, and wrappers such as std::function that can be made from nullptr. A function itself is never null.
  template <class F>
  static constexpr bool nullable = !std::is_function_v<std::remove_reference_t<F>> &&
    (std::is_pointer_v<std::decay_t<F>> || std::is_member_pointer_v<std::decay_t<F>> ||
      (std::is_class_v<std::decay_t<F>> && std::is_constructible_v<std::decay_t<F>, std::nullptr_t> &&
        requires(const std::decay_t<F> &callable) { callable == nullptr; }));

  using Invoker = R (*)(void *, Args &&...) noexcept(Noexcept);

  template <class F>
  static R call(void *storage, Args &&...args) noexcept(Noexcept)
  {
    Callable<F> &callable = FunctionStorage::template target<F>(storage);
    if constexpr (std::is_void_v<R>) {
      detail::invoke(callable, std::forward<Args>(args)...);
    } else {
      return detail::invoke(callable, std::forward<Args>(args)...);
    }
  }

  R run(const std::byte *storage, Args &&...args) const noexcept(Noexcept)
  {
    require(this->invoke_ != nullptr, "an empty callback was called");
    return reinterpret_cast<Invoker>(this->invoke_)(const_cast<std::byte *>(storage), std::forward<Args>(args)...);
  }

public:
  Function() noexcept = default;

  Function(std::nullptr_t) noexcept
  {
  }

  /// Own a copy of the callable, or take a moved one. Null pointers and empty wrappers make an empty function.
  template <class F>
    requires(!std::same_as<std::remove_cvref_t<F>, Function> && accepts<std::decay_t<F>>)
  Function(F &&callable)
  {
    using Target = std::decay_t<F>;
    static_assert(!Copyable || std::is_copy_constructible_v<Target>, "This callback must be copyable");
    if constexpr (nullable<F>) {
      if (callable == nullptr) {
        return;
      }
    }
    FunctionStorage::template construct<Target>(this->storage_, std::forward<F>(callable));
    this->manage_ = FunctionStorage::template manage<Target, Copyable>;
    this->invoke_ = reinterpret_cast<FunctionStorage::Erased>(static_cast<Invoker>(call<Target>));
  }

  Function(Function &&) noexcept = default;
  Function(const Function &) = default;
  Function &operator=(Function &&) noexcept = default;
  Function &operator=(const Function &) = default;
  ~Function() = default;

  /// Call the owned callable. Calling an empty function violates the contract.
  R operator()(Args... args) noexcept(Noexcept)
    requires(!Const && !Copyable)
  {
    return run(this->storage_, std::forward<Args>(args)...);
  }

  R operator()(Args... args) const noexcept(Noexcept)
    requires(Const || Copyable)
  {
    return run(this->storage_, std::forward<Args>(args)...);
  }
};

template <class Signature>
struct MoveFunctionType;

template <class R, class... Args>
struct MoveFunctionType<R(Args...)> {
  using Type = Function<false, false, false, R, Args...>;
};

template <class R, class... Args>
struct MoveFunctionType<R(Args...) noexcept> {
  using Type = Function<false, false, true, R, Args...>;
};

template <class R, class... Args>
struct MoveFunctionType<R(Args...) const noexcept> {
  using Type = Function<false, true, true, R, Args...>;
};

template <class Signature>
struct CopyFunctionType;

template <class R, class... Args>
struct CopyFunctionType<R(Args...)> {
  using Type = Function<true, false, false, R, Args...>;
};

// Like std::move_only_function: owns any callable, including one that cannot be copied.
template <class Signature>
using MoveFunction = typename MoveFunctionType<Signature>::Type;

// Like std::function: owns a copyable callable and can be copied and called through const.
template <class Signature>
using CopyFunction = typename CopyFunctionType<Signature>::Type;

} // namespace weave::detail
