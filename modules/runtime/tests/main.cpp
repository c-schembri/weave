#include <doctest/doctest.h>
#include <weave/runtime/main.hpp>
#include <atomic>
#include <chrono>
#include <thread>
#if defined(_WIN32)
#include "windows/interrupt.hpp"
#else
#include <csignal>
#endif

using namespace std::chrono_literals;

static weave::Task<int> parallel_exit_code()
{
  // Each half waits for the other, so this only finishes when two workers run at once.
  std::atomic<int> arrived = 0;
  auto half = [&]() -> weave::Task<bool> {
    ++arrived;
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (arrived < 2 && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::yield();
    }
    co_return arrived == 2;
  };

  bool met = false;
  co_await weave::scope([&](weave::TaskScope &scope) -> weave::Task<void> {
    auto first = co_await weave::unwrap(scope.spawn(half));
    auto second = co_await weave::unwrap(scope.spawn(half));
    const bool a = co_await std::move(first);
    const bool b = co_await std::move(second);
    met = a && b;
  });
  co_return met ? 7 : 1;
}

static weave::Task<void> refused()
{
  co_await weave::fail(std::errc::permission_denied);
}

TEST_CASE("Run main on several workers returns exit codes and runs independent tasks in parallel")
{
  CHECK(weave::run_main(weave::sleep_for(1ms), {.workers = 2}) == 0);
  CHECK(weave::run_main(parallel_exit_code(), {.workers = 2}) == 7);
  CHECK(weave::run_main(refused(), {.workers = 2}) == 1);
}

TEST_CASE("Run main on several workers stops on an interrupt after cleaning up")
{
  std::atomic<bool> cleaned = false;
  auto serve = [&]() -> weave::Task<void> {
    struct Cleanup {
      std::atomic<bool> &done;

      ~Cleanup()
      {
        done = true;
      }
    } cleanup{cleaned};

    // Let run_main install its handler first.
    co_await weave::sleep_for(50ms);
#if defined(_WIN32)
    CHECK(weave::detail::console_interrupt(CTRL_C_EVENT));
#else
    CHECK(std::raise(SIGINT) == 0);
#endif
    co_await weave::sleep_for(10s);
  };
  const auto started = std::chrono::steady_clock::now();
  CHECK(weave::run_main(serve(), {.workers = 2}) == 0);
  CHECK(cleaned);
  CHECK(std::chrono::steady_clock::now() - started < 5s);
}
