#include "runtime.hpp"

TEST_CASE("Redis typed command leases work on affine and stealing runtimes")
{
  redis_test::run_scenarios(redis_test::commands_scenarios, 4);
}
