# MySQL

A native MySQL client. It doesn't use libmysqlclient or need a Runtime. Include `<weave/mysql.hpp>` and link
`weave::mysql`.

```cpp
#include <weave/mysql.hpp>
#include <weave/log.hpp>
#include <string>
#include <utility>

struct Shipment {
  weave::i64 id;
  std::string recipient;
};

weave::Task<void> example(weave::mysql::Options options)
{
  auto db = co_await weave::mysql::connect(std::move(options));
  auto result = co_await db.execute("SELECT 42 AS id, 'Ada' AS recipient");

  for (const auto &row : result.rows) {
    auto shipment = row.as<Shipment>();
    if (!shipment) {
      co_await weave::fail(shipment.error());
    }

    WEAVE_LOG_INFO("Shipment %lld for %s", static_cast<long long>(shipment->id), shipment->recipient.c_str());
  }

  co_await db.disconnect();
}
```

Struct members are matched to columns by name, so there is nothing to register.

- **TLS is required and verified by default.**
- One connection runs one query at a time. Use a [pool](docs/usage.md#pooling) for more.
- Finish every query before you destroy its connection.

## Learn More

- [Examples](examples/README.md)
- [Usage](docs/usage.md): parameters, streaming, pooling, security and limits
- [Migrations](../database/docs/migrations.md)

The client is experimental and doesn't cover everything in MySQL's C API.
