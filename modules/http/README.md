# HTTP

HTTP/1.1 and HTTP/2 client and server.

Build with `-DWEAVE_MODULES=http`, link `weave::http` and include `<weave>`. Add `runtime` if
you want several worker threads.

- [Runnable client and server](examples/hello/README.md)
- [Detailed guide](docs/usage.md): streaming, files, cookies, limits and shutdown
- [Benchmarks](benchmarks/README.md)

## Make A Request

```cpp
namespace http = weave::http;

auto response = co_await http::get("https://example.com/hello");
if (response.status == 200) {
  std::puts(response.body.c_str());
}
```

- HTTPS certificates and hostnames are checked by default.
- A 404 is a normal response, not an error. Errors mean the exchange itself failed.
- Nothing is retried, and redirects are off unless you enable them.
- There is no overall deadline. Add one with `weave::timeout(10s, http::get(url))`, or set
  `ClientOptions::request_timeout`.

Query values are escaped for you:

```cpp
auto response = co_await http::get("https://example.com/search", http::query("q", "C++ & C", "page", 2));
// /search?q=C%2B%2B%20%26%20C&page=2
```

### Reuse A Connection

For more than one request to the same server, create a client:

```cpp
weave::Task<http::Response> submit(std::string origin, std::string payload)
{
  http::ClientOptions options;
  options.base_url = std::move(origin);
  options.request_timeout = std::chrono::seconds{10};
  auto client = co_await http::Client::create(std::move(options));

  auto response = co_await client.post("/events", std::move(payload));
  co_await client.close();
  co_return response;
}
```

`get` and `post` take optional headers last. For other methods, pass a `Request` to `client.request`.

## Run A Server

```cpp
weave::Task<http::Response> user(http::Request &request)
{
  auto id = request.param("id");
  co_return http::text("User " + std::string(id.value_or("unknown")));
}

weave::Task<void> listen()
{
  http::Router router;
  router.get("/users/:id", user);
  co_await http::serve("127.0.0.1", 8080, std::move(router));
}
```

- Unknown paths return 404, and known paths with the wrong method return 405.
- Handlers can run at the same time, so protect any data they share.
- Return a response for errors the client should see, or end the handler with one:
  `co_await weave::fail(http::status_error(404))`.
- Any other failure in a handler sends a plain 500 and logs the error. The client never sees the reason.

If a route is invalid or registered twice, `serve` fails with that error before it starts listening.
`router.check()` returns it earlier. `serve` also accepts a single handler instead of a router.

### Timeouts

Connections are limited by default. Set any of these to zero to turn it off.

| `ServerOptions` | Default | Limits |
| --- | ---: | --- |
| `header_timeout` | 30 s | Receiving a request's headers |
| `body_timeout` | 5 min | Receiving a whole request body. Raise it for long uploads |
| `idle_timeout` | 60 s | Waiting for the client with nothing happening |
| `max_connections` | 1,024 | Open connections |

Your handlers have no time limit. [More about timeouts](docs/usage.md#timeouts).

## JSON

Build with `"-DWEAVE_MODULES=http;json"`, and link `weave::json` as well:

```cpp
struct User {
  std::string name;
};

weave::Task<http::Response> create_user(http::Request &request)
{
  auto user = co_await http::unwrap_json<User>(request); // Sends a 400 if the body is invalid.
  co_return http::json(user, 201);
}
```

From a client, `http::post_json(client, "/users", User{"Alex"})` sends a struct.

## HTTPS And HTTP/2

Clients choose HTTP/2 automatically over HTTPS when the server offers it. For a server, supply a certificate:

```cpp
http::ServerOptions options;
options.tls = co_await weave::unwrap(weave::TlsContext::server({
  .certificate_file = "server.pem",
  .private_key_file = "server-key.pem",
  .alpn = {"h2", "http/1.1"},
}));
```

`Version::automatic` uses HTTP/1.1 without TLS. Choose `Version::http2` to use HTTP/2 without TLS; the
client and server must both be set to it.

## Not Supported

HTTP/3, WebSocket, server push, `CONNECT`, `Expect`, protocol upgrades and reading trailers.
