#include <weave/http.hpp>
#include <weave/timer.hpp>
#include <cstdio>

int main(int argc, char **argv)
{
  auto ctx = weave::Context::create();
  if (!ctx) {
    return 1;
  }

  const char *url = argc > 1 ? argv[1] : "http://127.0.0.1:8080/hello";
  auto response = ctx->run(weave::timeout(std::chrono::seconds(10), weave::http::get(url)));
  if (!response) {
    std::fprintf(stderr, "HTTP request: %s\n", response.error().message().c_str());
    return 1;
  }

  auto protocol = response->version == weave::http::Version::http2 ? "HTTP/2" : "HTTP/1.1";
  std::printf("%s %d\n", protocol, response->status);
  std::fwrite(response->body.data(), 1, response->body.size(), stdout);
}
