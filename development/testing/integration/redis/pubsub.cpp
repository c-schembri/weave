#include "runtime.hpp"

TEST_CASE("Redis dedicated pubsub leases work on affine and stealing runtimes with both IOCP layouts")
{
  redis_test::run_scenarios(redis_test::pubsub_scenarios, 4);
}
