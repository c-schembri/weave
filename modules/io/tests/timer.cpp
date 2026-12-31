#include <doctest/doctest.h>
#include <weave/timer.hpp>
#include <weave/timed_stream.hpp>
#include <weave/io.hpp>
#include <chrono>
#include <algorithm>
#include <atomic>
#include <limits>
#include <thread>
#include <vector>

using namespace std::chrono_literals;
using TimerClock = std::chrono::steady_clock;

static weave::Task<int> timed_value(std::chrono::milliseconds delay)
{
  co_await weave::sleep_for(delay);
  co_return 42;
}

TEST_CASE("try_join cancels siblings and waits for shielded cleanup before reporting the first failure")
{
  auto ctx = weave::Context::create();
  REQUIRE(ctx);
  if (!ctx) {
    return;
  }
  int cleaned = 0;
  auto cleanup = [&]() -> weave::Task<void> {
    co_await weave::sleep_for(1ms);
    ++cleaned;
  };
  auto failure = []() -> weave::Task<void> {
    co_await weave::fail(std::errc::io_error);
  };
  auto result = ctx->run(weave::try_join(weave::with_cleanup(weave::sleep_for(2s), cleanup()), failure(), cleanup()));
  CHECK_FALSE(result);
  if (!result) {
    CHECK(result.error() == std::errc::io_error);
  }
  CHECK(cleaned == 1);
  CHECK(ctx->run(weave::try_join(cleanup(), cleanup())));
  CHECK(cleaned == 3);
  CHECK(ctx->run(weave::with_cleanup(timed_value(1ms), cleanup())) == 42);
  CHECK(cleaned == 4);
  bool closed = false;
  auto delayed = weave::with_cleanup(timed_value(1ms), [&] {
    closed = true;
  });
  CHECK_FALSE(closed);
  CHECK(ctx->run(std::move(delayed)) == 42);
  CHECK(closed);
  auto refused = ctx->run(weave::with_cleanup(weave::sleep_for(0ms), []() -> weave::Result<void> {
    return std::unexpected(std::make_error_code(std::errc::permission_denied));
  }));
  CHECK_FALSE(refused);
  if (!refused) {
    CHECK(refused.error() == std::errc::permission_denied);
  }

  auto failed_cleanup = ctx->run(weave::with_cleanup(timed_value(1ms), failure));
  CHECK_FALSE(failed_cleanup);
  if (!failed_cleanup) {
    CHECK(failed_cleanup.error() == std::errc::io_error);
  }
  auto both = ctx->run(weave::with_cleanup(failure(), weave::timeout(1ms, weave::sleep_for(2s))));
  CHECK_FALSE(both);
  if (!both) {
    CHECK(both.error() == std::errc::io_error);
  }
  auto cancelled = ctx->run(
    weave::timeout(5ms, weave::try_join(weave::with_cleanup(weave::sleep_for(2s), cleanup()), weave::sleep_for(2s))));
  CHECK_FALSE(cancelled);
  if (!cancelled) {
    CHECK(cancelled.error() == std::errc::timed_out);
  }
  CHECK(cleaned == 5);
}

TEST_CASE("TimedStream bounds partial reads and writes and propagates EOF")
{
  struct SlowStream {
    int remaining = 1;
    bool eof = false;

    weave::Task<std::size_t> read(std::span<std::byte> buffer)
    {
      if (remaining == 0) {
        if (!eof) {
          co_await weave::sleep_for(2s);
        }
        co_return 0;
      }
      --remaining;
      buffer.front() = std::byte{42};
      co_return 1;
    }

    weave::Task<void> write_all(std::span<const std::byte>)
    {
      co_await weave::sleep_for(2s);
    }
  } stream;

  auto ctx = weave::Context::create();
  REQUIRE(ctx);
  if (!ctx) {
    return;
  }
  weave::TimedStream timed{stream, {.read = 5ms, .write = 5ms}};
  unsigned char buffer[2]{};
  auto read = ctx->run(timed.read_exactly(weave::bytes(buffer)));
  CHECK_FALSE(read);
  if (!read) {
    CHECK(read.error() == std::errc::timed_out);
  }
  CHECK(buffer[0] == 42);
  auto write = ctx->run(timed.write_all(weave::bytes(buffer)));
  CHECK_FALSE(write);
  if (!write) {
    CHECK(write.error() == std::errc::timed_out);
  }
  timed.timeouts.read = 0ms;
  stream.eof = true;
  CHECK(ctx->run(timed.read(weave::bytes(buffer))) == 0);
  auto eof = ctx->run(timed.read_exactly(weave::bytes(buffer)));
  CHECK_FALSE(eof);
  if (!eof) {
    CHECK(eof.error() == std::errc::connection_reset);
  }
}

TEST_CASE("Timers use steady deadlines and do not complete early")
{
  auto ctx = weave::Context::create();
  REQUIRE(ctx);
  auto task = [&]() -> weave::Task<void> {
    const auto deadline = TimerClock::now() + 10ms;
    co_await weave::sleep_until(deadline);
    CHECK(TimerClock::now() >= deadline);
    co_await weave::sleep_for(0ms);
    co_await weave::sleep_for(-1ms);
    co_await weave::sleep_until(TimerClock::now() - 1h);
    co_await weave::sleep_for(std::chrono::duration<double>{0.0001});
  };
  CHECK(ctx->run(task()));
}

