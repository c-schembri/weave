#include <weave/http.hpp>
#include <cstdio>

static weave::Task<weave::http::Response> hello(weave::http::Request &request)
{
  if (auto name = request.param("name")) {
    co_return weave::http::text("Hello, " + std::string(*name) + "\n");
  }
  co_return weave::http::text("Hello from Weave\n");
}

int main()
{
  auto ctx = weave::Context::create();
  if (!ctx) {
    return 1;
  }

  weave::http::Router router;
  if (!router.get("/hello", hello) || !router.get("/hello/:name", hello)) {
    return 1;
  }

  auto result = ctx->run(weave::http::serve("127.0.0.1", 8080, std::move(router)));
  if (!result) {
    std::fprintf(stderr, "HTTP server: %s\n", result.error().message().c_str());
    return 1;
  }
}
