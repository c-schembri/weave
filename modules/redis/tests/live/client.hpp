#pragma once

#include <weave/redis.hpp>
#include <weave/io.hpp>
#include <weave/port.hpp>
#include <weave/scope.hpp>
#include <weave/timer.hpp>
#include <chrono>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <source_location>

namespace live {

using namespace std::chrono_literals;
namespace redis = weave::redis;
inline std::atomic<weave::u64> checks{0};
inline constexpr auto data_password = "weave-live-data-password";
inline constexpr auto sentinel_password = "weave-live-sentinel-password";

template <class T>
void verify(const T &condition, const char *description, std::source_location where = std::source_location::current())
{
  checks.fetch_add(1, std::memory_order_relaxed);
  if (!condition) {
    std::fprintf(stderr, "Redis live check failed: %s (%s:%u)\n", description, where.file_name(), where.line());
    std::abort();
  }
}

inline weave::Result<redis::Options> secure(weave::u16 port, const std::string &ca, bool sentinel = false)
{
  auto tls = weave::TlsContext::client({.ca_file = ca});
  if (!tls) {
    return std::unexpected(tls.error());
  }
  return redis::Options{
    .port = port,
    .user = sentinel ? "sentinel-app" : "app",
    .password = sentinel ? sentinel_password : data_password,
    .tls = std::move(*tls),
    .connect_timeout = 5000ms};
}

// Build owning commands outside the await expression; GCC 15 mishandles some braced coroutine arguments.
template <class... Args>
weave::Task<redis::Value> execute(redis::Connection &db, Args &&...arguments)
{
  redis::Command command{std::forward<Args>(arguments)...};
  return db.execute(std::move(command));
}

weave::Task<void> commands(redis::Options options);
weave::Task<void> subscriptions(redis::Options options);
weave::Task<void> pooling(redis::Options options);
weave::Task<void> cluster(std::array<weave::u16, 3> ports, redis::Options options);
weave::Task<void> sentinel(std::array<weave::u16, 3> ports, redis::Options source, redis::Options data);
void blocking(redis::Options options);
void blocking_cluster(redis::ClusterOptions options);
void blocking_sentinel(redis::SentinelOptions options);

#if defined(WEAVE_REDIS_TEST_RUNTIME)
weave::Result<void> drive_runtime(weave::Task<void> task, std::string_view driver);
#endif

} // namespace live
