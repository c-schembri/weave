#include <weave/tls.hpp>

namespace weave {

template class TlsStream<TcpStream>;

namespace tls {

template Task<TlsStream<TcpStream>> client(TcpStream, TlsContext, std::string, TlsHandshakeOptions);
template Task<TlsStream<TcpStream>> client(TcpStream, TlsContext, std::string, TlsSession, TlsHandshakeOptions);
template Task<TlsStream<TcpStream>> server(TcpStream, TlsContext, TlsHandshakeOptions);

Task<TlsStream<TcpStream>> connect(TlsContext context, std::string host, u16 port, TlsHandshakeOptions options)
{
  auto transport = co_await tcp::connect(host, port);
  co_return co_await client(std::move(transport), std::move(context), std::move(host), options);
}

Task<TlsStream<TcpStream>> connect(
  TlsContext context,
  std::string host,
  u16 port,
  TlsSession session,
  TlsHandshakeOptions options)
{
  auto transport = co_await tcp::connect(host, port);
  co_return co_await client(std::move(transport), std::move(context), std::move(host), std::move(session), options);
}

} // namespace tls
} // namespace weave
