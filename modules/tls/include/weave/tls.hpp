#pragma once

#include <weave/tls/context.hpp>
#include <weave/tls/stream.hpp>
#include <weave/tcp.hpp>

namespace weave {

// Nearly every program uses TLS over TCP, so the library compiles it once.
extern template class TlsStream<TcpStream>;

namespace tls {

extern template Task<TlsStream<TcpStream>> client(TcpStream, TlsContext, std::string, TlsHandshakeOptions);
extern template Task<TlsStream<TcpStream>> client(TcpStream, TlsContext, std::string, TlsSession, TlsHandshakeOptions);
extern template Task<TlsStream<TcpStream>> server(TcpStream, TlsContext, TlsHandshakeOptions);

/// Own credentials, host and policy; resolve/connect TCP on the active Context, then verify TLS.
/// Copies lvalue strings and moves rvalues. The handshake timeout does not bound TCP/DNS setup.
Task<TlsStream<TcpStream>> connect(TlsContext context, std::string host, u16 port, TlsHandshakeOptions options = {});

/// Own host, credentials and one-shot session offer; connect TCP, then attempt policy-bound TLS resumption.
/// Handshake timeout excludes TCP/DNS setup. Borrowed state inside credentials remains caller-owned.
Task<TlsStream<TcpStream>> connect(
  TlsContext context,
  std::string host,
  u16 port,
  TlsSession session,
  TlsHandshakeOptions options = {});

} // namespace tls
} // namespace weave
