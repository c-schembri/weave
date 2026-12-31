#include <weave/core/detail/function.hpp>
#include <doctest/doctest.h>
#include <array>
#include <functional>
#include <memory>
#include <string>

namespace {

template <class Signature>
using Move = weave::detail::MoveFunction<Signature>;
template <class Signature>
using Copy = weave::detail::CopyFunction<Signature>;

static_assert(std::is_nothrow_move_constructible_v<Move<int(int)>>);
static_assert(std::is_nothrow_move_assignable_v<Move<int(int)>>);
static_assert(!std::is_copy_constructible_v<Move<int(int)>>);
static_assert(!std::is_copy_assignable_v<Move<int(int)>>);
static_assert(std::is_copy_constructible_v<Copy<int(int)>>);
static_assert(std::is_copy_assignable_v<Copy<int(int)>>);

// The signature's qualifiers carry over to the call and to what can be stored.
static_assert(!std::is_invocable_v<const Move<int(int)> &, int>);
static_assert(std::is_invocable_v<const Copy<int(int)> &, int>);
static_assert(std::is_invocable_v<const Move<int(int) const noexcept> &, int>);
static_assert(std::is_nothrow_invocable_v<Move<int(int) noexcept> &, int>);
static_assert(!std::is_constructible_v<Move<int(int) noexcept>, int (*)(int)>);
static_assert(std::is_constructible_v<Move<int(int) noexcept>, int (*)(int) noexcept>);
static_assert(!std::is_constructible_v<Move<int(int)>, int (*)(std::string)>);

// Counts live copies, so a leak or a double destruction shows up.
struct Counted {
  int *live;
  int value;

  Counted(int *counter, int number) : live(counter), value(number)
  {
    ++*live;
  }

  Counted(const Counted &other) : live(other.live), value(other.value)
  {
    ++*live;
  }

  Counted(Counted &&other) noexcept : live(other.live), value(std::exchange(other.value, -1))
  {
    ++*live;
  }

  ~Counted()
  {
    --*live;
  }

  int operator()(int add) const noexcept
  {
    return value + add;
  }
};

struct LargeCounted : Counted {
  std::array<long long, 16> padding{};
  using Counted::Counted;
  LargeCounted(const LargeCounted &) = default;
  LargeCounted(LargeCounted &&) noexcept = default;
};

int twice(int value)
{
  return value * 2;
}

template <class F>
void check_ownership()
{
  int live = 0;
  {
    Move<int(int)> first = F{&live, 40};
    CHECK(live == 1);
    CHECK(first(2) == 42);

    Move<int(int)> second = std::move(first);
    CHECK(live == 1);
    CHECK_FALSE(first);
    CHECK(second(2) == 42);

    first = F{&live, 1};
    CHECK(live == 2);
    first = std::move(second);
    CHECK(live == 1);
    CHECK(first(2) == 42);
    first = nullptr;
    CHECK(live == 0);
    CHECK(first == nullptr);

    Copy<int(int)> original = F{&live, 7};
    auto copy = original;
    CHECK(live == 2);
    original = nullptr;
    CHECK(live == 1);
    CHECK(std::as_const(copy)(1) == 8);
    original = copy;
    CHECK(live == 2);
    auto &same = original;
    original = same;
    CHECK(live == 2);
    CHECK(original(1) == 8);
  }
  CHECK(live == 0);
}

} // namespace

TEST_CASE("Callbacks own small and large callables exactly once")
{
  check_ownership<Counted>();
  check_ownership<LargeCounted>();
}

TEST_CASE("Callbacks accept move-only captures, functions, members and reference arguments")
{
  auto owned = std::make_unique<int>(5);
  Move<int()> capture = [value = std::move(owned)] {
    return ++*value;
  };
  CHECK(capture() == 6);
  CHECK(capture() == 7);

  Move<int(int)> pointer = twice;
  CHECK(pointer(21) == 42);

  Move<std::size_t(const std::string &)> member = &std::string::size;
  CHECK(member("four") == 4);

  std::string text = "a";
  Move<void(std::string &)> reference = [](std::string &out) {
    out += "b";
    return 1;
  };
  reference(text);
  CHECK(text == "ab");

  Move<std::unique_ptr<int>(std::unique_ptr<int>)> transfer = [](std::unique_ptr<int> value) {
    return value;
  };
  auto result = transfer(std::make_unique<int>(3));
  REQUIRE(result);
  CHECK(*result == 3);
}

TEST_CASE("Null pointers and empty wrappers make empty callbacks")
{
  CHECK_FALSE(Move<int(int)>{});
  CHECK_FALSE(Move<int(int)>{nullptr});
  CHECK_FALSE(Move<int(int)>{static_cast<int (*)(int)>(nullptr)});
  CHECK_FALSE(Move<int(int)>{std::function<int(int)>{}});
  CHECK_FALSE(Copy<int(int)>{std::function<int(int)>{}});
  CHECK_FALSE(Move<int(int)>{Copy<int(int)>{}});

  Move<int(int)> wrapped = std::function<int(int)>{twice};
  REQUIRE(wrapped);
  CHECK(wrapped(4) == 8);

  // A callback read back from Weave still fits a standard wrapper.
  std::function<int(int)> standard = Copy<int(int)>{twice};
  CHECK(standard(5) == 10);
}
