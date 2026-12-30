#include <weave/http.hpp>
#include <weave/timer.hpp>
#include "tls_certificates.hpp"
#include <curl/curl.h>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string_view>
#include <charconv>
#include <vector>
#ifdef _WIN32
#include "benchmark_affinity.hpp"
#endif

using namespace weave;
using namespace std::chrono_literals;

namespace {

std::size_t warmup = 32;
std::size_t iterations = 500;
std::string payload = "0123456789abcdef0123456789abcdef";
bool streaming = false;

struct Consumer {
  std::size_t offset = 0;

  bool accept(const void *data, std::size_t count)
  {
    if (count > payload.size() - offset || std::memcmp(data, payload.data() + offset, count) != 0) {
      return false;
    }
    offset += count;
    return true;
  }
};

struct Measurement {
  using Clock = std::chrono::steady_clock;
  Clock::time_point start;
  std::vector<double> latency = std::vector<double>(iterations);

  void record(std::size_t i, Clock::time_point before)
  {
    if (i < warmup) {
      return;
    }
    if (i == warmup) {
      start = before;
    }
    latency[i - warmup] = std::chrono::duration<double, std::micro>(Clock::now() - before).count();
  }

  void report(std::size_t width = 1)
  {
    auto elapsed = std::chrono::duration<double>(Clock::now() - start).count();
    std::ranges::sort(latency);
    std::printf(
      "%.2f %.2f %.2f\n",
      iterations * width / elapsed,
      latency[iterations / 2 - 1],
      latency[iterations * 99 / 100 - 1]);
  }
};

Task<void> handle(TcpStream connection, http::Version version, const std::optional<TlsContext> &credentials)
{
  std::size_t count = 0;
  http::ServerOptions options;
  options.tls = credentials;
  options.version = version;
  co_await http::serve_connection(
    std::move(connection),
    [&](http::Request &request) -> Task<http::Response> {
      if (request.method != "GET" || request.target != "/bench" || request.version != version) {
        co_await fail(std::errc::protocol_error);
      }
      ++count;
      if (streaming) {
        auto response = http::text("");
        response.source = [offset = std::size_t{}](std::span<std::byte> buffer) mutable -> Task<std::size_t> {
          auto n = std::min(buffer.size(), payload.size() - offset);
          std::memcpy(buffer.data(), payload.data() + offset, n);
          offset += n;
          co_return n;
        };
        co_return response;
      }
      co_return http::text(std::string(payload));
    },
    options);
  if (count != warmup + iterations) {
    co_await fail(std::errc::protocol_error);
  }
}

Task<void> serve(
  TcpListener &listener,
  http::Version version,
  std::size_t connections,
  const std::optional<TlsContext> &credentials)
{
  co_await scope([&](TaskScope &group) -> Task<void> {
    for (std::size_t i = 0; i < connections; ++i) {
      auto socket = co_await listener.accept({.no_delay = true});
      auto job = group.spawn(handle(std::move(socket), version, credentials));
      if (!job) {
        co_await fail(job.error());
      }
    }
  });
}

Task<void> measure_weave(std::string url, http::Version version, const std::optional<TlsContext> &credentials)
{
  http::ClientOptions options;
  options.base_url = std::move(url);
  options.version = version;
  options.tls = credentials;
  auto client = co_await http::Client::create(std::move(options));
  Measurement result;
  for (std::size_t i = 0; i < warmup + iterations; ++i) {
    auto start = Measurement::Clock::now();
    http::Request request;
    request.target = "/bench";
    request.headers.push_back({"accept", "*/*"});
    Consumer consumer;
    if (streaming) {
      request.sink = [&](std::span<const std::byte> bytes) -> Task<void> {
        if (!consumer.accept(bytes.data(), bytes.size())) {
          co_await fail(std::errc::protocol_error);
        }
        co_return;
      };
    }
    auto response = co_await client.request(std::move(request));
    bool valid = streaming ? response.body.empty() && consumer.offset == payload.size() : response.body == payload;
    if (response.status != 200 || response.version != version || !valid) {
      co_await fail(std::errc::protocol_error);
    }
    result.record(i, start);
  }
  result.report();
  co_await client.close();
}

constexpr std::size_t width = 16;

Task<void> batch_weave(std::string url)
{
  http::ClientOptions options;
  options.base_url = std::move(url);
  options.version = http::Version::http2;
  auto client = co_await http::Client::create(std::move(options));
  Measurement result;
  for (std::size_t i = 0; i < warmup + iterations; ++i) {
    auto start = Measurement::Clock::now();
    std::vector<http::Request> requests(width);
    for (auto &request : requests) {
      request.target = "/bench";
      request.headers.push_back({"accept", "*/*"});
    }
    auto responses = co_await client.batch(std::move(requests));
    if (responses.size() != width) {
      co_await fail(std::errc::protocol_error);
    }
    for (auto &response : responses) {
      if (response.status != 200 || response.version != http::Version::http2 || response.body != payload) {
        co_await fail(std::errc::protocol_error);
      }
    }
    result.record(i, start);
  }
  result.report(width);
  co_await client.close();
}

std::size_t append(char *data, std::size_t size, std::size_t count, void *opaque)
{
  auto bytes = size * count;
  if (streaming) {
    return static_cast<Consumer *>(opaque)->accept(data, bytes) ? bytes : 0;
  }
  static_cast<std::string *>(opaque)->append(data, bytes);
  return bytes;
}

int measure_curl(const std::string &url, http::Version version, const char *ca)
{
  if (curl_global_init(CURL_GLOBAL_DEFAULT)) {
    return 1;
  }
  std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(), curl_easy_cleanup);
  auto *easy = curl.get();
  auto mode = version == http::Version::http1 ? CURL_HTTP_VERSION_1_1
                                              : (ca ? CURL_HTTP_VERSION_2TLS : CURL_HTTP_VERSION_2_PRIOR_KNOWLEDGE);
  auto expected = version == http::Version::http2 ? CURL_HTTP_VERSION_2_0 : CURL_HTTP_VERSION_1_1;
  if (!easy || (ca && curl_easy_setopt(easy, CURLOPT_CAINFO, ca)) || curl_easy_setopt(easy, CURLOPT_URL, url.c_str()) ||
    curl_easy_setopt(easy, CURLOPT_PROXY, "") ||
    curl_easy_setopt(easy, CURLOPT_HTTP_VERSION, static_cast<long>(mode)) ||
    curl_easy_setopt(easy, CURLOPT_TIMEOUT_MS, 3000L) || curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, append)) {
    return 1;
  }
  Measurement result;
  for (std::size_t i = 0; i < warmup + iterations; ++i) {
    auto start = Measurement::Clock::now();
    std::string body;
    Consumer consumer;
    void *output = streaming ? static_cast<void *>(&consumer) : static_cast<void *>(&body);
    long status = 0;
    long actual = 0;
    if (curl_easy_setopt(easy, CURLOPT_WRITEDATA, output) || curl_easy_perform(easy) ||
      curl_easy_getinfo(easy, CURLINFO_RESPONSE_CODE, &status) ||
      curl_easy_getinfo(easy, CURLINFO_HTTP_VERSION, &actual) || status != 200 || actual != expected ||
      (streaming ? consumer.offset != payload.size() : body != payload)) {
      return 1;
    }
    result.record(i, start);
  }
  result.report();
  curl.reset();
  curl_global_cleanup();
  return 0;
}

