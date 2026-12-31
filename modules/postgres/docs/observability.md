# PostgreSQL Results And Diagnostics

- [Results](#results): [fields](#primitive-access), [structs](#struct-access), [copies and memory](#copies-and-storage)
- [Encoding](#encoding) and [printing results](#print-a-result)
- [Diagnostics](#diagnostics) and [metadata](#metadata)
- [Notices and notifications](#notices-and-notifications)
- [Lifecycle events](#lifecycle-events) and [protocol tracing](#protocol-tracing)

Except for `last_error()`, `last_failure()` and `wait_notification()`, the connection methods here are on
`db.advanced()`.

## Results

A `ResultSet` owns its rows, columns and command tag, and outlives the connection. Its kind tells you what
it is: rows, a command without rows, an empty query, a description, or part of a larger result.

`inserted_oid()` is not the new row's ID. To get that, use `INSERT ... RETURNING id`.

### Primitive Access

Pick a field by index, by name, or with a handle from `result.column("name")`:

```cpp
auto id = row["id"].as<weave::i64>();
auto note = row["note"].optional<std::string_view>();
```

| Call | Gives you |
| --- | --- |
| `as<T>()` | Any supported type |
| `integer<T>()`, `floating<T>()`, `boolean()` | Numbers and booleans |
| `text()` | A view into the row |
| `string()` | Your own copy |
| `optional<T>()` | Empty for NULL |
| `bytes()` | The raw value |

Each returns a `Result`:

- NULL fails unless you ask for an optional.
- Numbers that don't fit fail; they are never cut off.
- Reading a `numeric` as a `double` can lose precision. Read it as text if that matters.
- Names must match exactly, including case. If two columns have the same name, the lookup fails.
- Views stop working when the row is changed or destroyed.

`row.reader()` steps through fields in order with `next<T>()`.

`column_index(name)` works differently: it follows SQL rules, ignoring case for unquoted names, and returns
the first match.

### Struct Access

`row.as<T>()` fills a struct by matching column names to member names. Extra columns are ignored. Missing
ones fail, even for optional members.

It works for simple structs whose members are all public, writable numbers, booleans, text or optionals of
those. There is a limit of 200 members. Structs with base classes, constructors, arrays, references or
nested structs need a mapping.

For many rows, look up the columns once:

```cpp
auto decoder = co_await weave::unwrap(result.decoder<Shipment>());
for (const auto &row : result.rows) {
  auto shipment = co_await weave::unwrap(decoder.decode(row));
}
```

A `string_view` member points into the row, so keep the row alive.

If names differ, or the struct isn't simple, add a mapping:

```cpp
struct Recipient {
  weave::i64 key;
  std::string name;
};

template <>
struct weave::pg::RowTraits<Recipient> {
  static constexpr auto fields = std::tuple{
    weave::pg::field("id", &Recipient::key),
    weave::pg::field("recipient", &Recipient::name)
  };
};
```

Members you leave out keep their default values. To share a mapping with MySQL, use `weave::db::RowTraits`.

### Copies And Storage

- `result.copy()` makes an independent copy. `ResultCopyOptions` can leave out rows or columns.
- Each row keeps its values together in one block. Copying or moving a single value out of a row makes its
  own copy, so it doesn't hold on to the whole result.
- Text inside a `Value` can be replaced or edited in place, but not made longer. Convert it to `std::string`
  first.
- Result text and lists behave like `std::string` and `std::vector`, but are different types. Convert them
  explicitly:

```cpp
std::string owned{result.command};
auto columns = static_cast<std::vector<weave::pg::Column>>(result.columns);
```

`memory_size()` estimates how much memory a result uses. It isn't exact, and memory shared by two results
counts in both.

## Encoding

Weave checks text but doesn't convert it. PostgreSQL does any conversion, based on the client encoding.

- `set_client_encoding` changes the encoding and confirms the server accepted it.
- `validate_text` checks a whole string in any of the 42 supported encodings.
- `escape_literal` and `escape_identifier` return quoted text. Prefer parameters where you can.
- `encode_bytea` and `decode_bytea` convert binary data. The result still needs quoting to go in SQL.

### Print A Result

`ResultSet::format` produces a table, delimited text or HTML for people to read. Delimited output is **not
safe to read back as CSV**.

## Diagnostics

An SQL error's `message()` names the problem, such as `PostgreSQL error 42P01: undefined_table`. For the
server's own words, use `last_error()`.

| Call | Tells you |
| --- | --- |
| `sqlstate(error)` | The SQLSTATE code of an SQL error |
| `last_error()` | The server's full error message |
| `last_failure()` | What broke, including after the connection closed |

Check these after all Tasks have finished. An old failure stays until a new one replaces it.

To see every connection attempt, with timings and errors, pass a `ConnectionReport` to `connect` or `reset`.
Keep it alive until the Task finishes.

`Diagnostic::format()` turns an error into text, and can point at the position in your SQL. Give it the
right encoding, and the query if you want the position. **Server messages can contain private data**, so
think before you log them.

## Metadata

| Call | Shows |
| --- | --- |
| `info()` | Server address, user, database, version and TLS details |
| `configuration()` | The settings used to connect, without passwords |
| `transaction()` | Idle, in a transaction, failed, busy or unknown |

`info()` needs an idle, open connection. The user it shows is the login name, not the current role.

## Notices And Notifications

**Notices** are messages from the server. **Notifications** come from `LISTEN` and `NOTIFY`. Both are queued
until you call `take_notices()` or `take_notifications()`. A full queue is an error, not silent loss.

To wait for a notification, use `wait_notification()` on a connection you use for nothing else. Weave
doesn't listen in the background.

`on_notice` and `on_notification` call your function straight away instead of queueing. Keep it short, don't
throw, and don't use the connection inside it. Pools remove these handlers when a connection is returned.

## Lifecycle Events

`on_event(name, handler)` attaches your own data to connections and results, like libpq's event system. Most
programs don't need it.

- Handlers run when a connection is reset or destroyed, and when a result is created, copied or destroyed.
- They must not throw, use the connection, or copy or destroy the object they are told about.
- If a handler fails while a result is created or copied, only that handler is skipped. The query still
  succeeds.
- `set_event_data` and `event_data` store and read your data.
- `attach_events` adds handlers to a result you built yourself.

## Protocol Tracing

`on_trace` reports each message to and from the server. Pass one to `connect` to include startup.

- By default you see only message types and sizes.
- Application mode also shows content, up to a limit. This **includes your SQL, parameters and rows**.
- Login messages are never shown.
- An outgoing message is reported when it is sent, which doesn't prove it arrived.
