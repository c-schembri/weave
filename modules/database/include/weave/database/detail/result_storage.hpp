#pragma once

#include <weave/task.hpp>
#include <atomic>
#include <cstddef>
#include <concepts>
#include <cstring>
#include <cstdlib>
#include <weave/core/detail/format.hpp>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace weave::db::detail {

struct ResultHeap {
  void *state = nullptr;
  void *(*allocate)(void *, std::size_t, std::size_t) noexcept;
  void (*deallocate)(void *, void *, std::size_t, std::size_t) noexcept;

  static void *reserve(void *, std::size_t size, std::size_t alignment) noexcept
  {
    if (alignment <= __STDCPP_DEFAULT_NEW_ALIGNMENT__) {
      return ::operator new(size, std::nothrow);
    }
    return ::operator new(size, std::align_val_t{alignment}, std::nothrow);
  }

  static void release(void *, void *data, std::size_t, std::size_t alignment) noexcept
  {
    if (alignment <= __STDCPP_DEFAULT_NEW_ALIGNMENT__) {
      ::operator delete(data);
    } else {
      ::operator delete(data, std::align_val_t{alignment});
    }
  }

  static ResultHeap standard() noexcept
  {
    return {nullptr, reserve, release};
  }
};

using weave::detail::require;

// Backing storage for one result. Small requests share growing chunks; larger ones own a heap block.
class ResultStorage {
  struct Block {
    Block *next = nullptr;
    Block *previous = nullptr;
    ResultStorage *owner = nullptr;
    std::size_t size = 0;
    std::size_t alignment = 0;
    bool dedicated = false;
    bool embedded = false;
  };

  static constexpr std::size_t first_chunk = 256;
  static constexpr std::size_t largest_chunk = 32 * 1024;
  static constexpr std::size_t largest_shared = 4 * 1024;

  ResultHeap heap_;
  std::atomic<std::size_t> references_{1};
  std::atomic<std::size_t> bytes_{sizeof(ResultStorage)};
  std::mutex mutex_;
  Block *blocks_ = nullptr;
  Block *chunk_ = nullptr;
  std::uintptr_t cursor_ = 0;
  std::uintptr_t limit_ = 0;
  std::size_t next_chunk_ = first_chunk;

  explicit ResultStorage(ResultHeap heap) noexcept : heap_(heap)
  {
  }

  static std::size_t aligned_size(std::size_t size, std::size_t alignment) noexcept
  {
    require(size <= std::numeric_limits<std::size_t>::max() - (alignment - 1));
    return (size + alignment - 1) & ~(alignment - 1);
  }

  // Sanitizers see each shared allocation separately, with its prefix acting as a redzone.
  static void poison(const void *data, std::size_t size) noexcept
  {
#if defined(WEAVE_DETAIL_ASAN)
    ASAN_POISON_MEMORY_REGION(data, size);
#else
    (void)data;
    (void)size;
#endif
  }

  static void unpoison(const void *data, std::size_t size) noexcept
  {
#if defined(WEAVE_DETAIL_ASAN)
    ASAN_UNPOISON_MEMORY_REGION(data, size);
#else
    (void)data;
    (void)size;
#endif
  }

  static void *prefix(void *data) noexcept
  {
    return static_cast<std::byte *>(data) - sizeof(Block *);
  }

  static void publish(void *data, Block *block) noexcept
  {
    std::memcpy(prefix(data), &block, sizeof(block));
  }

  void link(Block *block) noexcept
  {
    block->owner = this;
    block->next = blocks_;
    if (blocks_) {
      blocks_->previous = block;
    }
    blocks_ = block;
  }

  void unlink(Block *block) noexcept
  {
    if (block->previous) {
      block->previous->next = block->next;
    } else {
      blocks_ = block->next;
    }
    if (block->next) {
      block->next->previous = block->previous;
    }
  }

