#include <weave>
#include <cstdio>

static weave::Task<void> fetch(std::string url)
{
  auto response = co_await weave::timeout(std::chrono::seconds(10), weave::http::get(std::move(url)));

  auto protocol = response.version == weave::http::Version::http2 ? "HTTP/2" : "HTTP/1.1";
  WEAVE_LOG_INFO("{} {}", protocol, response.status);
  std::fwrite(response.body.data(), 1, response.body.size(), stdout);
}

int main(int argc, char **argv)
{
  return weave::run_main(fetch(argc > 1 ? argv[1] : "http://127.0.0.1:8080/hello"));
}
