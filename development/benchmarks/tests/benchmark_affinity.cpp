#include <doctest/doctest.h>
#include "benchmark_affinity.hpp"
#include <array>

TEST_CASE("benchmark partitions use distinct physical cores, not SMT siblings")
{
  std::array<DWORD_PTR, 12> cores;
  for (std::size_t i = 0; i < cores.size(); ++i) {
    cores[i] = DWORD_PTR{3} << (i * 2);
  }
  const auto partition = experiment::partition_cpus(cores, 0xFFFFFF);
  CHECK(std::popcount(partition.client) == 8);
  CHECK(std::popcount(partition.peer) == 4);
  CHECK((partition.client & partition.peer) == 0);
  for (const auto core : cores) {
    CHECK(std::popcount(core & (partition.client | partition.peer)) == 1);
    CHECK_FALSE(((core & partition.client) && (core & partition.peer)));
  }
  const auto odd = experiment::partition_cpus(cores, 0xAAAAAA);
  CHECK(std::popcount(odd.client) == 8);
  CHECK(std::popcount(odd.peer) == 4);
  CHECK(((odd.client | odd.peer) & ~DWORD_PTR{0xAAAAAA}) == 0);
}

TEST_CASE("benchmark rejects insufficient or overlapping physical core masks")
{
  std::array<DWORD_PTR, 12> cores;
  for (std::size_t i = 0; i < cores.size(); ++i) {
    cores[i] = DWORD_PTR{1} << i;
  }
  CHECK(experiment::partition_cpus(std::span(cores).first(11), 0xFFF).client == 0);
  CHECK(experiment::partition_cpus(cores, 0x7FF).peer == 0);
  cores[1] = cores[0];
  CHECK(experiment::partition_cpus(cores, 0xFFF).client == 0);
  cores[1] = 0;
  CHECK(experiment::partition_cpus(cores, 0xFFF).peer == 0);
}

TEST_CASE("runtime scaling fixes client cores and never oversubscribes physical cores")
{
  std::array<DWORD_PTR, 12> cores;
  for (std::size_t i = 0; i < cores.size(); ++i) {
    cores[i] = DWORD_PTR{3} << (i * 2);
  }
  const auto client_mask = experiment::partition_scaling_cpus(cores, 0xFFFFFF, 1, 4).client;
  const std::array<std::size_t, 4> supported{1, 2, 4, 8};
  for (const auto count : supported) {
    const auto masks = experiment::partition_scaling_cpus(cores, 0xFFFFFF, count, 4);
    CHECK(std::popcount(masks.peer) == count);
    CHECK(std::popcount(masks.client) == 4);
    CHECK(masks.client == client_mask);
    for (const auto core : cores) {
      CHECK(std::popcount(core & (masks.peer | masks.client)) <= 1);
      const bool shared = (core & masks.peer) && (core & masks.client);
      CHECK_FALSE(shared);
    }
  }
  CHECK(experiment::partition_scaling_cpus(cores, 0xFFFFFF, 16, 4).peer == 0);
  CHECK(experiment::partition_scaling_cpus(cores, 0xFFFFFF, 32, 4).client == 0);
  CHECK(experiment::partition_scaling_cpus(cores, 0xFFFFFF, 0, 4).peer == 0);
  CHECK(experiment::partition_scaling_cpus(cores, 0xFFFFFF, 4, 0).peer == 0);
  const auto restricted = experiment::partition_scaling_cpus(cores, 0xAAAAAA, 8, 4);
  CHECK(std::popcount(restricted.peer) == 8);
  CHECK(((restricted.peer | restricted.client) & ~DWORD_PTR{0xAAAAAA}) == 0);
  cores[1] = cores[0];
  CHECK(experiment::partition_scaling_cpus(cores, 0xFFFFFF, 4, 4).peer == 0);
}
