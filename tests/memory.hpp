// What this program really used. For memory: what it has, not how much address space it asked for.
// What was freed may still count, and is used again without a trace. So only trust the
// growth in a program that has freed nothing large yet.
#pragma once
#include <unistd.h>

#include <cstdio>
#if defined(__APPLE__)
#include <libproc.h>
#include <mach/mach.h>
#endif

#include "common.hpp"

namespace flux {
inline i64 memory_used() {
#if defined(__APPLE__)
  task_vm_info_data_t info{};
  mach_msg_type_number_t n = TASK_VM_INFO_COUNT;
  if (task_info(mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&info), &n) != KERN_SUCCESS) return 0;
  return i64(info.phys_footprint);
#else
  long all = 0, here = 0;
  if (FILE* f = fopen("/proc/self/statm", "r")) {
    if (fscanf(f, "%ld %ld", &all, &here) != 2) here = 0;
    fclose(f);
  }
  return i64(here) * sysconf(_SC_PAGESIZE);
#endif
}
// Processor cycles so far, where the system tells: other programs disturb them far less
// than they disturb the time. Zero elsewhere.
inline u64 cycles_used() {
#if defined(__APPLE__)
  rusage_info_v4 info{};
  if (!proc_pid_rusage(getpid(), RUSAGE_INFO_V4, reinterpret_cast<rusage_info_t*>(&info))) return info.ri_cycles;
#endif
  return 0;
}
}  // namespace flux
