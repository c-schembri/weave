#include "client.hpp"
#include <weave/runtime.hpp>

namespace live {

weave::Result<void> drive_runtime(weave::Task<void> task, std::string_view driver)
{
  if (driver != "affine" && driver != "stealing") {
    return std::unexpected(std::make_error_code(std::errc::invalid_argument));
  }

  auto scheduler = driver == "affine" ? weave::Scheduler::worker_affine : weave::Scheduler::work_stealing;
  auto runtime = weave::Runtime::create({.workers = 3, .scheduler = scheduler});
  if (!runtime) {
    return std::unexpected(runtime.error());
  }

  return runtime->run(weave::timeout(60s, std::move(task)));
}

} // namespace live
