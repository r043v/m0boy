#ifndef M0_BENCH_H
#define M0_BENCH_H

/* CPU time of the calling thread, for the video benches: what the emulation thread pays per frame.  A software
 * Vulkan device shades on other threads, which this leaves out, as a GPU would; the whole process is what
 * `perf stat` counts. */
#include <stdint.h>
#include <time.h>

static inline uint64_t m0_bench_thread_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

#endif
