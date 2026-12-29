#pragma once

#include <weave/task.hpp>
#include <vector>

namespace redis_test {

// Module-owned protocol fixtures; development/testing supplies their optional Runtime driver.
std::vector<weave::Task<void>> connection_scenarios();
std::vector<weave::Task<void>> commands_scenarios();
std::vector<weave::Task<void>> pubsub_scenarios();
std::vector<weave::Task<void>> cluster_scenarios();
std::vector<weave::Task<void>> sentinel_scenarios();
std::vector<weave::Task<void>> pool_scenarios();

} // namespace redis_test
