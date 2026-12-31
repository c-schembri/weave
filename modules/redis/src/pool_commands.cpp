#include <weave/redis/pool.hpp>

namespace weave::redis {

// A typed command leaves no session state behind, so the next borrower can skip the reset. A raw one might.
template <class T, class F>
Task<T> Pool::run(Task<PooledConnection> acquiring, F command, bool dirty)
{
  auto connection = co_await std::move(acquiring);
  auto result = co_await as_result(command(*connection));
  connection.return_connection(false, dirty);
  if (!result) {
    co_await fail(result.error());
  }
  if constexpr (!std::is_void_v<T>) {
    co_return std::move(*result);
  }
}

Task<Value> Pool::execute(std::vector<std::string> arguments)
{
  auto command = [arguments = std::move(arguments)](Connection &connection) mutable {
    return connection.execute(std::move(arguments));
  };
  return run<Value>(acquire(), std::move(command), true);
}

Task<std::vector<Value>> Pool::pipeline(std::vector<Command> commands)
{
  auto command = [commands = std::move(commands)](Connection &connection) mutable {
    return connection.pipeline(std::move(commands));
  };
  return run<std::vector<Value>>(acquire(), std::move(command), true);
}

Task<Value> Pool::transaction(std::vector<Command> commands)
{
  auto command = [commands = std::move(commands)](Connection &connection) mutable {
    return connection.transaction(std::move(commands));
  };
  return run<Value>(acquire(), std::move(command), true);
}

Task<std::optional<std::string>> Pool::get(std::string key)
{
  auto command = [key = std::move(key)](Connection &connection) mutable {
    return connection.get(std::move(key));
  };
  return run<std::optional<std::string>>(acquire(), std::move(command), false);
}

Task<void> Pool::set(std::string key, std::string value)
{
  auto command = [key = std::move(key), value = std::move(value)](Connection &connection) mutable {
    return connection.set(std::move(key), std::move(value));
  };
  return run<void>(acquire(), std::move(command), false);
}

Task<bool> Pool::set(std::string key, std::string value, SetOptions options)
{
  auto command = [key = std::move(key), value = std::move(value), options = std::move(options)](
                   Connection &connection) mutable {
    return connection.set(std::move(key), std::move(value), std::move(options));
  };
  return run<bool>(acquire(), std::move(command), false);
}

Task<i64> Pool::del(std::vector<std::string> keys)
{
  auto command = [keys = std::move(keys)](Connection &connection) mutable {
    return connection.del(std::move(keys));
  };
  return run<i64>(acquire(), std::move(command), false);
}

Task<i64> Pool::exists(std::vector<std::string> keys)
{
  auto command = [keys = std::move(keys)](Connection &connection) mutable {
    return connection.exists(std::move(keys));
  };
  return run<i64>(acquire(), std::move(command), false);
}

Task<i64> Pool::increment(std::string key, i64 amount)
{
  auto command = [key = std::move(key), amount](Connection &connection) mutable {
    return connection.increment(std::move(key), amount);
  };
  return run<i64>(acquire(), std::move(command), false);
}

Task<bool> Pool::expire(std::string key, std::chrono::seconds lifetime)
{
  auto command = [key = std::move(key), lifetime](Connection &connection) mutable {
    return connection.expire(std::move(key), lifetime);
  };
  return run<bool>(acquire(), std::move(command), false);
}

Task<i64> Pool::ttl(std::string key)
{
  auto command = [key = std::move(key)](Connection &connection) mutable {
    return connection.ttl(std::move(key));
  };
  return run<i64>(acquire(), std::move(command), false);
}

Task<std::vector<std::optional<std::string>>> Pool::mget(std::vector<std::string> keys)
{
  auto command = [keys = std::move(keys)](Connection &connection) mutable {
    return connection.mget(std::move(keys));
  };
  return run<std::vector<std::optional<std::string>>>(acquire(), std::move(command), false);
}

Task<void> Pool::mset(Fields values)
{
  auto command = [values = std::move(values)](Connection &connection) mutable {
    return connection.mset(std::move(values));
  };
  return run<void>(acquire(), std::move(command), false);
}

Task<ScanPage> Pool::scan(std::string cursor, ScanOptions options)
{
  auto command = [cursor = std::move(cursor), options = std::move(options)](Connection &connection) mutable {
    return connection.scan(std::move(cursor), std::move(options));
  };
  return run<ScanPage>(acquire(), std::move(command), false);
}

Task<std::optional<std::string>> Pool::hget(std::string key, std::string field)
{
  auto command = [key = std::move(key), field = std::move(field)](Connection &connection) mutable {
    return connection.hget(std::move(key), std::move(field));
  };
  return run<std::optional<std::string>>(acquire(), std::move(command), false);
}

Task<i64> Pool::hset(std::string key, Fields fields)
{
  auto command = [key = std::move(key), fields = std::move(fields)](Connection &connection) mutable {
    return connection.hset(std::move(key), std::move(fields));
  };
  return run<i64>(acquire(), std::move(command), false);
}

Task<Fields> Pool::hgetall(std::string key)
{
  auto command = [key = std::move(key)](Connection &connection) mutable {
    return connection.hgetall(std::move(key));
  };
  return run<Fields>(acquire(), std::move(command), false);
}

Task<i64> Pool::hdel(std::string key, std::vector<std::string> fields)
{
  auto command = [key = std::move(key), fields = std::move(fields)](Connection &connection) mutable {
    return connection.hdel(std::move(key), std::move(fields));
  };
  return run<i64>(acquire(), std::move(command), false);
}

Task<i64> Pool::lpush(std::string key, std::vector<std::string> values)
{
  auto command = [key = std::move(key), values = std::move(values)](Connection &connection) mutable {
    return connection.lpush(std::move(key), std::move(values));
  };
  return run<i64>(acquire(), std::move(command), false);
}

Task<i64> Pool::rpush(std::string key, std::vector<std::string> values)
{
  auto command = [key = std::move(key), values = std::move(values)](Connection &connection) mutable {
    return connection.rpush(std::move(key), std::move(values));
  };
  return run<i64>(acquire(), std::move(command), false);
}

Task<std::vector<std::string>> Pool::lrange(std::string key, i64 first, i64 last)
{
  auto command = [key = std::move(key), first, last](Connection &connection) mutable {
    return connection.lrange(std::move(key), first, last);
  };
  return run<std::vector<std::string>>(acquire(), std::move(command), false);
}

Task<i64> Pool::sadd(std::string key, std::vector<std::string> members)
{
  auto command = [key = std::move(key), members = std::move(members)](Connection &connection) mutable {
    return connection.sadd(std::move(key), std::move(members));
  };
  return run<i64>(acquire(), std::move(command), false);
}

Task<i64> Pool::srem(std::string key, std::vector<std::string> members)
{
  auto command = [key = std::move(key), members = std::move(members)](Connection &connection) mutable {
    return connection.srem(std::move(key), std::move(members));
  };
  return run<i64>(acquire(), std::move(command), false);
}

Task<std::vector<std::string>> Pool::smembers(std::string key)
{
  auto command = [key = std::move(key)](Connection &connection) mutable {
    return connection.smembers(std::move(key));
  };
  return run<std::vector<std::string>>(acquire(), std::move(command), false);
}

Task<i64> Pool::zadd(std::string key, std::vector<ScoredMember> members)
{
  auto command = [key = std::move(key), members = std::move(members)](Connection &connection) mutable {
    return connection.zadd(std::move(key), std::move(members));
  };
  return run<i64>(acquire(), std::move(command), false);
}

Task<std::vector<std::string>> Pool::zrange(std::string key, i64 first, i64 last)
{
  auto command = [key = std::move(key), first, last](Connection &connection) mutable {
    return connection.zrange(std::move(key), first, last);
  };
  return run<std::vector<std::string>>(acquire(), std::move(command), false);
}

Task<std::optional<f64>> Pool::zscore(std::string key, std::string member)
{
  auto command = [key = std::move(key), member = std::move(member)](Connection &connection) mutable {
    return connection.zscore(std::move(key), std::move(member));
  };
  return run<std::optional<f64>>(acquire(), std::move(command), false);
}

Task<i64> Pool::publish(std::string channel, std::string payload)
{
  auto command = [channel = std::move(channel), payload = std::move(payload)](Connection &connection) mutable {
    return connection.publish(std::move(channel), std::move(payload));
  };
  return run<i64>(acquire(), std::move(command), false);
}

Task<std::string> Pool::xadd(std::string key, Fields fields, StreamAddOptions options)
{
  auto command = [key = std::move(key), fields = std::move(fields), options = std::move(options)](
                   Connection &connection) mutable {
    return connection.xadd(std::move(key), std::move(fields), std::move(options));
  };
  return run<std::string>(acquire(), std::move(command), false);
}

} // namespace weave::redis
