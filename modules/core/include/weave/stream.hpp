#pragma once

#include <weave/task.hpp>
#include <span>
#include <cstddef>
#include <limits>
#include <ranges>
#include <type_traits>

namespace weave {

/// Borrow a byte-sized character buffer without a cast. Const input yields read-only bytes.
/// The underlying storage must survive any operation using the returned span.
template <class T>
  requires(
    std::same_as<std::remove_const_t<T>, unsigned char> || std::same_as<std::remove_const_t<T>, signed char> ||
    std::same_as<std::remove_const_t<T>, char> || std::same_as<std::remove_const_t<T>, std::byte>)
auto bytes(T *data, std::size_t size) noexcept
{
  if constexpr (std::is_const_v<T>) {
    return std::as_bytes(std::span{data, size});
  } else {
    return std::as_writable_bytes(std::span{data, size});
  }
}

/// Borrow every byte of an array or contiguous byte range, including any terminating zero.
template <std::ranges::borrowed_range R>
  requires requires(R &range) { weave::bytes(std::ranges::data(range), std::ranges::size(range)); }
auto bytes(R &&range)
{
  return weave::bytes(std::ranges::data(range), std::ranges::size(range));
}

/// Stream reading asynchronously into caller storage, with zero indicating EOF.
template <class S>
concept ReadStream = requires(S &stream, std::span<std::byte> buffer) {
  { stream.read(buffer) } -> std::same_as<Task<std::size_t>>;
};

/// Stream asynchronously writing every byte or failing, borrowing input until completion.
template <class S>
concept WriteStream = requires(S &stream, std::span<const std::byte> buffer) {
  { stream.write_all(buffer) } -> std::same_as<Task<void>>;
};

/// Stream implementing read and write_all; this alone does not imply thread safety.
template <class S>
concept DuplexStream = ReadStream<S> && WriteStream<S>;

/// Duplex stream with synchronous cancel/close; callers still drain cancelled operations.
template <class S>
concept CancellableStream = DuplexStream<S> && requires(S &stream) {
  { stream.cancel() } -> std::same_as<Result<void>>;
  { stream.close() } -> std::same_as<Result<void>>;
};

namespace stream {

/// Fill the borrowed buffer; premature EOF fails with connection_reset.
/// Source and writable buffer must survive completion/cancellation cleanup.
template <ReadStream S>
Task<void> read_exactly(S &source, std::span<std::byte> buffer)
{
  while (!buffer.empty()) {
    auto received = co_await source.read(buffer);
    detail::require(received <= buffer.size());
    if (!received) {
      co_await fail(std::make_error_code(std::errc::connection_reset));
    }

    buffer = buffer.subspan(received);
  }
}

/// Copy until source EOF using nonempty reusable caller storage; return bytes written.
/// Both streams and the buffer are borrowed through completion/cancellation cleanup; neither stream is closed.
template <ReadStream R, WriteStream W>
Task<std::size_t> copy(R &source, W &destination, std::span<std::byte> buffer)
{
  if (buffer.empty()) {
    co_await fail(std::make_error_code(std::errc::invalid_argument));
  }

  std::size_t total = 0;

  while (auto received = co_await source.read(buffer)) {
    detail::require(received <= buffer.size());
    if (received > (std::numeric_limits<std::size_t>::max)() - total) {
      co_await fail(std::errc::value_too_large);
    }

    co_await destination.write_all(buffer.first(received));
    total += received;
  }

  co_return total;
}

} // namespace stream
} // namespace weave
