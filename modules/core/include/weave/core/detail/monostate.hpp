#pragma once

#include <utility>

// std::monostate without the rest of <variant>. Both standard libraries now keep it apart, as C++26 asks.
#if defined(_MSVC_STL_UPDATE) && _MSVC_STL_UPDATE >= 202503L
// <utility> already has it.
#elif defined(__GLIBCXX__) && __has_include(<bits/monostate.h>)
#include <bits/monostate.h>
#else
#include <variant>
#endif
