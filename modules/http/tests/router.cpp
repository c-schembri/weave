#include <weave/http.hpp>
#include <weave/timer.hpp>
#include <chrono>
#ifdef WEAVE_HTTP_TEST_JSON
#include <weave/http/json.hpp>
#endif
#include <doctest/doctest.h>

using namespace weave;
using namespace std::chrono_literals;

static Task<http::Response> show(http::Request &request)
{
  auto id = request.param("id");
  if (!id) {
    co_return http::text("missing parameter", 500);
  }
  auto tags = request.query_all("tag");
  REQUIRE(tags.size() == 2);
  if (tags.size() != 2) {
    co_await fail(std::errc::invalid_argument);
  }
  CHECK(tags.front() == "one two");
  CHECK(tags.back() == "three+four");
  CHECK(request.query("tag") == tags.front());
  CHECK(request.query("bare") == "");
  CHECK(request.query("empty") == "");
  CHECK(!request.query("Tag"));
  CHECK(request.path() == "/users/a%2Fb+c");
  co_return http::text(std::string(*id));
}

static Task<http::Response> current(http::Request &request)
{
  CHECK(!request.param("id"));
  co_return http::text("current");
}

static Task<http::Response> create(http::Request &request)
{
  if (http::header(request.headers, "X-Key") != "test") {
    co_return http::text("Unauthorized", 401);
  }
  co_return http::text(std::move(request.body), 201);
}

static Task<http::Response> observe(http::Request &request, http::Handler &next)
{
  auto response = co_await next(request);
  response.headers.push_back({"x-filter", "seen"});
  co_return response;
}

static Task<http::Response> authorize(http::Request &request, http::Handler &next)
{
  if (request.path() == "/private") {
    co_return http::text("Forbidden", 403);
  }
  co_return co_await next(request);
}

static Task<void> serve_router(TcpListener &listener, http::Router router, http::Version version)
{
  auto socket = co_await listener.accept({.no_delay = true});
  http::ServerOptions options;
  options.version = version;
  co_await http::serve_connection(std::move(socket), std::move(router), options);
}

static Task<void> browse(http::ClientOptions options)
{
  auto client = co_await http::Client::create(std::move(options));
  auto user = co_await client.get("/users/a%2Fb+c?t%61g=one+two&tag=three%2Bfour&bare&empty=");
  CHECK(user.body == "a/b+c");
  CHECK(http::header(user.headers, "x-filter") == "seen");

  auto me = co_await client.get("/users/me?foo=42");
  CHECK(me.body == "current");
  auto denied = co_await client.get("/private");
  CHECK(denied.status == 403);
  CHECK(http::header(denied.headers, "x-filter") == "seen");
  auto missing = co_await client.get("/users/");
  CHECK(missing.status == 404);

  auto wrong = co_await client.post("/users/me", "x");
  CHECK(wrong.status == 405);
  CHECK(http::header(wrong.headers, "Allow") == "GET, HEAD");

  http::Request head;
  head.method = "HEAD";
  head.target = "/users/me";
  auto metadata = co_await client.request(std::move(head));
  CHECK(metadata.status == 200);
  CHECK(metadata.body.empty());

  http::Headers headers{{"X-Key", "test"}};
  auto saved = co_await client.post("/users", std::string("a\0b", 3), std::move(headers));
  CHECK(saved.status == 201);
  CHECK(saved.body == std::string("a\0b", 3));
  co_await client.close();
}

TEST_CASE("A router keeps its first registration error and serve reports it before listening")
{
  struct Case {
    void (*setup)(http::Router &);
    std::errc error;
  };

  const Case cases[] = {
    {[](http::Router &router) {
       router.get("/users/:other", current);
     },
      std::errc::file_exists},
    {[](http::Router &router) {
       router.get("/users/:id/:id", current);
     },
      std::errc::invalid_argument},
    {[](http::Router &router) {
       router.add("BAD METHOD", "/users", show);
     },
      std::errc::invalid_argument},
    {[](http::Router &router) {
       router.get("/users?name=x", show);
     },
      std::errc::invalid_argument},
    {[](http::Router &router) {
       router.get("/users/:", show);
     },
      std::errc::invalid_argument},
    {[](http::Router &router) {
       router.use({});
     },
      std::errc::invalid_argument}};

  auto ctx = Context::create();
  REQUIRE(bool(ctx));
  if (!ctx) {
    return;
  }

  for (const auto &item : cases) {
    http::Router router;
    router.get("/users/:id", show);
    CHECK(bool(router.check()));
    item.setup(router);
    // Later registrations neither replace nor clear the first error.
    router.get("/ok", current).get("/ok", current).get("bad", current);
    auto checked = router.check();
    CHECK((!checked && checked.error() == item.error));

    // An address nothing can listen on proves the router is checked first.
    auto served = ctx->run(http::serve("not an address", 0, std::move(router)));
    CHECK((!served && served.error() == item.error));
    CHECK(!router.check());
  }

  http::Router direct;
  direct.get("missing slash", show);
  http::Request request;
  auto handled = ctx->run(direct(request));
  CHECK((!handled && handled.error() == std::errc::invalid_argument));
}