  Block *reserve_block(std::size_t size, std::size_t alignment)
  {
    require(size <= std::numeric_limits<std::size_t>::max() - bytes_.load(std::memory_order_relaxed));
    auto *memory = heap_.allocate(heap_.state, size, alignment);
    require(memory != nullptr);
    auto *block = ::new (memory) Block;
    block->size = size;
    block->alignment = alignment;
    link(block);
    bytes_.fetch_add(size, std::memory_order_relaxed);
    return block;
  }

  void *allocate_dedicated(std::size_t size, std::size_t alignment)
  {
    const auto offset = aligned_size(sizeof(Block) + sizeof(Block *), alignment);
    require(size <= std::numeric_limits<std::size_t>::max() - offset);
    auto *block = reserve_block(offset + size, alignment);
    block->dedicated = true;
    auto *data = reinterpret_cast<std::byte *>(block) + offset;
    publish(data, block);
    return data;
  }

  // While a pool is small, a larger request gets an exact block instead of leaving a new chunk mostly empty.
  bool shareable(std::size_t size, std::size_t alignment) const noexcept
  {
    if (size > largest_shared || alignment > largest_shared) {
      return false;
    }
    if (size <= next_chunk_ / 4) {
      return true;
    }
    const auto start = aligned_size(cursor_ + sizeof(Block *), alignment);
    return chunk_ && start <= limit_ && size <= limit_ - start;
  }

  // Only called for bounded sizes and alignments, so address arithmetic cannot wrap.
  void *allocate_shared(std::size_t size, std::size_t alignment)
  {
    auto start = aligned_size(cursor_ + sizeof(Block *), alignment);
    if (!chunk_ || start > limit_ || size > limit_ - start) {
      const auto needed = sizeof(Block) + sizeof(Block *) + alignment + size;
      const auto capacity = (std::max)(next_chunk_, needed);
      chunk_ = reserve_block(capacity, alignof(std::max_align_t));
      next_chunk_ = (std::min)(largest_chunk, next_chunk_ * 2);
      cursor_ = reinterpret_cast<std::uintptr_t>(chunk_) + sizeof(Block);
      limit_ = reinterpret_cast<std::uintptr_t>(chunk_) + capacity;
      poison(chunk_ + 1, capacity - sizeof(Block));
      start = aligned_size(cursor_ + sizeof(Block *), alignment);
    }

    cursor_ = start + size;
    auto *data = reinterpret_cast<std::byte *>(chunk_) + (start - reinterpret_cast<std::uintptr_t>(chunk_));
    unpoison(prefix(data), sizeof(Block *) + size);
    publish(data, chunk_);
    poison(prefix(data), sizeof(Block *));
    return data;
  }

  ~ResultStorage() = default;

public:
  struct Allocation {
    ResultStorage *storage;
    void *data;
  };

  static ResultStorage *create(ResultHeap heap)
  {
    require(heap.allocate != nullptr && heap.deallocate != nullptr);
    auto *memory = heap.allocate(heap.state, sizeof(ResultStorage), alignof(ResultStorage));
    require(memory != nullptr);
    return ::new (memory) ResultStorage(heap);
  }

  static Allocation allocate_first(ResultHeap heap, std::size_t size, std::size_t alignment)
  {
    require(heap.allocate != nullptr && heap.deallocate != nullptr);
    require(alignment && (alignment & (alignment - 1)) == 0);
    alignment = (std::max)((std::max)(alignment, alignof(ResultStorage)), alignof(Block));
    const auto control = aligned_size(sizeof(ResultStorage), alignment);
    const auto offset = aligned_size(sizeof(Block) + sizeof(Block *), alignment);
    const auto maximum = std::numeric_limits<std::size_t>::max();
    require(offset <= maximum - control && size <= maximum - control - offset);
    const auto requested = control + offset + size;

    auto *memory = heap.allocate(heap.state, requested, alignment);
    require(memory != nullptr);
    auto *storage = ::new (memory) ResultStorage(heap);
    auto *block = ::new (static_cast<std::byte *>(memory) + control) Block;
    block->size = requested;
    block->alignment = alignment;
    block->embedded = true;
    storage->link(block);
    storage->references_.store(2, std::memory_order_relaxed);
    storage->bytes_.store(requested, std::memory_order_relaxed);

    auto *data = static_cast<std::byte *>(memory) + control + offset;
    publish(data, block);
    return {storage, data};
  }

