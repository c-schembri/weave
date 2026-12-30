# UDP

Send and receive datagrams. Include `<weave/udp.hpp>` and link `weave::udp`.

UDP can lose, repeat or reorder packets, and doesn't encrypt them. Weave doesn't change that.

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

- Port 0 picks a free port. Read it with `local_endpoint()`.
- An empty packet is valid. It doesn't mean the connection ended.
- If a packet is bigger than your buffer, the receive fails with `std::errc::message_size` and the packet
  is lost.
- One packet holds at most 65,527 bytes, and often less in practice. Weave never splits packets.

### Talk To One Peer

Call `socket.connect(peer)` and check its result. Then use `send` and `receive` without an address. This
only selects the peer; nothing is sent. To change peers, bind a new socket.

### IPv6, Broadcast And Multicast

| Task | How |
| --- | --- |
| Accept IPv4 and IPv6 | Bind the IPv6 wildcard with `{.ipv6_only = false}` |
| Send IPv4 broadcasts | Bind with `{.broadcast = true}` |
| Join or leave a multicast group | `join_multicast(group)` and `leave_multicast(group)`, while the socket is idle and not connected |

## Batches

Batches are faster when many packets are waiting:

```cpp
std::array<std::byte, 1500> first, second;
weave::udp::ReceiveSlot slots[]{{first}, {second}};
auto batch = co_await socket.receive_batch(slots);
for (auto &slot : std::span(slots).first(batch.count)) {
  co_await socket.send_to(slot.packet.sender, slot.buffer.first(slot.packet.size));
}
if (batch.error) {
  co_await weave::fail(batch.error);
}
```

- A batch waits for one packet, then takes whatever else is ready, up to 64. It never waits to fill up.
- `batch.count` packets succeeded, even if `batch.error` is set. Handle those first, and never resend them.
- A low count without an error is normal.
- `send_batch` works the same way with `SendSlot{destination, buffer}`.
- Batches need a socket that isn't connected.

On Linux, batches use fewer system calls. That helps most when sending equal-sized packets to one peer.
Windows handles packets one at a time.

On Linux a batch can read ahead. The next receive returns those packets first, and `connect` fails with
`operation_in_progress` until they have been read.

### Experimental Linux Multishot

Bind with `{.multishot = true}` to use io_uring multishot receives for batches of 16 or more. It adds
about 1 MiB of buffers per Context and falls back to normal batches when unavailable.
[Measurements](benchmarks/README.md) showed no consistent gain, so leave it off unless your own tests show
one.

## Lifetime And Cancellation

- Keep the socket, buffers, slots and Context alive until every operation finishes, including cancelled
  ones.
- Give overlapping operations separate buffers. They can finish in any order.
- To stop one operation, cancel its task or use `weave::timeout`. `cancel()` stops everything running on
  the socket.
- `close()` fails with `operation_in_progress` while operations are running.
- Use the socket only from its own Context, or tasks in the same work-stealing Runtime.
