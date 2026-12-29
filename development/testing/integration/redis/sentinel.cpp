#include "runtime.hpp"

TEST_CASE("Redis Sentinel discovery and failover retain leases on affine and stealing runtimes")
{
  redis_test::run_scenarios(redis_test::sentinel_scenarios, 4);
}
