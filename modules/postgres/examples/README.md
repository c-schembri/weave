# PostgreSQL Examples

Start with [simple_struct.cpp](queries/simple_struct.cpp): connect, run a query, and read rows into a struct.

| Source | Program | Shows |
| --- | --- | --- |
| [queries/simple_struct.cpp](queries/simple_struct.cpp) | `postgres_simple_struct` | Rows into structs |
| [queries/primitives.cpp](queries/primitives.cpp) | `postgres_primitives` | Single fields and NULL |
| [queries/borrowed.cpp](queries/borrowed.cpp) | `postgres_borrowed` | Prepared statements, fewer copies, and COPY |
| [queries/struct.cpp](queries/struct.cpp) | `postgres_struct` | Faster mapping for many rows |
| [queries/shared_mapping.cpp](queries/shared_mapping.cpp) | `postgres_shared_mapping` | Column names that differ from members |
| [connections/pool.cpp](connections/pool.cpp) | `postgres_pool` | A connection pool |
| [migrations/main.cpp](migrations/main.cpp) | `postgres_migrations` | Schema migrations |

```sh
cmake -S . -B build/postgres-examples -DWEAVE_MODULES=postgres -DWEAVE_BUILD_EXAMPLES=ON
cmake --build build/postgres-examples --config Release --parallel 4
./build/postgres-examples/postgres_simple_struct "host=localhost user=app dbname=shipping"
```

- With Visual Studio, the programs are in `build/postgres-examples/Release/`.
- Without an argument, they use your `PG*` environment variables and PostgreSQL config files.
- TLS is verified, so a private CA must be [configured](../docs/connections.md#tls-modes).
- Only the migration example changes tables. Run it against a database made for it.

If CMake can't find OpenSSL or ICU, see the [build guide](../../../docs/build.md).
