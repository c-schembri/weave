#include "internal.hpp"
#include <weave/log.hpp>

namespace weave::http {

namespace {

std::string_view reason(int status) noexcept
{
  switch (status) {
  case 400:
    return "Bad Request";
  case 401:
    return "Unauthorized";
  case 403:
    return "Forbidden";
  case 404:
    return "Not Found";
  case 405:
    return "Method Not Allowed";
  case 409:
    return "Conflict";
  case 410:
    return "Gone";
  case 413:
    return "Content Too Large";
  case 415:
    return "Unsupported Media Type";
  case 422:
    return "Unprocessable Content";
  case 429:
    return "Too Many Requests";
  case 500:
    return "Internal Server Error";
  case 501:
    return "Not Implemented";
  case 502:
    return "Bad Gateway";
  case 503:
    return "Service Unavailable";
  case 504:
    return "Gateway Timeout";
  default:
    return status < 500 ? "Request Failed" : "Server Error";
  }
}

class StatusCategory final : public std::error_category {
public:
  const char *name() const noexcept override
  {
    return "weave.http.status";
  }

  std::string message(int status) const override
  {
    return "HTTP " + std::to_string(status) + " " + std::string(reason(status));
  }
};

const StatusCategory status_category;

} // namespace

std::error_code status_error(int status) noexcept
{
  weave::detail::require(status >= 400 && status < 600, "status_error() needs a 4xx or 5xx status");
  return {status, status_category};
}

Response detail::failed_response(const Request &request, Error error, const ErrorObserver &on_error)
{
  const int status = error.category() == status_category ? error.value() : 500;
  if (status >= 500) {
    if (on_error) {
      on_error(error);
    } else {
      WEAVE_LOG_ERROR("HTTP handler failed: {} {}: {}", request.method, request.path(), error);
    }
  }
  return text(std::string(reason(status)) + "\n", status);
}

} // namespace weave::http
