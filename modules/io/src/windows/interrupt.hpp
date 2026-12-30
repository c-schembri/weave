#pragma once

#include <windows.h>

namespace weave::detail {

BOOL WINAPI console_interrupt(DWORD event) noexcept;

} // namespace weave::detail
