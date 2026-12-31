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
  auto shipments = co_await db.query_all<Shipment>("SELECT id, recipient FROM shipments WHERE id > ?", 40);

  for (const auto &shipment : shipments) {
    WEAVE_LOG_INFO("Shipment %lld for %s", static_cast<long long>(shipment.id), shipment.recipient.c_str());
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
- [Usage](docs/usage.md): queries, transactions, streaming, pooling, security and limits
- [Migrations](../database/docs/migrations.md)

The client is experimental and doesn't cover everything in MySQL's C API.
