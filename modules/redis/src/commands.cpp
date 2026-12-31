#include <weave/redis/connection.hpp>
#include "numbers.hpp"
#include <charconv>
#include <cmath>
#include <algorithm>
#include <iterator>

namespace weave::redis {

namespace {

auto invalid()
{
  return std::unexpected(make_error_code(ClientError::invalid_command));
}

auto malformed()
{
  return std::unexpected(make_error_code(ClientError::protocol));
}

bool null(const Value &value)
{
  return value.kind == ValueKind::null || value.kind == ValueKind::null_bulk || value.kind == ValueKind::null_array;
}

bool text(const Value &value)
{
  return value.kind == ValueKind::bulk_string || value.kind == ValueKind::simple_string;
}

Result<Command> tail(Command command, std::vector<std::string> arguments)
{
  if (arguments.empty()) {
    return invalid();
  }

  command.insert(command.end(), std::make_move_iterator(arguments.begin()), std::make_move_iterator(arguments.end()));

  return command;
}

Result<Command> fields(Command command, Fields values)
{
  if (values.empty()) {
    return invalid();
  }

  for (auto &[field, value] : values) {
    command.push_back(std::move(field));
    command.push_back(std::move(value));
  }

  return command;
}

Result<void> ok(Value value, const Command &)
{
  if (value.kind != ValueKind::simple_string || value.text != "OK") {
    return malformed();
  }

  return {};
}

Result<i64> integer(Value value, const Command &)
{
  if (value.kind != ValueKind::integer) {
    return malformed();
  }

  return value.integer;
}

Result<bool> boolean(Value value, const Command &)
{
  if (value.kind != ValueKind::integer || (value.integer != 0 && value.integer != 1)) {
    return malformed();
  }

  return value.integer == 1;
}

Result<bool> applied(Value value, const Command &command)
{
  if (value.kind == ValueKind::simple_string && value.text == "OK") {
    return true;
  }

  const auto conditional = std::any_of(command.begin() + 3, command.end(), [](const auto &argument) {
    return argument == "NX" || argument == "XX";
  });
  if (conditional && (value.kind == ValueKind::null_bulk || value.kind == ValueKind::null)) {
    return false;
  }

  return malformed();
}

Result<std::optional<std::string>> optional_text(Value value, const Command &)
{
  if (value.kind == ValueKind::null_bulk || value.kind == ValueKind::null) {
    return std::nullopt;
  }
  if (value.kind != ValueKind::bulk_string) {
    return malformed();
  }

  return std::move(value.text);
}

Result<std::vector<std::optional<std::string>>> optional_strings(Value value, const Command &command)
{
  if (value.kind != ValueKind::array || value.elements.size() != command.size() - 1) {
    return malformed();
  }

  std::vector<std::optional<std::string>> output;
  output.reserve(value.elements.size());
  for (auto &element : value.elements) {
    auto decoded = optional_text(std::move(element), command);
    if (!decoded) {
      return std::unexpected(decoded.error());
    }
    output.push_back(std::move(*decoded));
  }

  return output;
}

Result<Fields> field_values(Value value, const Command &)
{
  if ((value.kind != ValueKind::array && value.kind != ValueKind::map) || value.elements.size() % 2 != 0) {
    return malformed();
  }

  Fields output;
  output.reserve(value.elements.size() / 2);
  for (std::size_t index = 0; index < value.elements.size(); index += 2) {
    auto &name = value.elements[index];
    auto &field = value.elements[index + 1];
    if (!text(name) || !text(field)) {
      return malformed();
    }

    output.emplace_back(std::move(name.text), std::move(field.text));
  }

  return output;
}

Result<std::vector<std::string>> strings(Value value, const Command &command)
{
  const bool set = command.front() == "SMEMBERS" && value.kind == ValueKind::set;
  if (value.kind != ValueKind::array && !set) {
    return malformed();
  }

  std::vector<std::string> output;
  output.reserve(value.elements.size());
  for (auto &element : value.elements) {
    if (element.kind != ValueKind::bulk_string) {
      return malformed();
    }
    output.push_back(std::move(element.text));
  }

  return output;
}

Result<std::optional<f64>> score(Value value, const Command &)
{
  if (value.kind == ValueKind::null_bulk || value.kind == ValueKind::null) {
    return std::nullopt;
  }
  if (value.kind == ValueKind::real) {
    if (std::isnan(value.real)) {
      return malformed();
    }
    return value.real;
  }
  if (value.kind != ValueKind::bulk_string) {
    return malformed();
  }

  auto number = detail::parse_real(value.text);
  if (!number || std::isnan(*number)) {
    return malformed();
  }

  return *number;
}

Result<ScanPage> page(Value value, const Command &command)
{
  if (value.kind != ValueKind::array || value.elements.size() != 2 || !text(value.elements[0]) ||
    !detail::decimal(value.elements[0].text)) {
    return malformed();
  }

  auto keys = strings(std::move(value.elements[1]), command);
  if (!keys) {
    return std::unexpected(keys.error());
  }

  return ScanPage{std::move(value.elements[0].text), std::move(*keys)};
}

Result<std::string> generated_id(Value value, const Command &)
{
  if (value.kind != ValueKind::bulk_string || !detail::stream_id(value.text)) {
    return malformed();
  }

  return std::move(value.text);
}

Result<std::vector<StreamEntry>> entries(Value value, const Command &command)
{
  if (value.kind != ValueKind::array) {
    return malformed();
  }

  std::vector<StreamEntry> output;
  output.reserve(value.elements.size());
  for (auto &entry : value.elements) {
    if (entry.kind != ValueKind::array || entry.elements.size() != 2 || !text(entry.elements[0]) ||
      !detail::stream_id(entry.elements[0].text)) {
      return malformed();
    }

    StreamEntry decoded{.id = std::move(entry.elements[0].text)};
    if (null(entry.elements[1])) {
      decoded.deleted = true;
    } else {
      auto values = field_values(std::move(entry.elements[1]), command);
      if (!values) {
        return std::unexpected(values.error());
      }
      decoded.fields = std::move(*values);
    }

    output.push_back(std::move(decoded));
  }

  return output;
}

Result<std::vector<StreamRead>> stream_reads(Value value, const Command &command)
{
  if (null(value)) {
    return std::vector<StreamRead>{};
  }
  if (value.kind != ValueKind::array && value.kind != ValueKind::map) {
    return malformed();
  }

  std::vector<StreamRead> output;
  auto append = [&](Value &key, Value &items) -> Result<void> {
    if (!text(key)) {
      return malformed();
    }

    auto decoded = entries(std::move(items), command);
    if (!decoded) {
      return std::unexpected(decoded.error());
    }

    output.push_back({std::move(key.text), std::move(*decoded)});
    return {};
  };

  if (value.kind == ValueKind::map) {
    if (value.elements.size() % 2 != 0) {
      return malformed();
    }
    for (std::size_t index = 0; index < value.elements.size(); index += 2) {
      if (auto result = append(value.elements[index], value.elements[index + 1]); !result) {
        return std::unexpected(result.error());
      }
    }
  } else {
    for (auto &stream : value.elements) {
      if (stream.kind != ValueKind::array || stream.elements.size() != 2) {
        return malformed();
      }

      if (auto result = append(stream.elements[0], stream.elements[1]); !result) {
        return std::unexpected(result.error());
      }
    }
  }

  return output;
}

Result<PendingSummary> pending(Value value, const Command &)
{
  if (value.kind != ValueKind::array || value.elements.size() != 4 || value.elements[0].kind != ValueKind::integer ||
    value.elements[0].integer < 0) {
    return malformed();
  }

  PendingSummary output{.count = value.elements[0].integer};
  auto read_id = [](Value &id) -> Result<std::optional<std::string>> {
    if (null(id)) {
      return std::nullopt;
    }
    if (!text(id) || !detail::stream_id(id.text)) {
      return malformed();
    }

    return std::move(id.text);
  };

  auto first = read_id(value.elements[1]);
  auto last = read_id(value.elements[2]);
  if (!first || !last) {
    return malformed();
  }

  const bool unexpected_ids = output.count == 0 && (*first || *last);
  const bool missing_ids = output.count != 0 && (!*first || !*last);
  if (unexpected_ids || missing_ids) {
    return malformed();
  }

  output.first_id = std::move(*first);
  output.last_id = std::move(*last);

  auto &consumers = value.elements[3];
  if (null(consumers) && output.count == 0) {
    return output;
  }
  if (consumers.kind != ValueKind::array) {
    return malformed();
  }

  for (auto &consumer : consumers.elements) {
    if (consumer.kind != ValueKind::array || consumer.elements.size() != 2 || !text(consumer.elements[0])) {
      return malformed();
    }

    const auto &count = consumer.elements[1];
    i64 number = 0;
    if (count.kind == ValueKind::integer) {
      number = count.integer;
    } else if (text(count)) {
      auto parsed = std::from_chars(count.text.data(), count.text.data() + count.text.size(), number);
      if (count.text.empty() || parsed.ec != std::errc{} || parsed.ptr != count.text.data() + count.text.size()) {
        return malformed();
      }
    } else {
      return malformed();
    }
    if (number < 0) {
      return malformed();
    }

    output.consumers.push_back({std::move(consumer.elements[0].text), number});
  }

  return output;
}

Result<AutoClaim> claimed(Value value, const Command &command)
{
  if (value.kind != ValueKind::array || (value.elements.size() != 2 && value.elements.size() != 3) ||
    !text(value.elements[0]) || !detail::stream_id(value.elements[0].text)) {
    return malformed();
  }

  auto decoded = entries(std::move(value.elements[1]), command);
  if (!decoded) {
    return std::unexpected(decoded.error());
  }

  AutoClaim output{std::move(value.elements[0].text), std::move(*decoded), {}};
  if (value.elements.size() == 3) {
    auto deleted = strings(std::move(value.elements[2]), command);
    if (!deleted) {
      return std::unexpected(deleted.error());
    }
    for (const auto &id : *deleted) {
      if (!detail::stream_id(id)) {
        return malformed();
      }
    }
    output.deleted_ids = std::move(*deleted);
  }

  return output;
}

Result<Command> set_command(std::string key, std::string value, SetOptions options)
{
  if ((options.expiry && options.expiry->count() <= 0) || (options.expiry && options.keep_ttl)) {
    return invalid();
  }

  Command command{"SET", std::move(key), std::move(value)};
  switch (options.condition) {
  case SetCondition::always:
    break;
  case SetCondition::absent:
    command.push_back("NX");
    break;
  case SetCondition::present:
    command.push_back("XX");
    break;
  default:
    return invalid();
  }

  if (options.expiry) {
    command.push_back("PX");
    command.push_back(std::to_string(options.expiry->count()));
  }
  if (options.keep_ttl) {
    command.push_back("KEEPTTL");
  }

  return command;
}

Result<Command> scan_command(std::string cursor, ScanOptions options)
{
  if (!detail::decimal(cursor) || options.count == 0) {
    return invalid();
  }

  Command command{"SCAN", std::move(cursor)};
  if (options.match) {
    command.push_back("MATCH");
    command.push_back(std::move(*options.match));
  }
  command.push_back("COUNT");
  command.push_back(std::to_string(options.count));

  return command;
}

Result<Command> zadd_command(std::string key, std::vector<ScoredMember> members)
{
  if (members.empty()) {
    return invalid();
  }

  Command command{"ZADD", std::move(key)};
  for (auto &member : members) {
    auto formatted = detail::format_score(member.score);
    if (!formatted) {
      return std::unexpected(formatted.error());
    }

    command.push_back(std::move(*formatted));
    command.push_back(std::move(member.member));
  }

  return command;
}

Result<Command> xadd_command(std::string key, Fields values, StreamAddOptions options)
{
  if (options.id.empty()) {
    return invalid();
  }

  Command command{"XADD", std::move(key)};
  if (options.max_length) {
    command.push_back("MAXLEN");
    command.push_back(options.approximate ? "~" : "=");
    command.push_back(std::to_string(*options.max_length));
  }
  command.push_back(std::move(options.id));

  return fields(std::move(command), std::move(values));
}

Result<Command> read_command(Command command, std::vector<StreamOffset> streams, StreamReadOptions options, bool group)
{
  if (streams.empty() || (options.block && options.block->count() < 0) || (options.no_ack && !group)) {
    return invalid();
  }

  if (options.count != 0) {
    command.push_back("COUNT");
    command.push_back(std::to_string(options.count));
  }
  if (options.block) {
    command.push_back("BLOCK");
    command.push_back(std::to_string(options.block->count()));
  }
  if (options.no_ack) {
    command.push_back("NOACK");
  }

  command.push_back("STREAMS");
  for (auto &stream : streams) {
    command.push_back(std::move(stream.key));
  }
  for (auto &stream : streams) {
    command.push_back(std::move(stream.id));
  }

  return command;
}

} // namespace

Task<bool> Connection::set(std::string key, std::string value, SetOptions options)
{
  auto command = set_command(std::move(key), std::move(value), options);
  return typed_impl<bool>(Borrow{*this}, std::move(command), applied);
}

Task<i64> Connection::del(std::vector<std::string> keys)
{
  auto command = tail({"DEL"}, std::move(keys));
  return typed_impl<i64>(Borrow{*this}, std::move(command), integer);
}

Task<i64> Connection::exists(std::vector<std::string> keys)
{
  auto command = tail({"EXISTS"}, std::move(keys));
  return typed_impl<i64>(Borrow{*this}, std::move(command), integer);
}

Task<i64> Connection::increment(std::string key, i64 amount)
{
  return typed_impl<i64>(Borrow{*this}, Command{"INCRBY", std::move(key), std::to_string(amount)}, integer);
}

Task<bool> Connection::expire(std::string key, std::chrono::seconds lifetime)
{
  return typed_impl<bool>(Borrow{*this}, Command{"EXPIRE", std::move(key), std::to_string(lifetime.count())}, boolean);
}

Task<i64> Connection::ttl(std::string key)
{
  return typed_impl<i64>(Borrow{*this}, Command{"TTL", std::move(key)}, integer);
}

Task<std::vector<std::optional<std::string>>> Connection::mget(std::vector<std::string> keys)
{
  auto command = tail({"MGET"}, std::move(keys));
  return typed_impl<std::vector<std::optional<std::string>>>(Borrow{*this}, std::move(command), optional_strings);
}

Task<void> Connection::mset(Fields values)
{
  auto command = fields({"MSET"}, std::move(values));
  return typed_impl<void>(Borrow{*this}, std::move(command), ok);
}

Task<std::optional<std::string>> Connection::hget(std::string key, std::string field)
{
  return typed_impl<std::optional<std::string>>(
    Borrow{*this},
    Command{"HGET", std::move(key), std::move(field)},
    optional_text);
}

Task<i64> Connection::hset(std::string key, Fields values)
{
  auto command = fields({"HSET", std::move(key)}, std::move(values));
  return typed_impl<i64>(Borrow{*this}, std::move(command), integer);
}

Task<Fields> Connection::hgetall(std::string key)
{
  return typed_impl<Fields>(Borrow{*this}, Command{"HGETALL", std::move(key)}, field_values);
}

Task<i64> Connection::hdel(std::string key, std::vector<std::string> values)
{
  return typed_impl<i64>(Borrow{*this}, tail({"HDEL", std::move(key)}, std::move(values)), integer);
}

Task<i64> Connection::lpush(std::string key, std::vector<std::string> values)
{
  return typed_impl<i64>(Borrow{*this}, tail({"LPUSH", std::move(key)}, std::move(values)), integer);
}

Task<i64> Connection::rpush(std::string key, std::vector<std::string> values)
{
  return typed_impl<i64>(Borrow{*this}, tail({"RPUSH", std::move(key)}, std::move(values)), integer);
}

Task<std::vector<std::string>> Connection::lrange(std::string key, i64 first, i64 last)
{
  return typed_impl<std::vector<std::string>>(
    Borrow{*this},
    Command{"LRANGE", std::move(key), std::to_string(first), std::to_string(last)},
    strings);
}

Task<i64> Connection::sadd(std::string key, std::vector<std::string> values)
{
  return typed_impl<i64>(Borrow{*this}, tail({"SADD", std::move(key)}, std::move(values)), integer);
}

Task<i64> Connection::srem(std::string key, std::vector<std::string> values)
{
  return typed_impl<i64>(Borrow{*this}, tail({"SREM", std::move(key)}, std::move(values)), integer);
}

Task<std::vector<std::string>> Connection::smembers(std::string key)
{
  return typed_impl<std::vector<std::string>>(Borrow{*this}, Command{"SMEMBERS", std::move(key)}, strings);
}

Task<i64> Connection::zadd(std::string key, std::vector<ScoredMember> members)
{
  return typed_impl<i64>(Borrow{*this}, zadd_command(std::move(key), std::move(members)), integer);
}

Task<std::vector<std::string>> Connection::zrange(std::string key, i64 first, i64 last)
{
  return typed_impl<std::vector<std::string>>(
    Borrow{*this},
    Command{"ZRANGE", std::move(key), std::to_string(first), std::to_string(last)},
    strings);
}

Task<std::optional<f64>> Connection::zscore(std::string key, std::string member)
{
  return typed_impl<std::optional<f64>>(Borrow{*this}, Command{"ZSCORE", std::move(key), std::move(member)}, score);
}

Task<ScanPage> Connection::scan(std::string cursor, ScanOptions options)
{
  return typed_impl<ScanPage>(Borrow{*this}, scan_command(std::move(cursor), std::move(options)), page);
}

Task<i64> Connection::publish(std::string channel, std::string payload)
{
  return typed_impl<i64>(Borrow{*this}, Command{"PUBLISH", std::move(channel), std::move(payload)}, integer);
}

Task<i64> Connection::spublish(std::string channel, std::string payload)
{
  return typed_impl<i64>(Borrow{*this}, Command{"SPUBLISH", std::move(channel), std::move(payload)}, integer);
}

Task<std::string> Connection::xadd(std::string key, Fields values, StreamAddOptions options)
{
  return typed_impl<std::string>(
    Borrow{*this},
    xadd_command(std::move(key), std::move(values), std::move(options)),
    generated_id);
}

Task<std::vector<StreamEntry>> Connection::xrange(std::string key, std::string first, std::string last, u64 count)
{
  Command command{"XRANGE", std::move(key), std::move(first), std::move(last)};
  if (count != 0) {
    command.push_back("COUNT");
    command.push_back(std::to_string(count));
  }
  return typed_impl<std::vector<StreamEntry>>(Borrow{*this}, std::move(command), entries);
}

Task<std::vector<StreamRead>> Connection::xread(std::vector<StreamOffset> streams, StreamReadOptions options)
{
  const bool blocking = options.block.has_value();
  return typed_impl<std::vector<StreamRead>>(
    Borrow{*this},
    read_command({"XREAD"}, std::move(streams), options, false),
    stream_reads,
    blocking);
}

Task<void> Connection::xgroup_create(std::string key, std::string group, std::string id, bool make_stream)
{
  Command command{"XGROUP", "CREATE", std::move(key), std::move(group), std::move(id)};
  if (make_stream) {
    command.push_back("MKSTREAM");
  }
  return typed_impl<void>(Borrow{*this}, std::move(command), ok);
}

Task<std::vector<StreamRead>> Connection::xreadgroup(
  std::string group,
  std::string consumer,
  std::vector<StreamOffset> streams,
  StreamReadOptions options)
{
  const bool blocking = options.block.has_value();
  return typed_impl<std::vector<StreamRead>>(
    Borrow{*this},
    read_command({"XREADGROUP", "GROUP", std::move(group), std::move(consumer)}, std::move(streams), options, true),
    stream_reads,
    blocking);
}

Task<i64> Connection::xack(std::string key, std::string group, std::vector<std::string> ids)
{
  return typed_impl<i64>(Borrow{*this}, tail({"XACK", std::move(key), std::move(group)}, std::move(ids)), integer);
}

Task<i64> Connection::xdel(std::string key, std::vector<std::string> ids)
{
  return typed_impl<i64>(Borrow{*this}, tail({"XDEL", std::move(key)}, std::move(ids)), integer);
}

Task<i64> Connection::xlen(std::string key)
{
  return typed_impl<i64>(Borrow{*this}, Command{"XLEN", std::move(key)}, integer);
}

Task<PendingSummary> Connection::xpending(std::string key, std::string group)
{
  return typed_impl<PendingSummary>(Borrow{*this}, Command{"XPENDING", std::move(key), std::move(group)}, pending);
}

Task<AutoClaim> Connection::xautoclaim(
  std::string key,
  std::string group,
  std::string consumer,
  std::chrono::milliseconds minimum_idle,
  std::string start,
  u64 count)
{
  Result<Command> command = invalid();
  if (minimum_idle.count() >= 0 && count != 0) {
    command = Command{
      "XAUTOCLAIM",
      std::move(key),
      std::move(group),
      std::move(consumer),
      std::to_string(minimum_idle.count()),
      std::move(start),
      "COUNT",
      std::to_string(count)};
  }
  return typed_impl<AutoClaim>(Borrow{*this}, std::move(command), claimed);
}

} // namespace weave::redis
