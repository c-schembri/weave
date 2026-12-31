#include <doctest/doctest.h>
#include <weave/io.hpp>
#include <weave/interrupt.hpp>
#include <weave/main.hpp>
#include <weave/timer.hpp>
#include <chrono>
#if defined(_WIN32)
#include "windows/interrupt.hpp"
#else
#include <csignal>
#endif

TEST_CASE("Interrupt waits are exclusive and release their handlers on cancellation and delivery")
{
  using namespace std::chrono_literals;
  auto ctx = weave::Context::create();
  REQUIRE(ctx);
  if (!ctx) {
    return;
  }
  auto cancelled = ctx->run(weave::timeout(5ms, weave::wait_for_interrupt()));
  CHECK_FALSE(cancelled);
  if (!cancelled) {
    CHECK(cancelled.error() == std::errc::timed_out);
  }

  auto notify = []() -> weave::Task<void> {
    auto duplicate = co_await weave::as_result(weave::wait_for_interrupt());
    if (duplicate || duplicate.error() != std::errc::device_or_resource_busy) {
      co_await weave::fail(std::errc::invalid_argument);
    }
#if defined(_WIN32)
    // Exercise the actual callback without broadcasting events to the host console.
    CHECK_FALSE(weave::detail::console_interrupt(CTRL_CLOSE_EVENT));
    CHECK(weave::detail::console_interrupt(CTRL_BREAK_EVENT));
#else
    CHECK(std::raise(SIGTERM) == 0);
#endif
  };
  CHECK(ctx->run(weave::timeout(2s, weave::try_join(weave::wait_for_interrupt(), notify()))));
#if defined(_WIN32)
  CHECK_FALSE(weave::detail::console_interrupt(CTRL_C_EVENT));
#endif
}

static weave::Task<int> exit_code()
{
  co_return 7;
}

static weave::Task<void> refused()
{
  co_await weave::fail(std::errc::permission_denied);
}

TEST_CASE("Run main returns exit codes and stops on an interrupt after cleaning up")
{
  using namespace std::chrono_literals;
  CHECK(weave::run_main(weave::sleep_for(1ms)) == 0);
  CHECK(weave::run_main(exit_code()) == 7);
  CHECK(weave::run_main(refused()) == 1);

  bool cleaned = false;
  auto serve = [&]() -> weave::Task<void> {
    struct Cleanup {
      bool &done;

      ~Cleanup()
      {
        done = true;
      }
    } cleanup{cleaned};

    // Let run_main install its handler first.
    co_await weave::sleep_for(20ms);
#if defined(_WIN32)
    CHECK(weave::detail::console_interrupt(CTRL_C_EVENT));
#else
    CHECK(std::raise(SIGINT) == 0);
#endif
    co_await weave::sleep_for(10s);
  };
  CHECK(weave::run_main(serve()) == 0);
  CHECK(cleaned);

  // The handler is released, so a cancellation without an interrupt is an ordinary failure.
  auto cancelled = []() -> weave::Task<void> {
    co_await weave::fail(std::errc::operation_canceled);
  };
  CHECK(weave::run_main(cancelled()) == 1);
}

static weave::Task<int> cancellation_value(int &calls)
{
  ++calls;
  co_return 42;
}

TEST_CASE("A cancelled join prevents an unstarted factory from executing")
{
  auto ctx = weave::Context::create();
  REQUIRE(ctx);
  int calls = 0, factories = 0;
  auto job = ctx->spawn([&] {
    ++factories;
    return cancellation_value(calls);
  });
  REQUIRE(job);
  job->cancel();
  auto result = ctx->run(std::move(*job).as_task());
  REQUIRE_FALSE(result);
  CHECK(result.error() == std::errc::operation_canceled);
  CHECK(calls == 0);
  CHECK(factories == 0);
  CHECK(ctx->run(cancellation_value(calls)) == 42);
}

TEST_CASE("Precancellation on detached tasks cleans owned parameters before reporting")
{
  auto ctx = weave::Context::create();
  REQUIRE(ctx);
  weave::CancelSource source;
  source.cancel();
  int destroyed = 0, reported = 0, calls = 0;

  struct Capture {
    int &destroyed;

    ~Capture()
    {
      ++destroyed;
    }
  };

  ctx->detach(
    [&, capture = std::make_unique<Capture>(destroyed)] {
      return cancellation_value(calls);
    },
    {.cancel = source.token()},
    [&](weave::Error error) noexcept {
      CHECK(error == std::errc::operation_canceled);
      CHECK(destroyed == 1);
      ++reported;
    });
  auto wait = [&]() -> weave::Task<void> {
    while (reported == 0) {
      co_await ctx->yield();
    }
  };
  REQUIRE(ctx->run(wait()));
  CHECK(reported == 1);
  CHECK(calls == 0);
}

TEST_CASE("Direct children inherit cancellation but independent detach does not")
{
  auto ctx = weave::Context::create();
  REQUIRE(ctx);
  weave::CancelSource source;
  int child_calls = 0, independent_calls = 0;
  auto parent = [&]() -> weave::Task<void> {
    source.cancel();
    weave::detach(cancellation_value(independent_calls));
    auto child = co_await weave::as_result(cancellation_value(child_calls));
    CHECK_FALSE(child);
    CHECK(child.error() == std::errc::operation_canceled);
    co_await weave::cancellation_point();
    FAIL("Cancellation resumed the body");
  };
  auto job = ctx->spawn(parent(), {.cancel = source.token()});
  REQUIRE(job);
  auto result = ctx->run(std::move(*job).as_task());
  REQUIRE_FALSE(result);
  CHECK(result.error() == std::errc::operation_canceled);
  auto wait = [&]() -> weave::Task<void> {
    while (independent_calls == 0) {
      co_await ctx->yield();
    }
  };
  REQUIRE(ctx->run(wait()));
  CHECK(child_calls == 0);
  CHECK(independent_calls == 1);
}

TEST_CASE("when_all drains inherited cancellation without skipping its recovery boundary")
{
  auto ctx = weave::Context::create();
  REQUIRE(ctx);
  weave::CancelSource source;
  int calls = 0;
  auto branch = [&]() -> weave::Task<void> {
    co_await ctx->yield();
    co_await weave::cancellation_point();
    ++calls;
  };
  auto parent = [&]() -> weave::Task<void> {
    auto cancel = [&]() -> weave::Task<void> {
      source.cancel();
      co_return;
    };
    auto result = co_await weave::as_result(weave::when_all(branch(), cancel()));
    REQUIRE_FALSE(result);
    CHECK(result.error() == std::errc::operation_canceled);
  };
  auto job = ctx->spawn(parent(), {.cancel = source.token()});
  REQUIRE(job);
  CHECK(ctx->run(std::move(*job).as_task()));
  CHECK(calls == 0);
}
