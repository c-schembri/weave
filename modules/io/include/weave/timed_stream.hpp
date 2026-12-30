#pragma once

#include <weave/stream.hpp>
#include <weave/timer.hpp>

namespace weave {

/// Per-operation budgets starting at execution. Zero disables a timer; negative means already due.
struct StreamTimeouts {
  std::chrono::milliseconds read{};
  std::chrono::milliseconds write{};
};

/// Borrow a duplex stream, preserving its execution and concurrency requirements. Each lazy operation
/// snapshots its budget at construction. Keep the stream and buffers alive through cancellation drain.
/// Timeout can follow partial transfer; it does not rewind, retry or close the underlying stream.
template <DuplexStream S>
struct TimedStream {
  S &stream;
  StreamTimeouts timeouts;

  /// Read once with the read budget. Zero bytes indicates EOF.
  Task<std::size_t> read(std::span<std::byte> buffer) const
  {
    return bounded(timeouts.read, stream.read(buffer));
  }

  /// Fill the buffer with one shared read budget, including all short reads.
  Task<void> read_exactly(std::span<std::byte> buffer) const
  {
    if constexpr (requires {
                    { stream.read_exactly(buffer) } -> std::same_as<Task<void>>;
                  }) {
      return bounded(timeouts.read, stream.read_exactly(buffer));
    } else {
      return bounded(timeouts.read, weave::stream::read_exactly(stream, buffer));
    }
  }

  /// Write the complete buffer with one write budget.
  Task<void> write_all(std::span<const std::byte> buffer) const
  {
    return bounded(timeouts.write, stream.write_all(buffer));
  }

  /// Forward synchronous cancellation; pending work must still drain.
  Result<void> cancel() const
    requires CancellableStream<S>
  {
    return stream.cancel();
  }

  /// Close the borrowed stream under its normal synchronous close contract.
  Result<void> close() const
    requires CancellableStream<S>
  {
    return stream.close();
  }

private:
  template <class T>
  static Task<T> bounded(std::chrono::milliseconds budget, Task<T> operation)
  {
    if (budget.count() == 0) {
      return operation;
    }
    return timeout(budget, std::move(operation));
  }
};

} // namespace weave
