#pragma once

// Not part of <weave/postgres.hpp>: <filesystem> is slow to compile, and few programs need these functions.
#include <weave/postgres/large_object.hpp>
#include <filesystem>

namespace weave::pg::lo {

/// Import a caller-machine file into a large object, within an explicit transaction; path is call-scoped.
Result<u32> import_file(BlockingConnection &connection, const std::filesystem::path &path, u32 requested = 0);
/// Export an object to a caller-machine file within an explicit transaction, not a server filesystem path.
Result<void> export_file(BlockingConnection &connection, u32 object, const std::filesystem::path &path);

} // namespace weave::pg::lo
