#pragma once

#include <cstddef>

// Declares std::formatter so that Weave types can support std::format without every user paying to compile <format>.
// Both standard libraries have a small header for this, which <vector> uses too. Specializations must stay templates:
// their std::formatter base is only complete once the user includes <format>.
#if defined(_MSC_VER) && __has_include(<__msvc_formatter.hpp>)
#include <__msvc_formatter.hpp>
#elif defined(__GLIBCXX__) && __has_include(<bits/formatfwd.h>)
#include <bits/formatfwd.h>
#else
#include <format>
#endif
