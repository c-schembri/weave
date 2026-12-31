#include <weave/main.hpp>
#include <weave/http.hpp>

static weave::Task<weave::http::Response> hello(weave::http::Request &request)
{
  if (auto name = request.param("name")) {
    co_return weave::http::text("Hello, " + std::string(*name) + "\n");
  }
  co_return weave::http::text("Hello from Weave\n");
}

int main()
{
  weave::http::Router router;
  if (!router.get("/hello", hello) || !router.get("/hello/:name", hello)) {
    return 1;
  }

  return weave::run_main(weave::http::serve("127.0.0.1", 8080, std::move(router)));
}
