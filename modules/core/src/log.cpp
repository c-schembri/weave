#include <weave/core/detail/log.hpp>
#include <format>
#include <iterator>
#include <string>

namespace weave::detail {

namespace {

// Appends one value. The placeholder is "{}" or "{:...}", already checked against the value's kind.
void append(std::string &line, std::string_view placeholder, const LogValue &value)
{
  auto put = [&](const auto &item) {
    std::vformat_to(std::back_inserter(line), placeholder, std::make_format_args(item));
  };

  switch (value.kind) {
  case LogKind::boolean:
    return put(value.boolean);
  case LogKind::character:
    return put(value.character);
  case LogKind::signed_integer:
    return put(value.signed_integer);
  case LogKind::unsigned_integer:
    return put(value.unsigned_integer);
  case LogKind::single_float:
    return put(value.single_float);
  case LogKind::double_float:
    return put(value.double_float);
  case LogKind::text:
    return put(value.text);
  case LogKind::pointer:
    return put(value.pointer);
  case LogKind::error:
    return put(value.error->message());
  }
}

} // namespace

void write_log(std::FILE *stream, std::string_view format, const LogValue *values) noexcept
{
  std::string line;
  std::size_t used = 0;

  for (std::size_t i = 0; i < format.size(); ++i) {
    char current = format[i];
    if (current != '{' && current != '}') {
      line += current;
      continue;
    }
    if (format[i + 1] == current) {
      line += current;
      ++i;
      continue;
    }

    std::size_t end = format.find('}', i);
    append(line, format.substr(i, end - i + 1), values[used]);
    ++used;
    i = end;
  }

  (void)std::fwrite(line.data(), 1, line.size(), stream);
}

} // namespace weave::detail
