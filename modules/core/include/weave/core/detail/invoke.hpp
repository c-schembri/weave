#pragma once

#include <type_traits>
#include <utility>

// std::invoke without the rest of <functional>, which brings in hash tables and memory resources.
#if defined(_MSC_VER)
// <type_traits> already has it.
#elif defined(__GLIBCXX__) && __has_include(<bits/invoke.h>)
#include <bits/invoke.h>
#define WEAVE_DETAIL_BITS_INVOKE 1
#else
#include <functional>
#endif

namespace weave::detail {

template <class F, class... Args>
  requires std::is_invocable_v<F, Args...>
constexpr auto invoke(F &&callable, Args &&...args) noexcept(std::is_nothrow_invocable_v<F, Args...>)
  -> std::invoke_result_t<F, Args...>
{
#if defined(WEAVE_DETAIL_BITS_INVOKE)
  return std::__invoke(std::forward<F>(callable), std::forward<Args>(args)...);
#else
  return std::invoke(std::forward<F>(callable), std::forward<Args>(args)...);
#endif
}

} // namespace weave::detail

#undef WEAVE_DETAIL_BITS_INVOKE