TEST_CASE("Routing, parameters, middleware and POST use the same API over HTTP/1.1 and HTTP/2")
{
  auto ctx = Context::create();
  REQUIRE(bool(ctx));
  if (!ctx) {
    return;
  }

  constexpr http::Version versions[] = {http::Version::http1, http::Version::http2};
  for (auto version : versions) {
    http::Router router;
    router.use(observe);
    router.use(authorize);
    router.get("/users/:id", show);
    router.get("/users/me", current);
    router.post("/users", create);
    router.post("/users/:id", create);
    CHECK(bool(router.check()));

    auto listener = tcp::listen(*ctx, "127.0.0.1", 0);
    REQUIRE(bool(listener));
    if (!listener) {
      return;
    }
    http::ClientOptions options;
    options.base_url = "http://127.0.0.1:" + std::to_string(listener->local_port());
    options.version = version;
    auto pair = when_all(serve_router(*listener, std::move(router), version), browse(std::move(options)));
    auto result = ctx->run(timeout(5s, std::move(pair)));
    if (!result) {
      FAIL_CHECK(result.error().message());
    }
  }
}

static Task<http::Response> refuse(http::Request &request)
{
  if (request.path() == "/refuse") {
    co_await fail(http::status_error(404));
  }
  co_return http::text("unexpected");
}

static Task<http::Response> collapse(http::Request &)
{
  co_return std::unexpected(std::make_error_code(std::errc::io_error));
}

static Task<http::Response> malformed(http::Request &)
{
  http::Response response;
  response.headers.push_back({"bad name", "x"});
  co_return response;
}

static Task<http::Response> echo_method(http::Request &request)
{
  co_return http::text(request.method);
}

static Task<void> provoke(http::ClientOptions options)
{
  auto client = co_await http::Client::create(std::move(options));
  // One connection carries every request, so each failure must leave it usable.
  auto refused = co_await client.get("/refuse");
  CHECK(refused.status == 404);
  CHECK(refused.body == "Not Found\n");
  auto broken = co_await client.get("/collapse");
  CHECK(broken.status == 500);
  CHECK(broken.body == "Internal Server Error\n");
  CHECK((co_await client.post("/malformed", "body")).status == 500);

  for (const auto *method : {"PUT", "PATCH", "DELETE"}) {
    http::Request request;
    request.method = method;
    request.target = "/items/1";
    auto response = co_await client.request(std::move(request));
    CHECK(response.status == 200);
    CHECK(response.body == method);
  }
  co_await client.close();
}

TEST_CASE("A failing handler answers with a status, hides the reason and keeps the connection")
{
  auto error = http::status_error(404);
  CHECK(error.message() == "HTTP 404 Not Found");
  auto ctx = Context::create();
  REQUIRE(bool(ctx));
  if (!ctx) {
    return;
  }

  constexpr http::Version versions[] = {http::Version::http1, http::Version::http2};
  for (auto version : versions) {
    INFO("version=" << static_cast<int>(version));
    http::Router router;
    router.get("/refuse", refuse).get("/collapse", collapse).post("/malformed", malformed);
    router.put("/items/:id", echo_method).patch("/items/:id", echo_method).del("/items/:id", echo_method);
    auto listener = tcp::listen(*ctx, "127.0.0.1", 0);
    REQUIRE(bool(listener));
    if (!listener) {
      return;
    }

    std::vector<std::error_code> seen;
    http::ServerOptions server;
    server.version = version;
    server.on_error = [&](std::error_code failure) {
      seen.push_back(failure);
    };
    auto serve = [&]() -> Task<void> {
      auto socket = co_await listener->accept({.no_delay = true});
      co_await http::serve_connection(std::move(socket), std::move(router), server);
    };
    http::ClientOptions options;
    options.base_url = "http://127.0.0.1:" + std::to_string(listener->local_port());
    options.version = version;
    auto result = ctx->run(timeout(5s, when_all(serve(), provoke(std::move(options)))));
    if (!result) {
      FAIL_CHECK(result.error().message());
    }
    // A 4xx is the client's fault, so only the server's own failures are reported.
    REQUIRE(seen.size() == 2);
    if (seen.size() == 2) {
      CHECK(seen[0] == std::errc::io_error);
      CHECK(seen[1] == std::errc::invalid_argument);
    }
  }
}

