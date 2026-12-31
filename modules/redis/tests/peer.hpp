#pragma once

#include <weave/redis.hpp>
#include <weave/tls.hpp>
#include <weave/scope.hpp>
#include <weave/channel.hpp>
#include <doctest/doctest.h>
#include <chrono>

using namespace std::chrono_literals;

template <class S>
struct Peer {
  S &stream;

  weave::Task<std::string> line()
  {
    std::string text;
    for (;;) {
      std::byte byte{};
      co_await stream.read_exactly(std::span{&byte, 1});
      if (byte == std::byte{'\r'}) {
        co_await stream.read_exactly(std::span{&byte, 1});
        if (byte != std::byte{'\n'}) {
          co_await weave::fail(std::errc::protocol_error);
        }
        co_return text;
      }
      if (text.size() > 1024) {
        co_await weave::fail(std::errc::message_size);
      }
      text.push_back(static_cast<char>(byte));
    }
  }

  weave::Task<void> expect(std::vector<std::string> expected)
  {
    CHECK(co_await line() == "*" + std::to_string(expected.size()));
    for (const auto &argument : expected) {
      CHECK(co_await line() == "$" + std::to_string(argument.size()));
      std::string actual(argument.size(), '\0');
      co_await stream.read_exactly(std::as_writable_bytes(std::span{actual}));
      CHECK(actual == argument);
      CHECK(co_await line() == "");
    }
  }

  weave::Task<void> send(std::string_view reply, bool fragmented = false)
  {
    auto bytes = std::as_bytes(std::span{reply});
    if (!fragmented) {
      co_await stream.write_all(bytes);
      co_return;
    }
    for (const auto &byte : bytes) {
      co_await stream.write_all(std::span{&byte, 1});
    }
  }

  weave::Task<void> eof()
  {
    std::byte byte{};
    const auto read = co_await weave::as_result(stream.read(std::span{&byte, 1}));
    CHECK((!read || *read == 0));
  }
};

inline void run(weave::Task<void> task)
{
  auto ctx = weave::Context::create();
  REQUIRE(ctx);
  if (!ctx) {
    return;
  }
  auto completed = ctx->run(weave::timeout(10s, std::move(task)));
  CHECK_MESSAGE(completed, (completed ? "" : completed.error().message()));
  CHECK(ctx->metrics().submitted == ctx->metrics().completed);
}
