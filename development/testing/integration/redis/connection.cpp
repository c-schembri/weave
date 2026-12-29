#include "runtime.hpp"

TEST_CASE("Redis serialized sessions run on affine and stealing workers with independent I/O layouts")
{
  redis_test::run_scenarios(redis_test::connection_scenarios, 4);
}
