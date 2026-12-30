#include "../src/reader.hpp"
#include "memory_stream.hpp"
#include <weave/io.hpp>
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>
#include <random>

using weave::redis::ClientError;
using weave::redis::ValueKind;

static weave::Result<weave::redis::Value> decode(
  weave::Context &ctx,
  std::string_view wire,
  std::size_t fragment = 8192,
  weave::redis::Protocol protocol = weave::redis::Protocol::resp3)
{
  weave::redis::Options options{.protocol = protocol, .max_response_bytes = 4096, .max_values = 128, .max_depth = 16};
  MemoryStream stream{std::as_bytes(std::span{wire}), fragment};
  weave::redis::detail::Reader reader{stream, options};
  reader.reset_budget();
  return ctx.run(reader.next());
}

TEST_CASE("RESP3 preserves scalar, aggregate, attribute, push and streamed encodings across fragmentation")
{
  auto ctx = weave::Context::create();
  REQUIRE(ctx);
  if (!ctx) {
    return;
  }
  const std::vector<std::pair<std::string, ValueKind>> cases{
    {"+OK\r\n", ValueKind::simple_string},
    {"-ERR fixture\r\n", ValueKind::error},
    {":-9223372036854775808\r\n", ValueKind::integer},
    {"$0\r\n\r\n", ValueKind::bulk_string},
    {"$-1\r\n", ValueKind::null_bulk},
    {"*-1\r\n", ValueKind::null_array},
    {"_\r\n", ValueKind::null},
    {"#t\r\n", ValueKind::boolean},
    {"#f\r\n", ValueKind::boolean},
    {",+1.25e-3\r\n", ValueKind::real},
    {",-0\r\n", ValueKind::real},
    {",inf\r\n", ValueKind::real},
    {",-inf\r\n", ValueKind::real},
    {",nan\r\n", ValueKind::real},
    {"(-123456789012345678901234567890\r\n", ValueKind::big_number},
    {"!11\r\nERR fixture\r\n", ValueKind::bulk_error},
    {"=9\r\ntxt:hello\r\n", ValueKind::verbatim_string},
    {"%1\r\n+a\r\n:42\r\n", ValueKind::map},
    {"~2\r\n+a\r\n+b\r\n", ValueKind::set},
    {">2\r\n+invalidate\r\n_\r\n", ValueKind::push},
    {"|1\r\n+ttl\r\n:9\r\n:42\r\n", ValueKind::integer},
    {"*1\r\n|1\r\n+ttl\r\n:9\r\n:42\r\n", ValueKind::array},
    {"|0\r\n>1\r\n+notice\r\n", ValueKind::push},
    {"$?\r\n;3\r\nabc\r\n;2\r\nde\r\n;0\r\n", ValueKind::bulk_string},
    {"$?\r\n;0\r\n", ValueKind::bulk_string},
    {"*?\r\n:1\r\n%?\r\n+k\r\n#t\r\n.\r\n.\r\n", ValueKind::array},
    {"~?\r\n+a\r\n+b\r\n.\r\n", ValueKind::set}};
  const std::array<std::size_t, 4> fragments{1, 2, 7, 8192};
  for (const auto &[wire, kind] : cases) {
    CAPTURE(wire);
    for (auto fragment : fragments) {
      auto value = decode(*ctx, wire, fragment);
      REQUIRE(value);
      if (!value) {
        continue;
      }
      CHECK(value->kind == kind);
      if (kind == ValueKind::verbatim_string) {
        CHECK(value->format == "txt");
        CHECK(value->text == "hello");
      }
    }
    for (std::size_t size = 0; size < wire.size(); ++size) {
      CHECK_FALSE(decode(*ctx, std::string_view{wire}.substr(0, size), 3));
    }
  }
  auto attributes = decode(*ctx, "|1\r\n+first\r\n:1\r\n|1\r\n+second\r\n:2\r\n$3\r\nabc\r\n");
  REQUIRE(attributes);
  if (attributes) {
    CHECK(attributes->text == "abc");
    REQUIRE(attributes->attributes.size() == 4);
    if (attributes->attributes.size() == 4) {
      CHECK(attributes->attributes[0].text == "first");
      CHECK(attributes->attributes[2].text == "second");
    }
  }
  auto streamed = decode(*ctx, "$?\r\n;3\r\nabc\r\n;2\r\nde\r\n;0\r\n");
  REQUIRE(streamed);
  if (streamed) {
    CHECK(streamed->text == "abcde");
  }
}

TEST_CASE("RESP3 rejects malformed scalar grammars, invalid streams, nested pushes and declared-length attacks")
{
  auto ctx = weave::Context::create();
  REQUIRE(ctx);
  if (!ctx) {
    return;
  }
  const std::array malformed{
    "_x\r\n",
    "#true\r\n",
    "#0\r\n",
    ",+-1\r\n",
    ",.1\r\n",
    ",1.\r\n",
    ",1e\r\n",
    ",nan(x)\r\n",
    "(\r\n",
    "(--1\r\n",
    "(1.2\r\n",
    "!0\r\nx\n",
    "=3\r\ntxt\r\n",
    "=5\r\ntxt-x\r\n",
    "%?\r\n+a\r\n.\r\n",
    ">0\r\n",
    ">1\r\n:1\r\n",
    "*1\r\n>1\r\n+notice\r\n",
    "*1\r\n|0\r\n>1\r\n+notice\r\n",
    "!?\r\n",
    "|?\r\n",
    ">?\r\n",
    "$?\r\n;1\r\nxZZ",
    "$?\r\n;1x\r\n",
    "*?\r\n.x\r\n",
    "%18446744073709551615\r\n",
    "$18446744073709551616\r\n",
    "$999999999\r\n",
    "|0\r\n"};
  for (auto wire : malformed) {
    CAPTURE(wire);
    CHECK_FALSE(decode(*ctx, wire, 1));
  }
  const std::array resp3{"_\r\n", "#t\r\n", ",1\r\n", "%0\r\n", "~0\r\n", "$?\r\n;0\r\n"};
  for (auto wire : resp3) {
    CHECK_FALSE(decode(*ctx, wire, 1, weave::redis::Protocol::resp2));
  }
}

TEST_CASE("RESP parser deterministic mutation corpus stays bounded and safe")
{
  auto ctx = weave::Context::create();
  REQUIRE(ctx);
  if (!ctx) {
    return;
  }
  const std::array seeds{
    "$3\r\nabc\r\n",
    "*2\r\n:42\r\n_\r\n",
    "%1\r\n+k\r\n#t\r\n",
    "$?\r\n;3\r\nabc\r\n;0\r\n",
    "|1\r\n+k\r\n:1\r\n>1\r\n+notice\r\n",
    "*?\r\n:1\r\n.\r\n"};
  std::mt19937 random{0x52455350};
  for (std::size_t iteration = 0; iteration < 10000; ++iteration) {
    std::string wire = seeds[random() % seeds.size()];
    const auto changes = 1 + random() % 8;
    for (std::size_t index = 0; index < changes; ++index) {
      const auto position = random() % (wire.size() + 1);
      if (position == wire.size()) {
        wire.push_back(static_cast<char>(random()));
      } else {
        wire[position] = static_cast<char>(random());
      }
    }
    static_cast<void>(decode(*ctx, wire, 1 + random() % 17));
  }
  CHECK(ctx->metrics().submitted == 0);
}
