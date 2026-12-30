#ifndef GRAFT_CPU_H
#define GRAFT_CPU_H

/* CPUs this process may run on (affinity mask included), at least 1.
 * Returns 0 when the platform cannot tell. */
int mg_cpu_available(void);

/* `threads`, but never more than `cpus` (0 = unknown: no limit). llama.cpp
 * workers wait for each other at every step, so threads beyond the CPU count
 * never help. Measured with 4 threads on a 3-CPU Apple Silicon VM: about 40
 * times slower per embedding; on Linux and Windows the cost is small. */
int mg_cpu_cap_threads(int threads, int cpus);

#endif
