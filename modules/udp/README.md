# UDP

Include `<weave/udp.hpp>` and link `weave::udp`. Only IO and Core are required.
UDP sends whole datagrams, without delivery, ordering, retransmission or security guarantees.

## Echo One Packet

```cpp
#include <weave/udp.hpp>
#include <array>

weave::Task<void> echo_once()
{
  auto socket = co_await weave::udp::bind("127.0.0.1", 9000);
  std::array<std::byte, 2048> buffer;
  auto packet = co_await socket.receive_from(buffer);
  co_await socket.send_to(packet.sender, std::span(buffer).first(packet.size));
}
```

Run the Task on a Context or Runtime. Lazy bind requires an active Context at execution;
the numeric literal is borrowed until setup finishes. Alternatively pass an owning
`Endpoint`. For synchronous setup use `udp::bind(*ctx, endpoint)` and check the Result.
Port zero selects an ephemeral port; `local_endpoint()` reports it.

- For a single peer, bind first, then check `socket.connect(peer)` synchronously.
  This selects a peer without a handshake. Use `send(buffer)` and `receive(buffer)`
  instead of addressed operations. Bind a new socket to change peers.
- IPv6 binds default to v6-only. Use `{.ipv6_only = false}` on an IPv6 wildcard
  bind for dual stack. IPv4 senders appear as IPv4-mapped IPv6 endpoints.
- To send IPv4 broadcasts opt in with `{.broadcast = true}`. Check synchronous
  `join_multicast(group)` and `leave_multicast(group)` on an idle, unconnected socket.
  IPv4 uses the default interface; IPv6 uses the group's scope ID or the default.
  No port sharing or automatic multicast subscription is implied.
- Zero bytes is a valid packet, not EOF. Even a zero-capacity receive consumes a packet.
  A truncated receive fails with `std::errc::message_size`; discard the buffer.
  Sends never split a packet. The IP family and network path can impose smaller limits
  than the 65,527-byte UDP payload ceiling (jumbograms are unsupported).

## Batching

```cpp
std::array<std::byte, 1500> first, second;
weave::udp::ReceiveSlot slots[]{{first}, {second}};
auto batch = co_await socket.receive_batch(slots);
for (auto &slot : std::span(slots).first(batch.count))
  co_await socket.send_to(slot.packet.sender, slot.buffer.first(slot.packet.size));
if (batch.error)
  co_await weave::fail(batch.error);
```

On an unconnected socket, supply a nonempty span of `ReceiveSlot` or
`SendSlot{destination, buffer}` to `receive_batch` or `send_batch`. Wait for the
first transfer, then stop at would-block or 64 total datagrams. A batch never
waits to fill. Linux uses groups of up to eight slots with `sendmmsg` and
`recvmmsg`. Single slots, overlapping receives and Windows use scalar calls.

When a send group contains equal-sized, nonempty packets for one endpoint
and fits in a single UDP payload, Linux can use `UDP_SEGMENT` instead.
Weave passes the original buffers to one `sendmsg` with a per-send segment
size. The peer still receives separate datagrams. Weave does not reorder
slots, wait for more packets, or change socket-wide settings. Mixed groups
and routes that reject segmentation use ordinary vector sends. This
optimization does not apply to `send`, `send_to` or `receive_batch`.

With `ContextOptions::skip_successful_completions` enabled, Linux normally
includes the first packet in the nonblocking vector. On would-block it submits
one pending transfer to the owning io_uring, then drains ready packets. At
the inline fairness limit or with skipping disabled, the first packet uses
the ordinary single-packet path. Windows can skip IOCP notification for
synchronous success when the provider permits it.

Before any progress, errors fail the Task. Otherwise `count` is the completed prefix
and `error` reports any observed later failure. Cancellation is checked between
native calls, not between packets in one syscall. Process that prefix first.
Never resend it. An empty error with a short count is normal.

A truncated datagram is consumed but not counted. Discard buffer contents
outside the completed prefix; only the prefix gets new packet metadata.
Linux retains later packets already dequeued by a vector or multishot receive.
The next `receive_from` or `receive_batch` drains those first. An idle move
transfers them; `connect` returns `operation_in_progress` until drained, and
`close` discards them. Serialize reads when packet order matters.

Vector receives write directly into independent caller buffers. Each thread
that uses them lazily reserves about 512 KiB of reusable overflow storage.
Only after truncation or a sender error does a socket take ownership of
that storage to retain subsequent packets. If allocation fails, Weave uses
scalar receives instead.

### Experimental Linux Multishot

```cpp
auto socket = co_await weave::udp::bind("127.0.0.1", 9000, {.multishot = true});
```

With at least 16 receive slots, this requests one io_uring multishot receive
for up to 16 datagrams. The first completion triggers a stop, not a wait for
the remaining slots. Weave drains the native request and any cancellation
before returning, copying complete packets into the supplied slots. There is
no background receive between calls.

The owning Context allocates one reusable group of 16 full-size buffers
(about 1 MiB) on first use. Smaller batches, other readers while the group
is busy, Windows, and unsupported Linux builds or kernels fall back to
ordinary batching. Multishot-enabled sockets use scalar receive tails on
fallback rather than reserving a second overflow buffer.

The [loopback measurements](benchmarks/README.md) did not show a consistent
advantage over ordinary batching. Leave this off unless your workload benefits.

## Ownership And Cancellation

Keep the Context, socket, slots and payload storage alive and stable until all Tasks
finish, including deferred Tasks and cancellation cleanup. Overlapping transfers
need independent writable buffers. Do not assume completion order. Serialize
configuration, close, moves and destruction with users. Executing I/O outside the
owner or its compatible work-stealing domain is a contract violation.

Use Task cancellation or `weave::timeout` to stop one transfer. Synchronous
`cancel()` targets currently outstanding native operations, not future submissions.
It does not join Tasks or undo sent datagrams. Join borrowers before releasing storage.
`close()` returns `operation_in_progress` while transfers are active.

## Performance Priorities

The [32-client comparison](benchmarks/README.md#linux-mixed-clients) is
the reference for mixed traffic. At the highest target, Weave delivered
292,375 validated echoes/s versus Asio's 266,187, with 20.47% versus 29.25%
median loss. Both missed the target. P99 varied too much to claim a consistent
latency advantage. Do not extrapolate the much larger single-peer segmentation
gain to a server sending different payloads to many clients.

Next steps, not current API commitments:

1. **Profile mixed traffic.** Measure endpoint conversion and batch preparation
   before changing either. Compare against the same workload and pinned Asio,
   keeping socket buffers fixed. Track actual offers, per-client delivery,
   loss, CPU per echo and P99 together.
2. **Keep Linux GRO experimental.** The [receive probe](benchmarks/README.md#linux-gro-probe)
   needed 132 instead of 1,024 reads for segmented sends, but saved no reads
   for ordinary single-peer or mixed traffic. Test across physical hosts
   before considering an opt-in. A prototype must split using the reported
   segment size, handle a shorter final packet, reject truncated control
   data and retain unread packets across slot limits and cancellation.
   Measure end-to-end benefit, not just syscall counts.
3. **Measure multicore scaling.** Compare one worker per physical server
   core at 1/2/4/8/16/32 cores with fixed, separate client cores. Record
   unsupported counts and client saturation explicitly. Verify distribution
   across workers and per-peer behavior before recommending a socket layout.
