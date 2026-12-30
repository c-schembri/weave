#include <doctest/doctest.h>
#include <weave/tcp.hpp>
#include <weave/runtime.hpp>
#include <atomic>
#include <vector>

using weave::Result;
using weave::Task;
static_assert(std::same_as<decltype(std::declval<weave::TcpStream &>().read({})), Task<std::size_t>>);
static_assert(std::same_as<decltype(std::declval<weave::TcpStream &>().write_all({})), Task<void>>);
static_assert(std::same_as<decltype(std::declval<weave::TcpListener &>().accept()), Task<weave::TcpStream>>);
static_assert(std::same_as<decltype(std::declval<weave::JoinHandle<int>>().get()), Result<int>>);
static_assert(std::same_as<decltype(std::declval<weave::JoinHandle<void>>().get()), Result<void>>);

namespace test_task {

struct Guard {
  std::vector<int> &log;
  int id;

  ~Guard()
  {
    log.push_back(id);
  }
};

static Task<int> answer(int &calls)
{
  ++calls;
  co_return 42;
}

static Task<int> failing_chain(weave::Context &ctx, int depth, bool delayed, std::vector<int> &log, int &unreachable)
{
  Guard guard{log, depth};
  if (!depth) {
    if (delayed) {
      co_await ctx.yield();
    }
    co_await weave::fail(std::errc::io_error);
  }
  auto value = co_await failing_chain(ctx, depth - 1, delayed, log, unreachable);
  ++unreachable;
  co_return value;
}

TEST_CASE("Multiple awaits in one expression do not retain stale ownership links")
{
  auto ctx = weave::Context::create();
  REQUIRE(ctx);

  int calls = 0;
  auto sum = [&]() -> Task<int> {
    co_return (co_await answer(calls)) + (co_await answer(calls));
  };
  CHECK(ctx->run(sum()) == Result<int>{84});
  CHECK(calls == 2);
}

TEST_CASE("Deep immediate and delayed failure have bounded-stack routing and destruction")
{
  for (bool delayed : {false, true}) {
    auto ctx = weave::Context::create();
    REQUIRE(ctx);

    std::vector<int> log;
    log.reserve(20001);
    int unreachable = 0;
    auto result = ctx->run(failing_chain(*ctx, 20000, delayed, log, unreachable));
    REQUIRE_FALSE(result);
    CHECK(unreachable == 0);
    REQUIRE(log.size() == 20001);
    for (int i = 0; i <= 20000; ++i) {
      if (log[i] != i) {
        FAIL("Incorrect destruction order");
        break;
      }
    }
  }
}

TEST_CASE("Join-all waits for delayed siblings and selects errors by argument order")
{
  auto ctx = weave::Context::create();
  REQUIRE(ctx);

  int finished = 0, unreachable = 0;
  auto slow = [&]() -> Task<void> {
    for (int i = 0; i < 20; ++i) {
      co_await ctx->yield();
    }
    ++finished;
    co_await weave::fail(std::errc::address_in_use);
  };
  auto fast = [&]() -> Task<void> {
    co_await weave::fail(std::errc::io_error);
  };
  auto parent = [&]() -> Task<void> {
    co_await weave::when_all(slow(), fast());
    ++unreachable;
  };
  auto result = ctx->run(parent());
  REQUIRE_FALSE(result);
  CHECK(result.error() == std::errc::address_in_use);
  CHECK(finished == 1);
  CHECK(unreachable == 0);
  CHECK(ctx->run(weave::when_all()));
}

TEST_CASE("Ready and pending joins propagate failures and support explicit recovery")
{
  for (auto mode : {weave::Scheduler::worker_affine, weave::Scheduler::work_stealing}) {
    for (bool ready_first : {false, true}) {
      auto runtime = weave::Runtime::create({.workers = 4, .scheduler = mode});
      REQUIRE(runtime);
      std::atomic<int> destroyed = 0, unreachable = 0;
      auto child = [&](weave::Context &ctx) -> Task<int> {
        struct Count {
          std::atomic<int> &value;
          ~Count()
          {
            ++value;
          }
        } guard{destroyed};
        co_await ctx.yield();
        co_await weave::fail(std::errc::io_error);
        ++unreachable;
        co_return 0;
      };
      auto parent = [&](weave::Context &ctx) -> Task<int> {
        auto job = runtime->spawn_on(0, child);
        if (!job) {
          co_await weave::fail(job.error());
        }
        if (ready_first) {
          while (!job->ready()) {
            co_await ctx.yield();
          }
        }
        CHECK(job->ready() == ready_first);
        (void)co_await std::move(*job);
        ++unreachable;
        co_return 0;
      };
      auto root = runtime->spawn_on(0, parent);
      REQUIRE(root);
      auto result = std::move(*root).get();
      REQUIRE_FALSE(result);
      CHECK(result.error() == std::errc::io_error);
      CHECK(destroyed == 1);
      auto recovery = runtime->spawn_on(0, [&](weave::Context &) -> Task<int> {
        auto job = runtime->spawn_on(0, child);
        if (!job) {
          co_await weave::fail(job.error());
        }
        auto error = co_await weave::as_result(std::move(*job));
        CHECK_FALSE(error);
        CHECK(error.error() == std::errc::io_error);
        CHECK(destroyed == 2);
        co_return 42;
      });
      REQUIRE(recovery);
      CHECK(std::move(*recovery).get() == 42);
      CHECK(unreachable == 0);
      auto zero = runtime->spawn([](weave::Context &) -> Task<void> {
        co_await weave::fail(weave::Error{});
      });
      REQUIRE(zero);
      CHECK_FALSE(std::move(*zero).get());
      runtime->join();
    }
  }
}

} // namespace test_task
