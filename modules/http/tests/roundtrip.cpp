#include <weave/http.hpp>
#include <algorithm>
#include <cstdint>
#include <cstdlib>

// Generate application data, not wire input. Check the public encoder/decoder
// contract with repeated names, quoted metadata, empty values and binary files.
extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t *data, std::size_t size)
{
  namespace http = weave::http;
  if (!size || size > 32768) {
    return 0;
  }
  std::string binary(reinterpret_cast<const char *>(data), size);
  auto name = binary.substr(0, std::min<std::size_t>(size, 64));
  for (char &c : name) {
    if (static_cast<unsigned char>(c) < 32 || c == 127 || c == '"' || c == '\\') {
      c = '_';
    }
  }
  auto split = data[0] % (size + 1);
  std::vector<http::Part> parts{
    {name, binary.substr(0, split)},
    {name, binary.substr(split), name, "application/octet-stream"}};
  auto encoded = http::multipart("/upload", parts);
  if (!encoded) {
    return 0; // The encoder may reject a boundary collision.
  }
  auto decoded = http::parse_multipart(*encoded);
  if (!decoded || decoded->size() != parts.size()) {
    std::abort();
  }
  for (std::size_t i = 0; i < parts.size(); ++i) {
    const auto &before = parts[i];
    const auto &after = (*decoded)[i];
    if (before.name != after.name || before.filename != after.filename || before.data != after.data ||
      before.content_type != after.content_type) {
      std::abort();
    }
  }
  std::ranges::replace(binary, '\0', ' ');
  auto form = http::form("/", {{"key", binary}});
  if (!form) {
    std::abort();
  }
  http::Request request;
  request.target = "/?" + form->body;
  if (request.query("key") != binary) {
    std::abort();
  }
  return 0;
}
