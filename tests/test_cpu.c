/* embedding.threads must not exceed the CPUs this process may use: see
 * graft/cpu.h for what it costs. */

#ifdef __linux__
#  define _GNU_SOURCE
#endif

#include "graft/cpu.h"

#include <stdio.h>

#ifdef _WIN32
#  include <windows.h>
#elif defined(__linux__)
#  include <sched.h>
#endif

static int g_failures = 0;

static void expect(int cond, const char *msg) {
  if (!cond) {
    fprintf(stderr, "test_cpu: %s\n", msg);
    g_failures++;
  }
}

/* Leave this process a single CPU. 0 = done, -1 = not possible here. */
static int pin_to_one_cpu(void) {
#ifdef _WIN32
  DWORD_PTR mine = 0, all = 0;
  if (!GetProcessAffinityMask(GetCurrentProcess(), &mine, &all) || !mine) return -1;
  return SetProcessAffinityMask(GetCurrentProcess(), mine & (~mine + 1)) ? 0 : -1;
#elif defined(__linux__)
  cpu_set_t set, one;
  if (sched_getaffinity(0, sizeof(set), &set) != 0) return -1;
  for (int i = 0; i < CPU_SETSIZE; i++) {
    if (!CPU_ISSET(i, &set)) continue;
    CPU_ZERO(&one);
    CPU_SET(i, &one);
    return sched_setaffinity(0, sizeof(one), &one);
  }
  return -1;
#else
  return -1;   /* macOS has no process affinity */
#endif
}

int main(void) {
  expect(mg_cpu_cap_threads(4, 3) == 3, "4 threads on 3 CPUs must become 3");
  expect(mg_cpu_cap_threads(4, 1) == 1, "4 threads on 1 CPU must become 1");
  expect(mg_cpu_cap_threads(4, 4) == 4, "4 threads on 4 CPUs must stay 4");
  expect(mg_cpu_cap_threads(4, 16) == 4, "the cap must never raise the value");
  expect(mg_cpu_cap_threads(4, 0) == 4, "unknown CPU count must not limit");
  expect(mg_cpu_cap_threads(0, 4) == 0, "invalid values must stay invalid");

  int n = mg_cpu_available();
  printf("available CPUs: %d\n", n);
  expect(n >= 1, "at least one CPU must be reported");

  if (pin_to_one_cpu() == 0) {
    expect(mg_cpu_available() == 1, "the affinity mask must be honoured");
  } else {
    printf("affinity check skipped\n");
  }

  if (g_failures == 0) printf("ok cpu\n");
  return g_failures ? 1 : 0;
}
