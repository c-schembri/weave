#include "../../src/reader.hpp"
#include "../../src/cluster_wire.hpp"
#include "../../src/sentinel_wire.hpp"
#include "../memory_stream.hpp"
#include <weave/io.hpp>
#include <algorithm>
#include <cmath>
#include <cstdlib>

namespace {

bool equal(const weave::redis::Value &left, const weave::redis::Value &right)
{
  const bool real = left.real == right.real || (std::isnan(left.real) && std::isnan(right.real));
  if (left.kind != right.kind || left.text != right.text || left.integer != right.integer || !real ||
    left.boolean != right.boolean || left.format != right.format || left.elements.size() != right.elements.size() ||
    left.attributes.size() != right.attributes.size()) {
    return false;
  }
  for (std::size_t index = 0; index < left.elements.size(); ++index) {
    if (!equal(left.elements[index], right.elements[index])) {
      return false;
    }
  }
  for (std::size_t index = 0; index < left.attributes.size(); ++index) {
    if (!equal(left.attributes[index], right.attributes[index])) {
      return false;
    }
  }
  return true;
}

void validate(const weave::redis::Value &value, std::size_t depth = 0)
{
  if (depth > 16 || (value.attributes.size() % 2) != 0 ||
    (value.kind == weave::redis::ValueKind::map && (value.elements.size() % 2) != 0) ||
    (depth != 0 && value.kind == weave::redis::ValueKind::push)) {
    std::abort();
  }
  for (const auto &child : value.elements) {
    validate(child, depth + 1);
  }
  for (const auto &child : value.attributes) {
    validate(child, depth + 1);
  }
}

void topology(const weave::redis::Value &value)
{
  const weave::redis::Server source{"127.0.0.1", 6379};
  auto primary = weave::redis::detail::sentinel_primary(value);
  if (primary && *primary && !weave::redis::detail::valid_server(**primary)) {
    std::abort();
  }
  auto role = weave::redis::detail::sentinel_role(value);
  (void)role;
  auto peers = weave::redis::detail::sentinel_peers(value, 8);
  if (peers) {
    if (peers->size() > 8) {
      std::abort();
    }
    for (std::size_t index = 0; index < peers->size(); ++index) {
      if (!weave::redis::detail::valid_server((*peers)[index]) ||
        std::find(peers->begin(), peers->begin() + index, (*peers)[index]) != peers->begin() + index) {
        std::abort();
      }
    }
  }
  (void)weave::redis::detail::readonly_reply(value);

  auto inspect = [](const weave::redis::detail::RouteTable &table) {
    std::array<weave::u32, 8> counts{};
    if (table.routes.size() > counts.size()) {
      std::abort();
    }
    for (auto route : table.slots) {
      if (route == weave::redis::detail::RouteTable::unassigned) {
        continue;
      }
      if (route >= table.routes.size()) {
        std::abort();
      }
      ++counts[route];
    }
    for (std::size_t route = 0; route < table.routes.size(); ++route) {
      if (counts[route] != table.routes[route].slots) {
        std::abort();
      }
    }
  };
  if (value.kind == weave::redis::ValueKind::array) {
    auto slots = weave::redis::detail::cluster_slots(value, source, 8);
    if (slots) {
      inspect(*slots);
    }
    const std::array modes{false, true};
    for (auto plaintext : modes) {
      auto shards = weave::redis::detail::cluster_shards(value, source, 8, plaintext);
      if (shards) {
        inspect(*shards);
      }
    }
  }
  if (value.kind == weave::redis::ValueKind::error || value.kind == weave::redis::ValueKind::bulk_error) {
    const auto space = value.text.find(' ');
    weave::redis::Failure failure{value.text.substr(0, space), value.text};
    if (failure.code == "MOVED" || failure.code == "ASK") {
      auto redirection = weave::redis::detail::cluster_redirection(failure, source);
      if (redirection && (redirection->slot >= 16384 || !weave::redis::detail::valid_server(redirection->server))) {
        std::abort();
      }
    }
  }
}

weave::Task<std::vector<weave::redis::Value>> decode(
  std::span<const std::byte> bytes,
  weave::redis::Protocol protocol,
  std::size_t fragment)
{
  weave::redis::Options options{
    .protocol = protocol,
    .max_response_bytes = 4096,
    .max_values = 128,
    .max_depth = 16,
    .max_line_bytes = 256};
  MemoryStream stream{bytes, fragment};
  weave::redis::detail::Reader reader{stream, options};
  reader.reset_budget();
  std::vector<weave::redis::Value> values;
  for (std::size_t frame = 0; frame < 64 && (reader.buffered() || !stream.bytes.empty()); ++frame) {
    auto value = co_await reader.next();
    validate(value);
    values.push_back(std::move(value));
  }
  co_return values;
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const weave::u8 *data, std::size_t size)
{
  static thread_local auto ctx = weave::Context::create();
  if (!ctx) {
    std::abort();
  }
  const auto bytes = std::as_bytes(std::span{data, size});
  const std::array protocols{weave::redis::Protocol::resp2, weave::redis::Protocol::resp3};
  const std::array<std::size_t, 2> fragments{1, 7};
  for (auto protocol : protocols) {
    auto contiguous = ctx->run(decode(bytes, protocol, 8192));
    if (contiguous) {
      for (const auto &value : *contiguous) {
        topology(value);
      }
    }
    for (auto fragment : fragments) {
      auto fragmented = ctx->run(decode(bytes, protocol, fragment));
      if (contiguous.has_value() != fragmented.has_value()) {
        std::abort();
      }
      if (!contiguous) {
        if (contiguous.error() != fragmented.error()) {
          std::abort();
        }
        continue;
      }
      if (contiguous->size() != fragmented->size()) {
        std::abort();
      }
      for (std::size_t index = 0; index < contiguous->size(); ++index) {
        if (!equal((*contiguous)[index], (*fragmented)[index])) {
          std::abort();
        }
      }
    }
  }
  return 0;
}