  void retain() noexcept
  {
    auto count = references_.fetch_add(1, std::memory_order_relaxed);
    require(count && count != std::numeric_limits<std::size_t>::max());
  }

  void release() noexcept
  {
    auto count = references_.fetch_sub(1, std::memory_order_acq_rel);
    require(count != 0);
    if (count != 1) {
      return;
    }

    const auto heap = heap_;
    auto size = sizeof(ResultStorage);
    auto alignment = alignof(ResultStorage);
    while (blocks_) {
      auto *block = std::exchange(blocks_, blocks_->next);
      const auto block_size = block->size;
      const auto block_alignment = block->alignment;
      const auto embedded = block->embedded;
      std::destroy_at(block);
      if (embedded) {
        size = block_size;
        alignment = block_alignment;
      } else {
        unpoison(block, block_size);
        heap.deallocate(heap.state, block, block_size, block_alignment);
      }
    }
    this->~ResultStorage();
    unpoison(this, size);
    heap.deallocate(heap.state, this, size, alignment);
  }

  std::size_t bytes() const noexcept
  {
    return bytes_.load(std::memory_order_relaxed);
  }

  ResultHeap heap() const noexcept
  {
    return heap_;
  }

  void *allocate(std::size_t size, std::size_t alignment)
  {
    require(alignment && (alignment & (alignment - 1)) == 0);
    alignment = (std::max)(alignment, alignof(Block));
    retain();
    std::lock_guard lock{mutex_};
    return shareable(size, alignment) ? allocate_shared(size, alignment) : allocate_dedicated(size, alignment);
  }

  // Bytes released only with the whole pool. Their user must already keep this storage alive.
  char *allocate_pooled(std::size_t size)
  {
    std::lock_guard lock{mutex_};
    if (shareable(size, 1)) {
      return static_cast<char *>(allocate_shared(size, 1));
    }
    return static_cast<char *>(allocate_dedicated(size, alignof(Block)));
  }

  // The pool behind a live allocation from this class.
  static const ResultStorage &owner(const void *data) noexcept
  {
    const Block *block = nullptr;
    const auto *address = static_cast<const std::byte *>(data) - sizeof(Block *);
    unpoison(address, sizeof(Block *));
    std::memcpy(&block, address, sizeof(block));
    require(block != nullptr);
    return *block->owner;
  }

  static void deallocate(void *data, std::size_t size) noexcept
  {
    Block *block = nullptr;
    unpoison(prefix(data), sizeof(Block *));
    std::memcpy(&block, prefix(data), sizeof(block));
    require(block != nullptr);
    publish(data, nullptr);
    auto *owner = block->owner;
    if (block->dedicated) {
      // Outgrown container storage returns immediately instead of accumulating with each growth step.
      const auto block_size = block->size;
      const auto block_alignment = block->alignment;
      std::lock_guard lock{owner->mutex_};
      owner->unlink(block);
      owner->bytes_.fetch_sub(block_size, std::memory_order_relaxed);
      std::destroy_at(block);
      owner->heap_.deallocate(owner->heap_.state, block, block_size, block_alignment);
    } else {
      poison(prefix(data), sizeof(Block *) + size);
    }
    // Shared chunks live until the arena's last owner dies, as a result pool.
    // An allocation also owns the arena so rebound/debug-proxy frees are safe.
    owner->release();
  }
};

class ResultArena {
  ResultStorage *storage_ = nullptr;

  explicit ResultArena(ResultStorage *storage) noexcept : storage_(storage)
  {
  }

public:
  ResultArena() noexcept = default;

  static ResultArena create(ResultHeap heap = ResultHeap::standard())
  {
    return ResultArena{ResultStorage::create(heap)};
  }

  ResultArena(const ResultArena &other) noexcept : storage_(other.storage_)
  {
    if (storage_) {
      storage_->retain();
    }
  }

