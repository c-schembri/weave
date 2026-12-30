# MySQL Examples

Start with [query.cpp](query.cpp): connect, run a query, and read rows into a struct.

| Source | Program | Shows |
| --- | --- | --- |
| [query.cpp](query.cpp) | `mysql_query` | Rows into structs |
| [primitives.cpp](primitives.cpp) | `mysql_primitives` | Single fields and NULL |
| [prepared.cpp](prepared.cpp) | `mysql_prepared` | Prepared statements and fewer copies |
| [stream.cpp](stream.cpp) | `mysql_stream` | Rows as they arrive |
| [batch.cpp](batch.cpp) | `mysql_batch` | Several commands, one of which fails on purpose |
| [pool.cpp](pool.cpp) | `mysql_pool` | A connection pool |
| [blocking.cpp](blocking.cpp) | `mysql_blocking` | Blocking calls |
| [tls.cpp](tls.cpp) | `mysql_tls` | A private CA |
| [migrations/main.cpp](migrations/main.cpp) | `mysql_migrations` | Schema migrations |

```sh
cmake -S . -B build/mysql-examples -DWEAVE_MODULES=mysql -DWEAVE_BUILD_EXAMPLES=ON
cmake --build build/mysql-examples --config Release --parallel 4
```

The programs are in `build/mysql-examples/modules/mysql/examples/`, or its `Release/` folder on Windows.

They connect as `weave` to `127.0.0.1:3306`, with the password from `MYSQL_PASSWORD`. Pass a different port
as an argument. The server's certificate must be trusted and valid for `127.0.0.1`. For a private CA:

```sh
./build/mysql-examples/modules/mysql/examples/mysql_tls /path/to/ca.pem 3306
```

Only the migration example changes tables. It needs a `shipping` database made for it.
