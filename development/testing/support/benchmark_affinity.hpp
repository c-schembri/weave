#pragma once
#include <windows.h>
#include <algorithm>
#include <bit>
#include <span>
#include <utility>
#include <vector>

namespace experiment {

struct CpuPartition {
  DWORD_PTR client = 0, peer = 0;
};

inline CpuPartition partition_cpus(std::span<const DWORD_PTR> physical_cores, DWORD_PTR allowed)
{
  CpuPartition result;
  std::size_t selected = 0;
  DWORD_PTR seen = 0;
  for (const auto core : physical_cores) {
    if (!core || (seen & core)) {
      return {};
    }
    seen |= core;
    const auto available = core & allowed;
    if (!available) {
      continue;
    }
    const auto logical = DWORD_PTR{1} << std::countr_zero(available);
    // Interleave one peer core with two client cores; never share an SMT core.
    if (selected % 3 == 0) {
      result.peer |= logical;
    } else {
      result.client |= logical;
    }
    if (++selected == 12) {
      return result;
    }
  }
  return {};
}

inline CpuPartition partition_scaling_cpus(
  std::span<const DWORD_PTR> physical_cores,
  DWORD_PTR allowed,
  std::size_t server_cores,
  std::size_t client_cores)
{
  if (!server_cores || !client_cores) {
    return {};
  }
  std::vector<DWORD_PTR> selected;
  DWORD_PTR seen = 0;
  for (const auto core : physical_cores) {
    if (!core || (seen & core)) {
      return {};
    }
    seen |= core;
    if (const auto available = core & allowed) {
      selected.push_back(DWORD_PTR{1} << std::countr_zero(available));
    }
  }
  if (server_cores > selected.size() || client_cores > selected.size() - server_cores) {
    return {};
  }

  CpuPartition result;
  for (std::size_t i = 0; i < server_cores; ++i) {
    result.peer |= selected[i];
  }
  // Keep the client cores fixed as the server's core count changes.
  for (std::size_t i = selected.size() - client_cores; i < selected.size(); ++i) {
    result.client |= selected[i];
  }
  return result;
}

struct CpuTopology {
  std::vector<DWORD_PTR> cores;
  DWORD_PTR allowed = 0;
};

inline CpuTopology cpu_topology()
{
  if (GetActiveProcessorGroupCount() != 1) {
    return {};
  }
  DWORD_PTR allowed = 0, system = 0;
  if (!GetProcessAffinityMask(GetCurrentProcess(), &allowed, &system)) {
    return {};
  }
  DWORD bytes = 0;
  if (GetLogicalProcessorInformation(nullptr, &bytes) || GetLastError() != ERROR_INSUFFICIENT_BUFFER) {
    return {};
  }
  std::vector<SYSTEM_LOGICAL_PROCESSOR_INFORMATION> info(bytes / sizeof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION));
  if (!GetLogicalProcessorInformation(info.data(), &bytes)) {
    return {};
  }
  std::vector<DWORD_PTR> cores;
  for (const auto &entry : info) {
    if (entry.Relationship == RelationProcessorCore) {
      cores.push_back(entry.ProcessorMask);
    }
  }
  std::sort(cores.begin(), cores.end());
  return {std::move(cores), allowed};
}

inline CpuPartition isolated_cpus()
{
  const auto topology = cpu_topology();
  return partition_cpus(topology.cores, topology.allowed);
}

} // namespace experiment