TEST_CASE("Relative timers are lazy and invalid durations fail without suspension")
{
  auto ctx = weave::Context::create();
  REQUIRE(ctx);
  auto timer = weave::sleep_for(10ms);
  std::this_thread::sleep_for(15ms);
  const auto start = TimerClock::now();
  CHECK(ctx->run(std::move(timer)));
  CHECK(TimerClock::now() - start >= 10ms);
  auto invalid = ctx->run(weave::sleep_for(std::chrono::duration<double>{std::numeric_limits<double>::quiet_NaN()}));
  REQUIRE_FALSE(invalid);
  CHECK(invalid.error() == std::errc::invalid_argument);
}

TEST_CASE("Cancelling a pending timer drains it without stopping the Context")
{
  auto ctx = weave::Context::create();
  REQUIRE(ctx);
  weave::CancelSource stop;
  std::atomic<bool> entered = false;
  auto task = [&]() -> weave::Task<void> {
    entered.store(true, std::memory_order_release);
    entered.notify_one();
    co_await weave::sleep_for(1h);
    FAIL("Cancelled timer resumed");
  };
  auto job = ctx->spawn(task(), {.cancel = stop.token()});
  REQUIRE(job);
  std::thread canceller([&] {
    entered.wait(false, std::memory_order_acquire);
    std::this_thread::sleep_for(5ms);
    stop.cancel();
  });
  auto result = ctx->run(std::move(*job).as_task());
  canceller.join();
  REQUIRE_FALSE(result);
  CHECK(result.error() == std::errc::operation_canceled);
  CHECK(ctx->run(timed_value(1ms)) == 42);
}

TEST_CASE("Context stop cancels even a shielded timer and drains the queue")
{
  auto ctx = weave::Context::create();
  REQUIRE(ctx);
  std::atomic<bool> entered = false;
  auto task = [&]() -> weave::Task<void> {
    auto timer = weave::sleep_for(1h);
    weave::detail::TaskAccess::bind(timer, {});
    entered.store(true, std::memory_order_release);
    entered.notify_one();
    co_await std::move(timer);
  };
  std::thread stopper([&] {
    entered.wait(false, std::memory_order_acquire);
    std::this_thread::sleep_for(5ms);
    ctx->request_stop();
  });
  auto result = ctx->run(task());
  stopper.join();
  REQUIRE_FALSE(result);
  CHECK(result.error() == std::errc::operation_canceled);
}

TEST_CASE("Timeout preserves values and errors and drains the losing timer")
{
  auto ctx = weave::Context::create();
  REQUIRE(ctx);
  CHECK(ctx->run(weave::timeout(1s, timed_value(1ms))) == 42);
  auto result = ctx->run(weave::timeout(1ms, timed_value(1h)));
  REQUIRE_FALSE(result);
  CHECK(result.error() == std::errc::timed_out);
  CHECK(ctx->run(weave::timeout_at(TimerClock::now() + 1s, timed_value(1ms))) == 42);
  auto failure = []() -> weave::Task<void> {
    co_await weave::fail(std::errc::io_error);
  };
  auto failed = ctx->run(weave::timeout(1h, failure()));
  REQUIRE_FALSE(failed);
  CHECK(failed.error() == std::errc::io_error);
  auto immediate = []() -> weave::Task<int> {
    co_return 7;
  };
  CHECK(ctx->run(weave::timeout(0ms, immediate())) == 7);
}

TEST_CASE("Timeout cancellation is recoverable and drains both branches")
{
  auto ctx = weave::Context::create();
  REQUIRE(ctx);
  weave::CancelSource source;
  auto parent = [&]() -> weave::Task<void> {
    auto cancel = [&]() -> weave::Task<void> {
      co_await weave::sleep_for(1ms);
      source.cancel();
    };
    auto operation = [&]() -> weave::Task<void> {
      auto result = co_await weave::as_result(weave::timeout(1h, timed_value(1h)));
      REQUIRE_FALSE(result);
      CHECK(result.error() == std::errc::operation_canceled);
    };
    co_await weave::when_all(operation(), cancel());
  };
  auto job = ctx->spawn(parent(), {.cancel = source.token()});
  REQUIRE(job);
  CHECK(ctx->run(std::move(*job).as_task()));
}

TEST_CASE("Nearby deadlines survive replacement by earlier and later timers")
{
  auto ctx = weave::Context::create();
  REQUIRE(ctx);
  if (!ctx) {
    return;
  }

  auto wait_until = [](TimerClock::time_point deadline) -> weave::Task<void> {
    co_await weave::sleep_until(deadline);
    CHECK(TimerClock::now() >= deadline);
  };
  auto task = [&]() -> weave::Task<void> {
    for (int round = 0; round < 20; ++round) {
      // Cancelling the nearest timer must not lose or bring forward the one behind it.
      const auto start = TimerClock::now();
      auto cancelled = co_await weave::as_result(weave::timeout(2ms, weave::sleep_for(1h)));
      CHECK_FALSE(cancelled);
      co_await weave::when_all(wait_until(start + 9ms), wait_until(start + 4ms), wait_until(start + 40ms));
      CHECK(co_await weave::timeout(3ms, timed_value(0ms)) == 42);
    }
  };
  CHECK(ctx->run(weave::timeout(20s, task())));
}

#if defined(_WIN32)
TEST_CASE("Short waits do not round up to the Windows system tick")
{
  auto ctx = weave::Context::create();
  REQUIRE(ctx);
  if (!ctx) {
    return;
  }

  // Rounding to the 15.6 ms tick makes most of these waits about 10 ms late.
  std::vector<TimerClock::duration> late(41);
  auto task = [&]() -> weave::Task<void> {
    for (auto &value : late) {
      const auto deadline = TimerClock::now() + 5ms;
      co_await weave::sleep_until(deadline);
      value = TimerClock::now() - deadline;
    }
  };
  CHECK(ctx->run(task()));
  std::ranges::sort(late);
  CHECK(late[late.size() / 2] < 6ms);
}
#endif
