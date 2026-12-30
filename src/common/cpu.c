/* CPU count and thread cap: see graft/cpu.h. */

#ifdef __linux__
#  define _GNU_SOURCE   /* sched_getaffinity, CPU_COUNT */
#endif

#include "graft/cpu.h"

#ifdef _WIN32
#  define WIN32_LEAN_AND_MEAN
#  include <windows.h>
#else
#  include <unistd.h>
#  ifdef __linux__
#    include <sched.h>
#  endif
#endif

int mg_cpu_available(void) {
#ifdef _WIN32
  DWORD_PTR mine = 0, all = 0;
  int n = 0;
  /* Both masks are 0 when the process spans several processor groups. */
  if (GetProcessAffinityMask(GetCurrentProcess(), &mine, &all)) {
    for (; mine; mine &= mine - 1) n++;
  }
  if (n == 0) {
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    n = (int)si.dwNumberOfProcessors;
  }
  return n;
#else
#  ifdef __linux__
  cpu_set_t set;
  if (sched_getaffinity(0, sizeof(set), &set) == 0) {
    int n = CPU_COUNT(&set);
    if (n > 0) return n;
  }
#  endif
  long online = sysconf(_SC_NPROCESSORS_ONLN);
  return online > 0 ? (int)online : 0;
#endif
}

int mg_cpu_cap_threads(int threads, int cpus) {
  return cpus > 0 && threads > cpus ? cpus : threads;
}
