#pragma once

#include <cstddef>

// Durations and steady_clock, without the calendars, time zones and formatting of <chrono>. In C++20 those make
// <chrono> the most expensive standard header, and every Weave header would pay for it.
// Both standard libraries keep the small part in a header of its own, which <mutex> uses too.
#if defined(_MSC_VER) && __has_include(<__msvc_chrono.hpp>)
#include <__msvc_chrono.hpp>
#elif defined(__GLIBCXX__) && __has_include(<bits/chrono.h>)
#include <bits/chrono.h>
#else
#include <chrono>
#endif
