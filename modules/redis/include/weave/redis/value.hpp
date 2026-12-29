#pragma once

#include <weave/types.hpp>
#include <string>
#include <vector>

namespace weave::redis {

/// RESP2/RESP3 reply types; null bulk strings and null arrays remain distinct from empty values.
enum class ValueKind {
  simple_string,
  bulk_string,
  integer,
  array,
  error,
  null_bulk,
  null_array,
  null,
  boolean,
  real,
  big_number,
  bulk_error,
  verbatim_string,
  map,
  set,
  push
};

/// Owning reply tree, independent of the connection and subsequent commands.
/// text holds strings/errors/exact big numbers; integer, real and boolean hold their corresponding scalars.
/// elements holds arrays/sets/pushes or alternating map keys/values. attributes holds alternating metadata pairs.
/// Verbatim format is the three-byte encoding label; text excludes that label and its colon.
/// Nested errors (for example inside EXEC) remain values; top-level errors fail execute().
struct Value {
  ValueKind kind = ValueKind::null_bulk;
  std::string text;
  i64 integer = 0;
  f64 real = 0;
  bool boolean = false;
  std::string format;
  std::vector<Value> elements;
  std::vector<Value> attributes;
};

/// Owning binary-safe command arguments, with the command name first.
using Command = std::vector<std::string>;

/// Owning last top-level server error. code is its first space-delimited word; message retains the full reply.
struct Failure {
  std::string code;
  std::string message;
};

} // namespace weave::redis
