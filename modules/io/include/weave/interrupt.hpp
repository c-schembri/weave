#pragma once

#include <weave/task.hpp>

namespace weave {

/// Await one process interrupt on the active Context (Windows console Ctrl+C/Ctrl+Break;
/// Linux SIGINT/SIGTERM). A second concurrent wait fails with device_or_resource_busy.
/// Installs handlers only while executing and restores them on completion or cancellation.
/// Do not change handlers concurrently; signals before registration or after cleanup are not caught.
/// Cancellation drains the wait with operation_canceled; success does not stop the Context.
[[nodiscard]] Task<void> wait_for_interrupt();

} // namespace weave
