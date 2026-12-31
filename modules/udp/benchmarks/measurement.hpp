#pragma once

#include <algorithm>
#include <cstdint>
#ifdef _WIN32
#include "benchmark_affinity.hpp"
#else
#include <linux/perf_event.h>
#include <sys/syscall.h>
#include <sched.h>
#include <fstream>
#endif

namespace {

struct Placement {
  unsigned server, sender, receiver;
};

#ifdef _WIN32
Placement placement()
{
  auto topology = experiment::cpu_topology();
  auto masks = experiment::partition_scaling_cpus(topology.cores, topology.allowed, 1, 2);
  if (!masks.peer || !masks.client) {
    failed("need three physical cores");
  }
  return {
    unsigned(std::countr_zero(masks.peer)),
    unsigned(std::countr_zero(masks.client)),
    unsigned(std::bit_width(masks.client) - 1)};
}

void pin(unsigned cpu)
{
  if (!SetThreadAffinityMask(GetCurrentThread(), DWORD_PTR{1} << cpu)) {
    failed("affinity");
  }
}

struct Cpu {
  std::uint64_t ns, cycles;

  static Cpu read()
  {
    FILETIME created, exit, kernel, user;
    ULONG64 cycles;
    if (!GetThreadTimes(GetCurrentThread(), &created, &exit, &kernel, &user) ||
      !QueryThreadCycleTime(GetCurrentThread(), &cycles)) {
      failed("thread counters");
    }
    return {100 * (std::bit_cast<std::uint64_t>(kernel) + std::bit_cast<std::uint64_t>(user)), cycles};
  }
};
#else
Placement placement()
{
  cpu_set_t allowed;
  if (sched_getaffinity(0, sizeof(allowed), &allowed)) {
    failed("cpu topology");
  }
  std::vector<std::string> siblings;
  std::vector<unsigned> cpus;
  for (unsigned i = 0; i < CPU_SETSIZE; ++i) {
    if (!CPU_ISSET(i, &allowed)) {
      continue;
    }
    std::ifstream input("/sys/devices/system/cpu/cpu" + std::to_string(i) + "/topology/thread_siblings_list");
    std::string mask;
    if (!(input >> mask)) {
      failed("physical core lookup");
    }
    if (std::find(siblings.begin(), siblings.end(), mask) == siblings.end()) {
      siblings.push_back(mask);
      cpus.push_back(i);
    }
  }
  if (cpus.size() < 3) {
    failed("need three physical cores");
  }
  return {cpus.front(), cpus[cpus.size() - 2], cpus.back()};
}

void pin(unsigned cpu)
{
  cpu_set_t selected;
  CPU_ZERO(&selected);
  CPU_SET(cpu, &selected);
  if (sched_setaffinity(0, sizeof(selected), &selected)) {
    failed("affinity");
  }
}

struct Cpu {
  std::uint64_t ns, cycles;

  static Cpu read()
  {
    static thread_local int counter = [] {
      perf_event_attr attr{};
      attr.size = sizeof(attr);
      attr.type = PERF_TYPE_HARDWARE;
      attr.config = PERF_COUNT_HW_CPU_CYCLES;
      return int(syscall(SYS_perf_event_open, &attr, 0, -1, -1, PERF_FLAG_FD_CLOEXEC));
    }();
    timespec now{};
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &now)) {
      failed("thread clock");
    }
    std::uint64_t cycles = 0;
    if (counter >= 0 && ::read(counter, &cycles, sizeof(cycles)) != sizeof(cycles)) {
      cycles = 0;
    }
    return {std::uint64_t(now.tv_sec) * 1000000000 + now.tv_nsec, cycles};
  }
};
#endif

} // namespace
