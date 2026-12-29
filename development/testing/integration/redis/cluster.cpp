#include "runtime.hpp"

TEST_CASE("Redis Cluster routing retains leases on affine and stealing runtimes with both IOCP layouts")
{
  redis_test::run_scenarios(redis_test::cluster_scenarios, 4);
}
