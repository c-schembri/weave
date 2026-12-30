# Database Migrations

Write schema changes in C++, one file each, and apply them in order. Works with PostgreSQL and MySQL.

Weave never changes your schema by itself, and doesn't derive it from your structs.

- [Write a migration](#write-a-migration), [add it to CMake](#add-it-to-cmake) and [run it](#run-it)
- [Available operations](#operations)
- [Rules](#rules) and [when something fails](#when-something-fails)
- [Custom SQL](#custom-sql)
- [MySQL differences](#mysql)

## Write A Migration

```text
migrations/
  0001_create_shipments.cpp
  0002_add_shipment_weight.cpp
  0003_add_shipment_tracking.cpp
```

The file name, function name, version and migration name must all match:

```cpp
#include <weave/database/migrations.hpp>

namespace db = weave::db;
namespace schema = weave::db::schema;

db::Migration migration_0001()
{
  return db::migration(
    1, "create_shipments",
    schema::create_table(
      "shipments",
      schema::identity("id").primary_key(),
      schema::text("recipient").not_null()
    )
  ).rollback(schema::drop_table("shipments"));
}
```

For bigger changes, separate `up` and `down` lists are easier to read. Both run in the order you write
them:

```cpp
db::Migration migration_0003()
{
  return {
    .version = 3,
    .name = "add_shipment_tracking",

    .up =
      {
        schema::add_column("shipments", schema::text("tracking_code").nullable()),
        schema::create_index("shipments_tracking_idx", "shipments", "tracking_code"),
      },

    .down =
      {
        schema::drop_index("shipments_tracking_idx"),
        schema::drop_column("shipments", "tracking_code"),
      },
  };
}
```

## Add It To CMake

```cmake
find_package(weave REQUIRED COMPONENTS postgres)
add_executable(my_app main.cpp)
target_link_libraries(my_app PRIVATE weave::postgres)

weave_add_migrations(TARGET my_app
  DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/migrations" NAME app_migrations)
```

This finds the files, sorts them by version and generates `app_migrations.hpp`. Without CMake, list them
yourself with `db::migrations(...)`.

## Run It

```cpp
#include <weave/postgres.hpp>
#include "app_migrations.hpp"

auto migrations = app_migrations();
auto report = co_await weave::db::migrate(connection, migrations);
```

| Call | What it does |
| --- | --- |
| `migrate(connection, migrations)` | Applies everything new. Safe to run again |
| `migrate(connection, migrations, {.target = 2})` | Stops at version 2. Never goes backwards |
| `migration_status(connection, migrations)` | Lists applied and pending versions, without changing anything |
| `rollback(connection, migrations, {.steps = 1})` | Undoes the latest versions, using their `down` steps |

Complete examples: [PostgreSQL](../../postgres/examples/migrations/main.cpp) and
[MySQL](../../mysql/examples/migrations/main.cpp).

## Operations

| Kind | Available |
| --- | --- |
| Tables | `create_table`, `drop_table`, `rename_table` |
| Columns | `add_column`, `drop_column`, `rename_column` |
| Numbers | `identity`, `int16`, `int32`, `int64`, `float32`, `float64`, `decimal`, `boolean` |
| Text and binary | `text`, `varchar`, `binary` |
| Dates | `date`, `timestamp` |
| Column options | `not_null`, `nullable`, `primary_key`, `unique`, `default_value` |
| Constraints | `primary_key`, `unique`, `foreign_key(...).references(...)` with `on_delete` and `on_update` |
| Indexes | `create_index(...)`, optionally `.unique()`, and `drop_index` |
| Other schemas | `schema::qualified("app", "shipments")` |

A string `default_value` is always text, never an SQL expression. Types can differ slightly between
databases. Anything a database can't do fails before it changes anything.

## Rules

- **Never edit a migration that has been applied**, and never add an older version. Weave checks a hash of
  each one.
- Use a connection that does nothing else during the run, with no open transaction.
- Keep the connection and the migration list alive until the run finishes.
- The schema must already exist, and the user needs permission to change it.
- Use the same history settings on every deployment.

A lock stops two runners using the same history from running at once. It doesn't stop other programs from
changing tables. `MigrationOptions` sets how long to wait for it.

PostgreSQL needs version 10+ and UTF-8 client encoding.

## When Something Fails

On PostgreSQL, each migration runs in its own transaction. If one fails, it is undone, and earlier ones
stay. If the connection is lost, the migration may or may not have been applied. Reconnect and check
`migration_status` before you decide what to do.

`MigrationOptions::failure` and `RollbackOptions::failure` tell you which version failed, and why.

**Migrations without a transaction** can stop halfway. Weave marks them first, and refuses to run again
until you:

1. Look at what actually changed.
2. Finish or undo it by hand.
3. Correct the history row, with no migration running.

Don't just delete the marker and try again.

## Custom SQL

`db::sql(db::Vendor::postgres, sql)` runs one statement as you wrote it. Don't use it to start or end
transactions, touch the migration history or lock, or change the client encoding.

Some statements can't run in a transaction, such as `CREATE INDEX CONCURRENTLY`. Add `.nontransactional()`
to those migrations.

## MySQL

MySQL can't undo schema changes in a transaction. So:

- Set `.transaction = db::MigrationTransaction::none` in **every** migration. Others are refused.
- After a failure, always follow the manual steps above.
- Drop indexes with `schema::drop_index(table, index)`.
- Use `db::Vendor::mysql` for custom SQL.
- An `identity` column needs a key.
- Keep autocommit on.

| Limit | Value |
| --- | --- |
| Names | 64 bytes |
| `varchar` | 16,383 characters |
| `decimal` | Precision 65, scale 30 |

MySQL can still reject something that Weave accepted, for example because of its SQL mode.
