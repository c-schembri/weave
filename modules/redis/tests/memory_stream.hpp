#pragma once

#include <weave/task.hpp>
#include <span>
#include <algorithm>
#include <cstring>

struct MemoryStream {
  std::span<const std::byte> bytes;
  std::size_t fragment = 8192;

  weave::Task<std::size_t> read(std::span<std::byte> output)
  {
    const auto size = (std::min)({bytes.size(), output.size(), fragment});
    if (size != 0) {
      std::memcpy(output.data(), bytes.data(), size);
    }
    bytes = bytes.subspan(size);
    co_return size;
  }
};
