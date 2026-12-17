/*
 * x86_64 guest workload for the legacy exit() baseline reproduction (task 2.5).
 *
 * Exports:
 *   int spin_work(int iterations)  -- arithmetic + malloc/free/memset stress
 *   void guest_exit(int code)      -- calls guest libc exit(code)
 *
 * Host worker threads keep calling spin_work() through libbox64_call while the
 * main thread calls guest_exit(42). On the unmodified baseline, my_exit()
 * runs endBox64() (global teardown) while the worker threads are still inside
 * translated/interpreter execution.
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static volatile uint64_t g_sink;

int spin_work(int iterations)
{
    uint64_t acc = 0x123456789abcdef0ULL;
    int i;

    for (i = 0; i < iterations; i++) {
        void *p;
        acc = acc * 6364136223846793005ULL + (uint64_t)i
            + 1442695040888963407ULL;
        p = malloc(64 + (size_t)(i & 255));
        if (p != NULL) {
            memset(p, (int)(acc & 0xff), 64);
            free(p);
        }
        if ((i & 1023) == 0) {
            g_sink ^= acc;
        }
    }
    return (int)acc;
}

void guest_exit(int code)
{
    exit(code);
}