  ResultArena(ResultArena &&other) noexcept : storage_(std::exchange(other.storage_, nullptr))
  {
  }

  ResultArena &operator=(const ResultArena &other) noexcept
  {
    ResultArena replacement{other};
    swap(replacement);
    return *this;
  }

  ResultArena &operator=(ResultArena &&other) noexcept
  {
    if (this != &other) {
      ResultArena replacement{std::move(other)};
      swap(replacement);
    }
    return *this;
  }

  ~ResultArena()
  {
    if (storage_) {
      storage_->release();
    }
  }

  void swap(ResultArena &other) noexcept
  {
    std::swap(storage_, other.storage_);
  }

  const void *identity() const noexcept
  {
    return storage_;
  }

  std::size_t bytes() const noexcept
  {
    return storage_ ? storage_->bytes() : 0;
  }

  ResultHeap heap() const noexcept
  {
    return storage_ ? storage_->heap() : ResultHeap::standard();
  }

  ResultArena fresh() const
  {
    if (!storage_) {
      return {};
    }

    const auto heap = storage_->heap();
    const bool standard = heap.state == nullptr && heap.allocate == ResultHeap::reserve &&
      heap.deallocate == ResultHeap::release;
    // Standard copies stay lazy through SSO; custom providers keep their captured policy.
    return standard ? ResultArena{} : create(heap);
  }

  void *allocate(std::size_t size, std::size_t alignment)
  {
    if (!storage_) {
      // Establish the lazy arena and its first block in one exact-sized heap allocation.
      auto allocation = ResultStorage::allocate_first(ResultHeap::standard(), size, alignment);
      storage_ = allocation.storage;
      return allocation.data;
    }
    return storage_->allocate(size, alignment);
  }

  char *allocate_pooled(std::size_t size)
  {
    require(storage_ != nullptr);
    return storage_->allocate_pooled(size);
  }
};

template <class T>
class ResultAllocator {
  ResultArena arena_;

public:
  using value_type = T;
  using propagate_on_container_copy_assignment = std::false_type;
  using propagate_on_container_move_assignment = std::true_type;
  using propagate_on_container_swap = std::true_type;
  using is_always_equal = std::false_type;

  ResultAllocator() noexcept : ResultAllocator(ResultArena{})
  {
  }

  ResultAllocator(const ResultAllocator &) noexcept = default;

  // Preserve the source's arena too: standard-library proxy/iterator storage
  // can remain in a moved-from container until that container is reset.
  ResultAllocator(ResultAllocator &&other) noexcept : arena_(other.arena_)
  {
  }

  ResultAllocator &operator=(const ResultAllocator &) noexcept = default;

  ResultAllocator &operator=(ResultAllocator &&other) noexcept
  {
    arena_ = other.arena_;
    return *this;
  }

  explicit ResultAllocator(ResultArena arena) noexcept : arena_(std::move(arena))
  {
#if defined(_ITERATOR_DEBUG_LEVEL) && _ITERATOR_DEBUG_LEVEL > 0
    // MSVC's empty containers allocate iterator proxies through a rebound copy.
    // Establish shared storage before that copy so its requests remain visible.
    if (!arena_.identity()) {
      arena_ = ResultArena::create();
    }
#endif
  }

  template <class U>
  ResultAllocator(const ResultAllocator<U> &other) noexcept : arena_(other.arena())
  {
  }

  T *allocate(std::size_t count)
  {
    require(count <= std::numeric_limits<std::size_t>::max() / sizeof(T));
    return static_cast<T *>(arena_.allocate(count * sizeof(T), alignof(T)));
  }

  void deallocate(T *data, std::size_t count) noexcept
  {
    ResultStorage::deallocate(data, count * sizeof(T));
  }

  const ResultArena &arena() const noexcept
  {
    return arena_;
  }

  ResultAllocator select_on_container_copy_construction() const
  {
    return ResultAllocator{arena_.fresh()};
  }

  template <class U>
  bool operator==(const ResultAllocator<U> &other) const noexcept
  {
    return arena_.identity() == other.arena().identity();
  }
};

