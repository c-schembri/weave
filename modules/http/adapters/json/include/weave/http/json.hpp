#pragma once

#include <weave/http.hpp>
#include <weave/json.hpp>

namespace weave::http {

/// Decode a buffered request synchronously. Does not enforce Content-Type.
/// Any views in T borrow the unchanged body. Failure optionally records the byte offset.
template <class T>
Result<T> read_json(const Request &request, weave::json::Failure *failure = nullptr)
{
  return weave::json::read<T>(request.body, failure);
}

/// Decode a buffered request as above, skipping unknown fields.
template <class T>
Result<T> read_json(const Request &request, weave::json::IgnoreUnknown policy, weave::json::Failure *failure = nullptr)
{
  return weave::json::read<T>(request.body, policy, failure);
}

/// Decode a buffered response synchronously regardless of status or Content-Type.
/// Any views in T borrow the unchanged body. Check HTTP status separately.
template <class T>
Result<T> read_json(const Response &response, weave::json::Failure *failure = nullptr)
{
  return weave::json::read<T>(response.body, failure);
}

/// Decode a buffered response as above, skipping unknown fields.
template <class T>
Result<T> read_json(
  const Response &response,
  weave::json::IgnoreUnknown policy,
  weave::json::Failure *failure = nullptr)
{
  return weave::json::read<T>(response.body, policy, failure);
}

/// Synchronously serialize a value into an owning application/json response.
template <class T>
Result<Response> json(const T &value, int status = 200, weave::json::Failure *failure = nullptr)
{
  Response response;
  response.status = status;
  response.headers.push_back({"content-type", "application/json"});
  auto encoded = weave::json::write(value, response.body, failure);
  if (!encoded) {
    return std::unexpected(encoded.error());
  }
  return response;
}

namespace detail {

inline Task<Response> send_json(Client *client, std::string target, Result<std::string> body, Headers headers)
{
  if (!body) {
    co_await fail(body.error());
  }
  if (header(headers, "content-type")) {
    co_await fail(std::errc::invalid_argument);
  }
  headers.push_back({"content-type", "application/json"});
  if (client) {
    co_return co_await client->post(std::move(target), std::move(*body), std::move(headers));
  }
  co_return co_await post(std::move(target), std::move(*body), std::move(headers));
}

} // namespace detail

/// Serialize immediately, then POST the owned JSON bytes when awaited on the active Context.
/// Supplies Content-Type; do not set it in headers. Encoding errors fail the Task before I/O.
template <class T>
Task<Response> post_json(std::string url, const T &value, Headers headers = {})
{
  return detail::send_json(nullptr, std::move(url), weave::json::write(value), std::move(headers));
}

/// Serialize immediately and own the bytes, path and headers. Borrows the unmoved client
/// until Task completion or cancellation. Supplies Content-Type just like the URL overload.
template <class T>
Task<Response> post_json(Client &client, std::string target, const T &value, Headers headers = {})
{
  return detail::send_json(&client, std::move(target), weave::json::write(value), std::move(headers));
}

} // namespace weave::http
