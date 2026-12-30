#include "client.hpp"

namespace live {

static weave::Task<void> standalone(redis::Options plain, redis::Options tls)
{
  const std::array protocols{redis::Protocol::resp2, redis::Protocol::resp3};
  for (auto protocol : protocols) {
    plain.protocol = protocol;
    tls.protocol = protocol;
    co_await commands(plain);
    co_await subscriptions(plain);
    co_await pooling(plain);
    co_await commands(tls);
    co_await subscriptions(tls);
    co_await pooling(tls);
  }
  tls.password = "wrong-fixture-password";
  auto rejected = co_await weave::as_result(redis::connect(tls));
  verify(!rejected && rejected.error() == redis::ClientError::server_error, "wrong native ACL password rejected");
  tls.password = data_password;
  auto untrusted_policy = weave::TlsContext::client();
  if (!untrusted_policy) {
    co_await weave::fail(untrusted_policy.error());
  }
  tls.tls = *untrusted_policy;
  auto untrusted = co_await weave::as_result(redis::connect(tls));
  verify(
    !untrusted && untrusted.error() == weave::TlsError::certificate_verification,
    "private fixture CA is not implicitly trusted");
  plain.password = data_password;
  auto insecure = co_await weave::as_result(redis::connect(plain));
  verify(!insecure && insecure.error() == redis::ClientError::tls_required, "password never sent on plaintext");
}

static weave::Result<void> drive(weave::Task<void> task, std::string_view driver)
{
  if (driver == "context") {
    auto context = weave::Context::create();
    if (!context) {
      return std::unexpected(context.error());
    }
    return context->run(weave::timeout(60s, std::move(task)));
  }
#if defined(WEAVE_REDIS_TEST_RUNTIME)
  return drive_runtime(std::move(task), driver);
#else
  return std::unexpected(std::make_error_code(std::errc::invalid_argument));
#endif
}

} // namespace live

int main(int argc, char **argv)
{
#if defined(_MSC_VER)
  _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
#endif
  if (argc < 2) {
    return 2;
  }
  const std::string_view mode{argv[1]};
  const auto parse = [&](int index) {
    auto port = weave::parse_port(argv[index]);
    live::verify(port, "runner supplied a valid private port");
    return *port;
  };
  const auto finish = [&](weave::Result<void> result, std::string_view driver) {
    if (!result) {
      std::fprintf(
        stderr,
        "%.*s: %s (%s:%d)\n",
        static_cast<int>(mode.size()),
        mode.data(),
        result.error().message().c_str(),
        result.error().category().name(),
        result.error().value());
      return 1;
    }
    std::printf(
      "{\"mode\":\"%.*s\",\"checks\":%llu,\"driver\":\"%.*s\"}\n",
      static_cast<int>(mode.size()),
      mode.data(),
      static_cast<unsigned long long>(live::checks.load()),
      static_cast<int>(driver.size()),
      driver.data());
    return 0;
  };
  if (mode == "standalone" && argc == 6) {
    weave::redis::Options plain{.port = parse(2), .plaintext = true};
    auto tls = live::secure(parse(3), argv[4]);
    if (!tls) {
      return finish(std::unexpected(tls.error()), argv[5]);
    }
    auto result = live::drive(live::standalone(plain, *tls), argv[5]);
    if (result) {
      const std::array protocols{weave::redis::Protocol::resp2, weave::redis::Protocol::resp3};
      for (auto protocol : protocols) {
        plain.protocol = protocol;
        tls->protocol = protocol;
        live::blocking(plain);
        live::blocking(*tls);
      }
    }
    return finish(std::move(result), argv[5]);
  }
  if (mode == "cluster" && argc == 7) {
    const std::array ports{parse(2), parse(3), parse(4)};
    auto policy = live::secure(ports[0], argv[5]);
    if (!policy) {
      return finish(std::unexpected(policy.error()), argv[6]);
    }
    const std::array protocols{weave::redis::Protocol::resp2, weave::redis::Protocol::resp3};
    for (auto protocol : protocols) {
      policy->protocol = protocol;
      auto result = live::drive(live::cluster(ports, *policy), argv[6]);
      if (!result) {
        return finish(std::move(result), argv[6]);
      }
      live::blocking_cluster({.seeds = {{"127.0.0.1", ports[0]}}, .connection = *policy});
    }
    return finish({}, argv[6]);
  }
  if (mode == "sentinel" && argc == 8) {
    const std::array ports{parse(2), parse(3), parse(4)};
    auto source = live::secure(ports[0], argv[5], true);
    auto data = live::secure(6379, argv[6]);
    if (!source || !data) {
      return finish(std::unexpected(source ? data.error() : source.error()), argv[7]);
    }
    const std::array protocols{weave::redis::Protocol::resp2, weave::redis::Protocol::resp3};
    for (auto protocol : protocols) {
      source->protocol = protocol;
      data->protocol = protocol;
      auto result = live::drive(live::sentinel(ports, *source, *data), argv[7]);
      if (!result) {
        return finish(std::move(result), argv[7]);
      }
      live::blocking_sentinel(
        {.sentinels = {{"127.0.0.1", ports[0]}}, .service = "shipping", .sentinel = *source, .connection = *data});
    }
    return finish({}, argv[7]);
  }
  return 2;
}
