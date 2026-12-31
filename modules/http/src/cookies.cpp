#include "internal.hpp"
#include <algorithm>
#include <charconv>
#include <chrono>
#include <iomanip>
#include <sstream>

namespace weave::http::detail {

bool cookie_pair(std::string_view name, std::string_view value)
{
  return valid_token(name) && std::ranges::all_of(value, [](unsigned char c) {
    return c > 32 && c < 127 && !std::string_view("\",;\\").contains(static_cast<char>(c));
  });
}

namespace {

using namespace std::chrono;
using Timestamp = milliseconds; // Since the Unix epoch.

Timestamp unix_time()
{
  return floor<milliseconds>(system_clock::now().time_since_epoch());
}

std::optional<Timestamp> parse_date(std::string_view value)
{
  std::istringstream input{std::string(value)};
  input.imbue(std::locale::classic());
  std::tm tm{};
  input >> std::get_time(&tm, "%a, %d %b %Y %H:%M:%S GMT");
  if (input.fail() || input.peek() != std::char_traits<char>::eof() || tm.tm_sec > 59) {
    return {};
  }
  year_month_day date{year{tm.tm_year + 1900}, month{unsigned(tm.tm_mon + 1)}, day{unsigned(tm.tm_mday)}};
  if (!date.ok()) {
    return {};
  }
  return sys_days(date).time_since_epoch() + hours(tm.tm_hour) + minutes(tm.tm_min) + seconds(tm.tm_sec);
}

// Port of jshttp/cookie v1.1.1 parseSetCookie and valueSlice (MIT,
// jshttp-cookie-LICENSE). Preserve wire values; only accept exact-origin scope.
std::string_view trim(std::string_view value)
{
  auto start = value.find_first_not_of(" \t");
  return start == value.npos ? std::string_view{} : value.substr(start, value.find_last_not_of(" \t") - start + 1);
}

std::optional<CookieJar::Entry> parse(
  std::string_view field,
  const Origin &origin,
  std::string_view path,
  Timestamp now)
{
  if (field.size() > 4096) {
    return {};
  }
  auto end = field.find(';');
  auto pair = field.substr(0, end);
  auto eq = pair.find('=');
  if (eq == pair.npos) {
    return {};
  }
  auto name = trim(pair.substr(0, eq));
  auto value = trim(pair.substr(eq + 1));
  if (!cookie_pair(name, value)) {
    return {};
  }
  std::string_view scope;
  bool secure = false, domain = false, expires = false;
  std::optional<Timestamp> date;
  std::optional<i64> age;
  while (end != field.npos) {
    field.remove_prefix(end + 1);
    end = field.find(';');
    auto attr = field.substr(0, end);
    eq = attr.find('=');
    auto key = trim(attr.substr(0, eq));
    auto val = eq == attr.npos ? std::string_view{} : trim(attr.substr(eq + 1));
    if (equal(key, "secure")) {
      secure = true;
    } else if (equal(key, "partitioned")) {
      return {};
    } else if (equal(key, "domain")) {
      domain = true;
      if (val.starts_with('.')) {
        val.remove_prefix(1);
      }
      if (!equal(val, origin.host)) {
        return {};
      }
    } else if (equal(key, "path")) {
      scope = val;
    } else if (equal(key, "max-age") && !val.empty()) {
      i64 count = 0;
      auto result = std::from_chars(val.data(), val.data() + val.size(), count);
      if (result.ec != std::errc{} || result.ptr != val.data() + val.size()) {
        return {};
      }
      age = count;
    } else if (equal(key, "expires")) {
      expires = true;
      date = parse_date(val);
    }
  }
  if ((secure && !origin.secure) || (!secure && name.starts_with("__Secure-")) ||
    (name.starts_with("__Host-") && (!secure || domain || scope != "/"))) {
    return {};
  }
  if (age) {
    date = *age <= 0
      ? now
      : now + seconds(std::min(*age, static_cast<i64>(duration_cast<seconds>(Timestamp::max() - now).count())));
  } else if (expires && !date) {
    return {};
  }
  if (!scope.starts_with('/')) {
    auto slash = path.rfind('/');
    scope = slash == 0 || slash == path.npos ? "/" : path.substr(0, slash);
  }
  return CookieJar::Entry{std::string(name), std::string(value), std::string(scope), date.value_or(Timestamp::max())};
}

} // namespace

void CookieJar::store(const Origin &origin, std::string_view path, const Headers &fields, std::size_t capacity)
{
  if (!capacity) {
    return;
  }
  auto now = unix_time();
  std::erase_if(entries, [&](const Entry &entry) {
    return entry.expires <= now;
  });
  for (const auto &[name, value] : fields) {
    if (!equal(name, "set-cookie")) {
      continue;
    }
    auto cookie = parse(value, origin, path, now);
    if (!cookie) {
      continue;
    }
    auto it = std::ranges::find_if(entries, [&](const Entry &entry) {
      return entry.name == cookie->name && entry.path == cookie->path;
    });
    if (cookie->expires <= now) {
      if (it != entries.end()) {
        entries.erase(it);
      }
    } else if (it != entries.end()) {
      *it = std::move(*cookie);
    } else {
      if (entries.size() == capacity) {
        entries.erase(entries.begin());
      }
      entries.push_back(std::move(*cookie));
    }
  }
}

bool CookieJar::attach(Request &request, std::size_t limit)
{
  if (header(request.headers, "cookie")) {
    return true;
  }
  auto now = unix_time();
  auto path = request.path();
  std::vector<const Entry *> matches;
  for (const auto &cookie : entries) {
    if (cookie.expires > now && path.starts_with(cookie.path) &&
      (cookie.path.ends_with('/') || path.size() == cookie.path.size() || path[cookie.path.size()] == '/')) {
      matches.push_back(&cookie);
    }
  }
  std::stable_sort(matches.begin(), matches.end(), [](const Entry *a, const Entry *b) {
    return a->path.size() > b->path.size();
  });
  std::string field;
  for (auto entry : matches) {
    if (!field.empty()) {
      field += "; ";
    }
    field += entry->name + "=" + entry->value;
    if (field.size() > limit) {
      return false;
    }
  }
  if (!field.empty()) {
    request.headers.push_back({"cookie", std::move(field)});
  }
  return true;
}

} // namespace weave::http::detail
