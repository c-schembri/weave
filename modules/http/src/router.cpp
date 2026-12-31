#include "internal.hpp"
#include <algorithm>
#include <ranges>

namespace weave::http {

namespace {

struct Segment {
  std::string text;
  bool capture;
};

struct Route {
  std::string method;
  std::vector<Segment> parts;
  Handler handler;

  bool matches(const std::vector<std::string_view> &path) const
  {
    return std::ranges::equal(parts, path, [](const Segment &part, std::string_view value) {
      return part.capture ? !value.empty() : value == part.text;
    });
  }

  bool same_path(const Route &other) const
  {
    return std::ranges::equal(parts, other.parts, [](const Segment &a, const Segment &b) {
      return a.capture == b.capture && (a.capture || a.text == b.text);
    });
  }

  bool precedes(const Route &other) const
  {
    // Among matching routes, the first literal versus capture decides.
    return std::ranges::lexicographical_compare(parts, other.parts, {}, &Segment::capture, &Segment::capture);
  }
};

bool valid_key(std::string_view key)
{
  if (key.empty() || (key.front() >= '0' && key.front() <= '9')) {
    return false;
  }
  return std::ranges::all_of(key, [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
  });
}

struct Filter {
  Middleware middleware;
  Handler next;
};

} // namespace

struct Router::State {
  std::error_code failure;
  std::vector<Route> routes;
  std::vector<Filter> filters;

  Task<Response> invoke(std::size_t index, Request &request)
  {
    if (index == filters.size()) {
      return dispatch(request);
    }
    auto &filter = filters[index];
    return filter.middleware(request, filter.next);
  }

  Task<Response> dispatch(Request &request)
  {
    if (!detail::valid_target(request.target)) {
      co_return text("Bad Request", 400);
    }
    std::vector<std::string_view> path;
    for (auto part : std::views::split(request.path(), '/')) {
      path.emplace_back(part.data(), part.size());
    }

    Route *best = nullptr;
    Route *selected = nullptr;
    Route *get = nullptr;
    for (auto &route : routes) {
      if (!route.matches(path)) {
        continue;
      }
      if (!best || route.precedes(*best)) {
        best = &route;
        selected = nullptr;
        get = nullptr;
      } else if (!route.same_path(*best)) {
        continue;
      }
      if (request.method == route.method) {
        selected = &route;
      }
      if (route.method == "GET") {
        get = &route;
      }
    }

    if (!best) {
      co_return text("Not Found", 404);
    }
    if (!selected && request.method == "HEAD") {
      selected = get;
    }
    if (!selected) {
      std::string allow;
      bool head = false;
      for (const auto &route : routes) {
        if (!route.same_path(*best)) {
          continue;
        }
        if (!allow.empty()) {
          allow += ", ";
        }
        allow += route.method;
        head |= route.method == "HEAD";
      }
      if (get && !head) {
        allow += ", HEAD";
      }
      auto response = text("Method Not Allowed", 405);
      response.headers.push_back({"allow", std::move(allow)});
      co_return response;
    }

    for (std::size_t i = 0; i < path.size(); ++i) {
      const auto &part = selected->parts[i];
      if (part.capture) {
        request.params.push_back({part.text, detail::decode_segment(path[i])});
      }
    }
    co_return co_await selected->handler(request);
  }
};

Router::Router() : state_(std::make_unique<State>())
{
}

Router::Router(Router &&) noexcept = default;
Router::~Router() = default;

Result<void> Router::insert(std::string method, std::string pattern, Handler handler)
{
  const auto invalid = std::unexpected(std::make_error_code(std::errc::invalid_argument));
  if (!state_ || !handler || !detail::valid_method(method) || !detail::valid_target(pattern) || pattern.contains('?')) {
    return invalid;
  }

  Route route{std::move(method), {}, std::move(handler)};
  for (auto part : std::views::split(pattern, '/')) {
    std::string_view segment(part.data(), part.size());
    bool capture = segment.starts_with(':');
    if (capture) {
      segment.remove_prefix(1);
      if (!valid_key(segment)) {
        return invalid;
      }
      for (const auto &existing : route.parts) {
        if (existing.capture && existing.text == segment) {
          return invalid;
        }
      }
    }
    route.parts.push_back({std::string(segment), capture});
  }

  for (const auto &existing : state_->routes) {
    if (existing.method == route.method && existing.same_path(route)) {
      return std::unexpected(std::make_error_code(std::errc::file_exists));
    }
  }
  state_->routes.emplace_back(std::move(route));
  return {};
}

void Router::record(const Result<void> &registered) noexcept
{
  if (!registered && state_ && !state_->failure) {
    state_->failure = registered.error();
  }
}

Router &Router::add(std::string method, std::string pattern, Handler handler)
{
  record(insert(std::move(method), std::move(pattern), std::move(handler)));
  return *this;
}

Router &Router::get(std::string pattern, Handler handler)
{
  return add("GET", std::move(pattern), std::move(handler));
}

Router &Router::post(std::string pattern, Handler handler)
{
  return add("POST", std::move(pattern), std::move(handler));
}

Router &Router::put(std::string pattern, Handler handler)
{
  return add("PUT", std::move(pattern), std::move(handler));
}

Router &Router::patch(std::string pattern, Handler handler)
{
  return add("PATCH", std::move(pattern), std::move(handler));
}

Router &Router::del(std::string pattern, Handler handler)
{
  return add("DELETE", std::move(pattern), std::move(handler));
}

Router &Router::use(Middleware middleware)
{
  if (!state_ || !middleware) {
    record(std::unexpected(std::make_error_code(std::errc::invalid_argument)));
    return *this;
  }

  auto next = [state = state_.get(), index = state_->filters.size() + 1](Request &request) {
    return state->invoke(index, request);
  };
  state_->filters.push_back({std::move(middleware), std::move(next)});
  return *this;
}

Result<void> Router::check() const noexcept
{
  if (!state_) {
    return std::unexpected(std::make_error_code(std::errc::invalid_argument));
  }
  if (state_->failure) {
    return std::unexpected(state_->failure);
  }
  return {};
}

Task<Response> Router::operator()(Request &request)
{
  co_await unwrap(check());
  request.params.clear();
  co_return co_await state_->invoke(0, request);
}

Task<void> serve(TcpListener &listener, Router router, ServerOptions options)
{
  co_await unwrap(router.check());
  co_await serve(listener, Handler(std::move(router)), std::move(options));
}

Task<void> serve_connection(TcpStream stream, Router router, ServerOptions options)
{
  co_await unwrap(router.check());
  co_await serve_connection(std::move(stream), Handler(std::move(router)), std::move(options));
}

Task<void> serve(std::string address, u16 port, Router router, ServerOptions options)
{
  co_await unwrap(router.check());
  co_await serve(std::move(address), port, Handler(std::move(router)), std::move(options));
}

} // namespace weave::http
