#include "tls_certificates.hpp"
#include <weave/http.hpp>
#include <weave/timer.hpp>
#include <chrono>
#include <algorithm>
#include <iostream>

using namespace weave;
using namespace std::chrono_literals;

namespace {

Task<void> download(http::ClientOptions options)
{
  auto version = options.version;
  auto client = co_await http::Client::create(std::move(options));
  auto stream = co_await client.open("/download?q=1");
  auto &head = stream.response();
  if (head.status != 201 || head.version != version || std::ranges::count_if(head.headers, [](const auto &field) {
        return field.name == "set-cookie" || field.name == "Set-Cookie";
      }) != 2) {
    co_await fail(std::errc::protocol_error);
  }

  std::array<std::byte, 8171> chunk;
  std::size_t offset = 0;
  while (auto n = co_await stream.read(chunk)) {
    for (auto byte : std::span(chunk).first(n)) {
      if (byte != static_cast<std::byte>("a\0z"[offset++ % 3])) {
        co_await fail(std::errc::protocol_error);
      }
    }
  }
  if (offset != 150000) {
    co_await fail(std::errc::protocol_error);
  }
  co_await client.close();
}

Task<void> upload(TcpListener &listener, http::ServerOptions options)
{
  auto socket = co_await listener.accept();
  auto version = options.version;
  co_await http::serve_connection(
    std::move(socket),
    [version](http::Request &request) -> Task<http::Response> {
      if (request.version != version || request.target != "/echo" || request.method != "POST") {
        co_await fail(std::errc::protocol_error);
      }
      auto parts = co_await http::read_multipart(request);
      if (parts.size() != 1 || parts.front().name != "upload" || parts.front().filename != "test.bin") {
        co_await fail(std::errc::protocol_error);
      }
      co_return http::text(std::move(parts.front().data));
    },
    std::move(options));
}

} // namespace

int main(int argc, char **argv)
{
  if (argc != 3) {
    return 1;
  }
  auto ctx = Context::create();
  if (!ctx) {
    return 1;
  }
  auto listener = tcp::listen(*ctx, "127.0.0.1", 0);
  if (!listener) {
    return 1;
  }
  fixture::Certificates cert;
  http::ClientOptions client;
  http::ServerOptions server;
  server.stream_requests = true;
  server.version = client.version = std::string_view(argv[2]) == "2" ? http::Version::http2 : http::Version::http1;
  if (std::string_view(argv[1]) == "https") {
    std::vector<std::string> alpn{client.version == http::Version::http2 ? "h2" : "http/1.1"};
    auto trust = TlsContext::client({.ca_file = cert.ca, .alpn = alpn});
    auto identity = TlsContext::server(
      {.certificate_file = cert.leaf, .private_key_file = cert.private_key, .alpn = alpn});
    if (!identity || !trust) {
      return 1;
    }
    client.tls = *trust;
    server.tls = *identity;
  }
  std::cout << cert.directory.string() << '\n' << listener->local_port() << std::endl;
  u16 port;
  if (!(std::cin >> port) || !port) {
    return 1;
  }
  client.base_url = std::string(argv[1]) + "://127.0.0.1:" + std::to_string(port);
  auto result = ctx->run(timeout(6s, download(std::move(client))));
  if (!result) {
    std::cerr << "download: " << result.error().message() << '\n';
    return 1;
  }
  std::cout << "ready" << std::endl;
  auto served = ctx->run(timeout(6s, upload(*listener, std::move(server))));
  if (!served) {
    std::cerr << "upload: " << served.error().message() << '\n';
  }
  return served ? 0 : 1;
}
