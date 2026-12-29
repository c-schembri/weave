#include "runtime.hpp"

TEST_CASE("Redis pool leases and cleanup remain compatible with affine and stealing runtimes")
{
  redis_test::run_scenarios(redis_test::pool_scenarios, 3);
}