int batch_curl(const std::string &url)
{
  if (curl_global_init(CURL_GLOBAL_DEFAULT)) {
    return 1;
  }

  struct Cleanup {
    ~Cleanup()
    {
      curl_global_cleanup();
    }
  } cleanup;

  std::vector<std::string> bodies(width);
  std::vector<std::unique_ptr<CURL, decltype(&curl_easy_cleanup)>> handles;
  std::unique_ptr<CURLM, decltype(&curl_multi_cleanup)> multi(curl_multi_init(), curl_multi_cleanup);
  auto pool = multi.get();
  if (!pool || curl_multi_setopt(pool, CURLMOPT_MAX_HOST_CONNECTIONS, 1L) ||
    curl_multi_setopt(pool, CURLMOPT_PIPELINING, long(CURLPIPE_MULTIPLEX))) {
    return 1;
  }
  for (auto &body : bodies) {
    auto easy = curl_easy_init();
    handles.emplace_back(easy, curl_easy_cleanup);
    if (!easy || curl_easy_setopt(easy, CURLOPT_URL, url.c_str()) || curl_easy_setopt(easy, CURLOPT_PROXY, "") ||
      curl_easy_setopt(easy, CURLOPT_HTTP_VERSION, long(CURL_HTTP_VERSION_2_PRIOR_KNOWLEDGE)) ||
      curl_easy_setopt(easy, CURLOPT_PIPEWAIT, 1L) || curl_easy_setopt(easy, CURLOPT_TIMEOUT_MS, 3000L) ||
      curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, append) || curl_easy_setopt(easy, CURLOPT_WRITEDATA, &body)) {
      return 1;
    }
  }
  Measurement result;
  for (std::size_t i = 0; i < warmup + iterations; ++i) {
    auto start = Measurement::Clock::now();
    for (auto &easy : handles) {
      if (curl_multi_add_handle(pool, easy.get())) {
        return 1;
      }
    }
    int running = 0;
    do {
      if (curl_multi_perform(pool, &running)) {
        return 1;
      }
      if (running && curl_multi_poll(pool, nullptr, 0, 3000, nullptr)) {
        return 1;
      }
    } while (running);
    int queued = 0;
    std::size_t done = 0;
    while (auto message = curl_multi_info_read(pool, &queued)) {
      long status = 0, actual = 0;
      auto easy = message->easy_handle;
      if (message->msg != CURLMSG_DONE || message->data.result ||
        curl_easy_getinfo(easy, CURLINFO_RESPONSE_CODE, &status) ||
        curl_easy_getinfo(easy, CURLINFO_HTTP_VERSION, &actual) || status != 200 || actual != CURL_HTTP_VERSION_2_0 ||
        curl_multi_remove_handle(pool, easy)) {
        return 1;
      }
      ++done;
    }
    if (done != width) {
      return 1;
    }
    for (auto &body : bodies) {
      if (body != payload) {
        return 1;
      }
      body.clear();
    }
    result.record(i, start);
  }
  result.report(width);
  return 0;
}

