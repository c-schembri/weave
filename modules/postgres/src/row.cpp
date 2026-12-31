#include <weave/postgres/connection.hpp>
#include "row_schema.hpp"
#include <weave/database/selection.hpp>
#include <algorithm>
#include <cstring>

namespace weave::pg {

namespace {

class DecodeCategory final : public std::error_category {
public:
  const char *name() const noexcept override
  {
    return "weave.postgres.decode";
  }

  std::string message(int code) const override
  {
    switch (static_cast<DecodeError>(code)) {
    case DecodeError::null_value:
      return "SQL NULL requires an optional target";
    case DecodeError::invalid_value:
      return "Invalid PostgreSQL primitive value";
    case DecodeError::out_of_range:
      return "PostgreSQL value or column index is out of range";
    case DecodeError::unsupported_type:
      return "Unsupported PostgreSQL primitive conversion";
    case DecodeError::missing_column:
      return "PostgreSQL column was not found";
    case DecodeError::ambiguous_column:
      return "PostgreSQL column name is ambiguous";
    case DecodeError::schema_mismatch:
      return "PostgreSQL column handle or decoder belongs to another schema";
    case DecodeError::no_rows:
      return "Expected one PostgreSQL row, received none";
    case DecodeError::too_many_rows:
      return "Expected at most one PostgreSQL row";
    case DecodeError::unexpected_shape:
      return "Unexpected PostgreSQL result kind or column count";
    }
    return "Unknown PostgreSQL decoding error";
  }
};

Result<std::size_t> find_column(const detail::RowSchema &schema, std::string_view name)
{
  auto selected = db::find_column(schema.columns, name);
  if (!selected) {
    const auto error = selected.error() == db::ColumnError::ambiguous ? DecodeError::ambiguous_column
                                                                      : DecodeError::missing_column;
    return std::unexpected(make_error_code(error));
  }
  return *selected;
}

u64 network_number(std::string_view bytes) noexcept
{
  u64 number = 0;
  for (unsigned char byte : bytes) {
    number = (number << 8) | byte;
  }
  return number;
}

} // namespace

std::error_code make_error_code(DecodeError error) noexcept
{
  static DecodeCategory category;
  return {static_cast<int>(error), category};
}

void detail::ValueText::release() noexcept
{
  if (owned_) {
    ResultStorage::deallocate(data_, std::size_t{size_} + 1);
  }
  data_ = nullptr;
  size_ = 0;
  owned_ = false;
}

void detail::ValueText::own(std::string_view text) noexcept
{
  weave::detail::require(text.size() <= std::numeric_limits<u32>::max());
  auto allocation = ResultStorage::allocate_first(ResultHeap::standard(), text.size() + 1, 1);
  // Only the bytes own this pool, so releasing them frees it.
  allocation.storage->release();
  data_ = static_cast<char *>(allocation.data);
  size_ = static_cast<u32>(text.size());
  owned_ = true;
  if (!text.empty()) {
    std::memcpy(data_, text.data(), text.size());
  }
  data_[text.size()] = '\0';
}

detail::ValueText::ValueText(std::string_view text) noexcept
{
  own(text);
}

detail::ValueText::ValueText(const ValueText &other) noexcept
{
  if (other.data_) {
    own(other);
  }
}

detail::ValueText::ValueText(ValueText &&other) noexcept
{
  if (other.owned_) {
    data_ = std::exchange(other.data_, nullptr);
    size_ = std::exchange(other.size_, 0);
    owned_ = std::exchange(other.owned_, false);
  } else if (other.data_) {
    own(other);
  }
}

detail::ValueText &detail::ValueText::operator=(const ValueText &other) noexcept
{
  if (this != &other) {
    ValueText copy{other};
    *this = std::move(copy);
  }
  return *this;
}

detail::ValueText &detail::ValueText::operator=(ValueText &&other) noexcept
{
  if (this != &other) {
    ValueText moved{std::move(other)};
    release();
    data_ = std::exchange(moved.data_, nullptr);
    size_ = std::exchange(moved.size_, 0);
    owned_ = std::exchange(moved.owned_, false);
  }
  return *this;
}

detail::ValueText::~ValueText()
{
  release();
}

void detail::ValueText::assign(std::string_view text) noexcept
{
  *this = ValueText{text};
}

const detail::ResultStorage *detail::ValueText::storage() const noexcept
{
  return owned_ ? &ResultStorage::owner(data_) : nullptr;
}

void detail::RowAccess::pack(Row &destination, const Row &source)
{
  if (source.empty()) {
    return;
  }

  std::size_t size = 0;
  for (const auto &value : source) {
    size += value.is_null() ? 0 : value.bytes().size() + 1;
  }

  auto arena = destination.get_allocator().arena();
  auto *output = arena.allocate_pooled(size);
  destination.reserve(source.size());
  for (const auto &value : source) {
    if (value.is_null()) {
      append(destination, nullptr, 0, value.format, value.type);
      continue;
    }
    const auto bytes = value.bytes();
    append(destination, output, bytes.size(), value.format, value.type);
    output = std::copy(bytes.begin(), bytes.end(), output);
    *output++ = '\0';
  }
}

Row::Row(const Row &other) : Base(), schema_(other.schema_)
{
  if (other.empty()) {
    return;
  }
  const auto heap = other.get_allocator().arena().heap();
  Base::operator=(Base{detail::ResultAllocator<Value>{detail::ResultArena::create(heap)}});
  detail::RowAccess::pack(*this, other);
}

Row &Row::operator=(const Row &other)
{
  if (this != &other) {
    *this = Row{other};
  }
  return *this;
}

Result<bool> Value::boolean_value() const noexcept
{
  auto text = bytes();
  if (format == Format::text) {
    if (text == "t") {
      return true;
    }
    if (text == "f") {
      return false;
    }
  } else if (type == 16) {
    if (text.size() == 1 && text[0] == '\1') {
      return true;
    }
    if (text.size() == 1 && text[0] == '\0') {
      return false;
    }
  } else {
    return std::unexpected(make_error_code(DecodeError::unsupported_type));
  }
  return std::unexpected(make_error_code(DecodeError::invalid_value));
}

Result<std::string_view> Value::text_value() const noexcept
{
  if (format == Format::text || type == 18 || type == 19 || type == 25 || type == 1042 || type == 1043) {
    return bytes();
  }
  return std::unexpected(make_error_code(DecodeError::unsupported_type));
}

Result<i64> Value::binary_number() const noexcept
{
  auto text = bytes();
  if (type == 21 && text.size() == 2) {
    return std::bit_cast<i16>(static_cast<u16>(network_number(text)));
  }
  if (type == 23 && text.size() == 4) {
    return std::bit_cast<i32>(static_cast<u32>(network_number(text)));
  }
  if (type == 20 && text.size() == 8) {
    return std::bit_cast<i64>(network_number(text));
  }
  if (type == 26 && text.size() == 4) {
    return static_cast<i64>(network_number(text));
  }
  if (type == 21 || type == 23 || type == 20 || type == 26) {
    return std::unexpected(make_error_code(DecodeError::invalid_value));
  }
  return std::unexpected(make_error_code(DecodeError::unsupported_type));
}

Result<double> Value::binary_floating() const noexcept
{
  auto text = bytes();
  if (type == 700 && text.size() == 4) {
    return static_cast<double>(std::bit_cast<float>(static_cast<u32>(network_number(text))));
  }
  if (type == 701 && text.size() == 8) {
    return std::bit_cast<double>(network_number(text));
  }
  if (type == 700 || type == 701) {
    return std::unexpected(make_error_code(DecodeError::invalid_value));
  }
  auto number = binary_number();
  if (!number) {
    return std::unexpected(number.error());
  }
  return static_cast<double>(*number);
}

bool Field::is_null() const noexcept
{
  weave::detail::require(
    value_ != nullptr && !error_,
    "is_null() was called on a missing PostgreSQL column; as<T>() reports it as an error");
  return value_->is_null();
}

std::string_view Field::bytes() const noexcept
{
  weave::detail::require(
    value_ != nullptr && !error_,
    "bytes() was called on a missing PostgreSQL column; as<T>() reports it as an error");
  return value_->bytes();
}

Field Row::operator[](std::size_t index) const & noexcept
{
  if (index >= size()) {
    return Field{make_error_code(DecodeError::out_of_range)};
  }
  return Field{Base::operator[](index)};
}

Field Row::operator[](std::string_view name) const & noexcept
{
  if (!schema_) {
    return Field{make_error_code(DecodeError::missing_column)};
  }
  auto index = find_column(*schema_, name);
  if (!index) {
    return Field{index.error()};
  }
  return (*this)[*index];
}

Field Row::operator[](const ColumnHandle &column) const & noexcept
{
  if (!schema_ || schema_ != column.schema_) {
    return Field{make_error_code(DecodeError::schema_mismatch)};
  }
  return (*this)[column.index_];
}

RowReader Row::reader() const & noexcept
{
  return RowReader{*this};
}

Field RowReader::next() noexcept
{
  if (remaining() == 0) {
    return Field{make_error_code(DecodeError::out_of_range)};
  }
  return (*row_)[position_++];
}

std::size_t RowReader::remaining() const noexcept
{
  return position_ < row_->size() ? row_->size() - position_ : 0;
}

Result<void> RowReader::skip(std::size_t count) noexcept
{
  if (count > remaining()) {
    return std::unexpected(make_error_code(DecodeError::out_of_range));
  }
  position_ += count;
  return {};
}

Result<ColumnHandle> ResultSet::column(std::string_view name) const
{
  if (!row_schema_) {
    return std::unexpected(make_error_code(DecodeError::missing_column));
  }
  auto index = find_column(*row_schema_, name);
  if (!index) {
    return std::unexpected(index.error());
  }
  return ColumnHandle{row_schema_, *index};
}

} // namespace weave::pg
