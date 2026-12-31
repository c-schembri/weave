# MySQL

A native MySQL client. It doesn't use libmysqlclient or need a Runtime. Include `<weave>` and link
`weave::mysql`.

```cpp
#include <weave>
#include <string>

struct Shipment {
  weave::i64 id;
  std::string recipient;
};

weave::Task<void> example()
{
  auto db = co_await weave::mysql::connect("mysql://app:secret@db.example/shipping");
  auto shipments = co_await db.query_all<Shipment>("SELECT id, recipient FROM shipments WHERE id > ?", 40);

  for (const auto &shipment : shipments) {
    WEAVE_LOG_INFO("Shipment {} for {}", shipment.id, shipment.recipient);
  }

  co_await db.disconnect();
}
```

Struct members are matched to columns by name, so there is nothing to register.

- **TLS is required and verified by default.**
- One connection runs one query at a time. Use a [pool](docs/usage.md#pooling) for more; it has the same query
  calls.
- Finish every query before you destroy its connection.

## Learn More

- [Examples](examples/README.md)
- [Usage](docs/usage.md): queries, transactions, streaming, pooling, security and limits
- [Migrations](../database/docs/migrations.md)

The client is experimental and doesn't cover everything in MySQL's C API.
