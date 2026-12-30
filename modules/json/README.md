# JSON

Convert structs to and from JSON. Include `<weave/json.hpp>` and link `weave::json`. It uses a bundled copy
of Glaze 9.0.0, so there is nothing else to install.

```cpp
struct Shipment {
  int id;
  double weight;
  bool delivered;
};

auto shipment = weave::json::read<Shipment>(R"({"id":42,"weight":3.5,"delivered":false})");
if (!shipment) {
  return weave::report_error(shipment.error());
}

std::string output;
auto status = weave::json::write(*shipment, output);
```

Plain structs need no setup. To rename fields, specialize `glz::meta` from `<glaze/json.hpp>`.

| Call | Use it to |
| --- | --- |
| `read<T>(text)` | Get a new value |
| `read(value, text)` | Fill an existing value |
| `write(value)` | Get a new string |
| `write(value, string)` | Reuse a string's memory |
| `write(value, span<char>)` | Write into a fixed buffer. Returns the length, with no terminating NUL |

All of them are synchronous and return a `Result`. Pass a `Failure *` last for the error message and byte
offset.

## Good To Know

- Unknown fields fail. To skip them, for example when another service may add fields, pass
  `weave::json::ignore_unknown` after the text.
- Missing fields keep their existing or default value.
- A failed call can leave the value or output partly filled.
- `string_view` fields point into the input text, so keep it alive.
- Don't read into, or write over, memory the value itself uses.
- Leave spare room in fixed buffers. Glaze may need more than the final size.
- Duplicate keys are not rejected and field sizes are not limited. Check untrusted input yourself.
- Don't mix Glaze versions in one program.

See the [complete example](examples/struct.cpp).