class ResultText : public std::basic_string<char, std::char_traits<char>, ResultAllocator<char>> {
  using Base = std::basic_string<char, std::char_traits<char>, ResultAllocator<char>>;

public:
  using Base::Base;
  using Base::operator=;
  ResultText() = default;
  ResultText(const ResultText &) = default;
  ResultText(ResultText &&) noexcept = default;
  ResultText &operator=(const ResultText &) = default;
  ResultText &operator=(ResultText &&) noexcept = default;

  ResultText(std::string_view text) : Base(text.empty() ? "" : text.data(), text.size())
  {
  }

  ResultText(const std::string &text) : ResultText(std::string_view{text})
  {
  }

  explicit operator std::string() const
  {
    return std::string{data(), size()};
  }

  std::string substr(std::size_t offset = 0, std::size_t count = Base::npos) const
  {
    return std::string{std::string_view{*this}.substr(offset, count)};
  }

  template <class Left, class Right>
    requires(
      (std::same_as<Left, ResultText> || std::same_as<Right, ResultText>) &&
      std::convertible_to<const Left &, std::string_view> && std::convertible_to<const Right &, std::string_view>)
  friend std::string operator+(const Left &left, const Right &right)
  {
    std::string result{std::string_view{left}};
    result.append(std::string_view{right});
    return result;
  }

  friend std::string operator+(const ResultText &text, char character)
  {
    std::string result{std::string_view{text}};
    result.push_back(character);
    return result;
  }

  friend std::string operator+(char character, const ResultText &text)
  {
    std::string result(1, character);
    result.append(std::string_view{text});
    return result;
  }

  friend bool operator==(const ResultText &, const ResultText &) = default;

  friend bool operator==(const ResultText &left, std::string_view right) noexcept
  {
    return std::string_view{left} == right;
  }

  friend bool operator==(const ResultText &left, const std::string &right) noexcept
  {
    return left == std::string_view{right};
  }

  friend bool operator==(const ResultText &left, const char *right) noexcept
  {
    return left == std::string_view{right};
  }
};

template <class T>
class ResultList : public std::vector<T, ResultAllocator<T>> {
  using Base = std::vector<T, ResultAllocator<T>>;

public:
  using Base::Base;
  using Base::operator=;
  ResultList() = default;
  ResultList(const ResultList &) = default;
  ResultList(ResultList &&) noexcept = default;
  ResultList &operator=(const ResultList &) = default;
  ResultList &operator=(ResultList &&) noexcept = default;

  ResultList(const std::vector<T> &values) : Base(values.begin(), values.end())
  {
  }

  ResultList(std::vector<T> &&values)
      : Base(std::make_move_iterator(values.begin()), std::make_move_iterator(values.end()))
  {
  }

  ResultList &operator=(const std::vector<T> &values)
  {
    this->assign(values.begin(), values.end());
    return *this;
  }

  ResultList &operator=(std::vector<T> &&values)
  {
    this->assign(std::make_move_iterator(values.begin()), std::make_move_iterator(values.end()));
    return *this;
  }

  explicit operator std::vector<T>() const
  {
    return std::vector<T>{this->begin(), this->end()};
  }

  friend bool operator==(const ResultList &, const ResultList &) = default;

  friend bool operator==(const ResultList &left, const std::vector<T> &right)
  {
    return left.size() == right.size() && std::equal(left.begin(), left.end(), right.begin());
  }
};

} // namespace weave::db::detail

namespace std {

template <>
struct hash<weave::db::detail::ResultText> {
  size_t operator()(const weave::db::detail::ResultText &text) const noexcept
  {
    return hash<string_view>{}(string_view{text});
  }
};

template <same_as<char> Char>
struct formatter<weave::db::detail::ResultText, Char> : formatter<string_view, Char> {
  template <class FormatContext>
  auto format(const weave::db::detail::ResultText &text, FormatContext &context) const
  {
    return formatter<string_view, Char>::format(string_view{text}, context);
  }
};

} // namespace std
