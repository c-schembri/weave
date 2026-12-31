#pragma once

#include "scenarios.hpp"
#include <weave/runtime.hpp>
#include <weave/timer.hpp>
#include <doctest/doctest.h>
#include <chrono>
#include <array>

namespace redis_test {

inline void run_scenarios(std::vector<weave::Task<void>> (*scenarios)(), std::size_t workers)
{
  using namespace std::chrono_literals;

  const std::array schedulers{weave::Scheduler::worker_affine, weave::Scheduler::work_stealing};
#if defined(_WIN32)
  const std::array layouts{weave::IoLayout::sharded, weave::IoLayout::shared};
#else
  const std::array layouts{weave::IoLayout::sharded};
#endif

  for (auto scheduler : schedulers) {
    for (auto layout : layouts) {
      auto runtime = weave::Runtime::create({.workers = workers, .scheduler = scheduler, .io_layout = layout});
      REQUIRE(runtime);
      if (!runtime) {
        continue;
      }

      auto tasks = scenarios();
      for (auto &task : tasks) {
        CHECK(runtime->run(weave::timeout(10s, std::move(task))));
      }
    }
  }
}

} // namespace redis_test