bool number(std::string_view text, std::size_t &out, std::size_t maximum = 1000000)
{
  auto last = text.data() + text.size();
  auto result = std::from_chars(text.data(), last, out);
  return result.ec == std::errc{} && result.ptr == last && out > 0 && out <= maximum;
}

} // namespace

int main(int argc, char **argv)
{
  if (argc < 3) {
    return 1;
  }
  std::string_view role = argv[1];
#ifdef _WIN32
  if (role == "masks" && argc == 4) {
    std::size_t servers, clients;
    if (!number(argv[2], servers) || !number(argv[3], clients)) {
      return 1;
    }
    const auto topology = experiment::cpu_topology();
    auto masks = experiment::partition_scaling_cpus(topology.cores, topology.allowed, servers, clients);
    std::printf(
      "%llu %llu\n",
      static_cast<unsigned long long>(masks.peer),
      static_cast<unsigned long long>(masks.client));
    return 0;
  }
#endif
  if (std::string_view(argv[2]) != "1" && std::string_view(argv[2]) != "2") {
    return 1;
  }
  auto version = std::string_view(argv[2]) == "2" ? http::Version::http2 : http::Version::http1;
  std::size_t connections = 1;
  if (argc == 9 && std::string_view(argv[8]) == "stream") {
    streaming = true;
    --argc;
  }
  if (argc == 6 || argc == 8) {
    if (!number(argv[4], warmup) || !number(argv[5], iterations) || iterations < 100 ||
      (role == "server" && (!number(argv[3], connections) || connections > 256))) {
      return 1;
    }
  } else if (argc != (role == "server" ? 3 : 4)) {
    return 1;
  }
  // Extended transfer cases pass the byte count and either "-" (TCP),
  // "tls" (generate a fixture), or the local peer's CA certificate path.
  const char *ca = nullptr;
  std::optional<fixture::Certificates> files;
  std::optional<TlsContext> credentials;
  if (argc == 8) {
    std::size_t size;
    if (!number(argv[6], size, 4 * 1024 * 1024) || (role != "server" && role != "client" && role != "curl")) {
      return 1;
    }
    while (payload.size() < size) {
      payload.append(payload);
    }
    payload.resize(size);
    if (std::string_view(argv[7]) != "-") {
      std::vector<std::string> alpn{version == http::Version::http2 ? "h2" : "http/1.1"};
      if (role == "server") {
        files.emplace();
        auto identity = TlsContext::server(
          {.certificate_file = files->leaf, .private_key_file = files->private_key, .alpn = alpn});
        if (!identity) {
          return 1;
        }
        credentials.emplace(std::move(*identity));
      } else {
        ca = argv[7];
        if (role == "client") {
          auto trust = TlsContext::client({.ca_file = ca, .alpn = alpn});
          if (!trust) {
            return 1;
          }
          credentials.emplace(std::move(*trust));
        }
      }
    }
  }
  const char *origin = ca ? "https://127.0.0.1:" : "http://127.0.0.1:";
  if (role == "multi" && version == http::Version::http2) {
    return batch_curl(std::string("http://127.0.0.1:") + argv[3] + "/bench");
  }
  if (role == "curl") {
    return measure_curl(std::string(origin) + argv[3] + "/bench", version, ca);
  }

  auto ctx = Context::create();
  if (!ctx) {
    return 1;
  }
  Result<void> outcome;
  if (role == "server") {
    auto listener = tcp::listen(*ctx, "127.0.0.1", 0);
    if (!listener) {
      return 1;
    }
    std::printf("%u\n", static_cast<unsigned>(listener->local_port()));
    if (files) {
      std::printf("%s\n", files->ca.c_str());
    }
    std::fflush(stdout);
    outcome = ctx->run(timeout(30s, serve(*listener, version, connections, credentials)));
  } else if (role == "batch" && version == http::Version::http2) {
    outcome = ctx->run(timeout(25s, batch_weave(std::string("http://127.0.0.1:") + argv[3])));
  } else if (role == "client") {
    outcome = ctx->run(timeout(25s, measure_weave(std::string(origin) + argv[3], version, credentials)));
  } else {
    return 1;
  }
#if defined(WEAVE_PROFILE_RUNTIME)
  const auto &io = ctx->metrics();
  const auto &frames = weave::detail::frame_metrics;
  std::fprintf(
    stderr,
    "%s h%s: reads=%llu writes=%llu packets=%llu frames=%llu heap_frames=%llu submit_ns=%llu write_ns=%llu\n",
    argv[1],
    argv[2],
    io.read_calls,
    io.write_calls,
    io.completed,
    frames.allocations,
    frames.heap_allocations,
    io.submission_ns,
    io.write_submission_ns);
#endif
  if (!outcome) {
    std::fprintf(stderr, "%s\n", outcome.error().message().c_str());
  }
  return outcome ? 0 : 1;
}