static Task<void> submit_once(std::string url)
{
  http::Headers headers{{"X-Key", "test"}};
  auto saved = co_await http::post(std::move(url), "posted", std::move(headers));
  CHECK(saved.status == 201);
  CHECK(saved.body == "posted");
}

TEST_CASE("One-shot POST uses the URL path, supplied headers and body")
{
  auto ctx = Context::create();
  REQUIRE(bool(ctx));
  if (!ctx) {
    return;
  }
  auto listener = tcp::listen(*ctx, "127.0.0.1", 0);
  REQUIRE(bool(listener));
  if (!listener) {
    return;
  }
  http::Router router;
  router.post("/users", create);
  auto url = "http://127.0.0.1:" + std::to_string(listener->local_port()) + "/users";
  auto pair = when_all(serve_router(*listener, std::move(router), http::Version::http1), submit_once(std::move(url)));
  CHECK(bool(ctx->run(timeout(3s, std::move(pair)))));
}

#ifdef WEAVE_HTTP_TEST_JSON

struct User {
  std::string name;
};

static Task<http::Response> save_user(http::Request &request)
{
  CHECK(http::header(request.headers, "Content-Type") == "application/json");
  auto user = http::read_json<User>(request);
  http::Request extended;
  extended.body = R"({"unknown":1})";
  CHECK_FALSE(bool(http::read_json<User>(extended)));
  CHECK(bool(http::read_json<User>(extended, json::ignore_unknown)));
  if (!user) {
    co_return http::text("Bad input", 400);
  }
  auto response = http::json(*user, 201);
  if (!response) {
    co_await fail(response.error());
  }
  co_return std::move(*response);
}

static Task<http::Response> rename_user(http::Request &request)
{
  auto user = co_await http::unwrap_json<User>(request);
  user.name += "!";
  co_return http::json(user, 201);
}

static Task<void> send_user(http::ClientOptions options)
{
  auto client = co_await http::Client::create(std::move(options));
  User user{"original"};
  auto pending = http::post_json(client, "/users", user);
  user.name = "changed";
  auto response = co_await std::move(pending);
  CHECK(response.status == 201);
  CHECK(http::header(response.headers, "content-type") == "application/json");
  auto decoded = http::read_json<User>(response);
  REQUIRE(bool(decoded));
  if (decoded) {
    CHECK(decoded->name == "original");
  }

  http::Headers conflict{{"Content-Type", "text/plain"}};
  auto rejected = co_await as_result(http::post_json(client, "/", user, conflict));
  CHECK(!rejected);
  if (!rejected) {
    CHECK(rejected.error() == std::errc::invalid_argument);
  }

  auto renamed = co_await http::post_json(client, "/rename", User{"Ada"});
  CHECK(renamed.status == 201);
  CHECK((co_await http::unwrap_json<User>(renamed)).name == "Ada!");
  auto invalid = co_await client.post("/rename", "{");
  CHECK(invalid.status == 400);
  CHECK(invalid.body == "Bad Request\n");
  co_await client.close();
}

TEST_CASE("Glaze JSON is captured before suspension and decoding retains native errors")
{
  http::Response invalid;
  invalid.body = R"({"name":!)";
  json::Failure failure;
  auto result = http::read_json<User>(invalid, &failure);
  CHECK(!result);
  if (!result) {
    CHECK(result.error() == failure.error);
  }
  CHECK(failure.offset > 0);

  auto ctx = Context::create();
  REQUIRE(bool(ctx));
  if (!ctx) {
    return;
  }
  auto listener = tcp::listen(*ctx, "127.0.0.1", 0);
  REQUIRE(bool(listener));
  if (!listener) {
    return;
  }
  http::Router router;
  router.post("/users", save_user).post("/rename", rename_user);
  http::ClientOptions options;
  options.base_url = "http://127.0.0.1:" + std::to_string(listener->local_port());
  options.version = http::Version::http2;
  auto pair = when_all(serve_router(*listener, std::move(router), options.version), send_user(options));
  CHECK(bool(ctx->run(timeout(3s, std::move(pair)))));
}

#endif
