/*
 * Guest fixture for frame-aware reservation / fini-TLS host callback tests.
 * It intentionally leaves probe_host_cb undefined; host runner registers it
 * via weft_register_hostfunc() before loading this DSO.
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdint.h>
#include <time.h>

extern int probe_host_cb(int);
extern int __cxa_thread_atexit_impl(void (*)(void *), void *, void *);

static void guest_tls_host_dtor(void *p)
{
    int r = probe_host_cb(5);
    if (p != NULL)
        *(volatile int *)p = r;
}

int guest_register_tls_host_cb(int *marker)
{
    if (marker != NULL)
        *marker = 0;
    return __cxa_thread_atexit_impl(guest_tls_host_dtor, marker, NULL);
}

static int *g_fini_marker;

int guest_register_fini_host_cb(int *marker)
{
    if (marker != NULL)
        *marker = 0;
    g_fini_marker = marker;
    return 0;
}

__attribute__((destructor)) static void guest_fini_host_cb(void)
{
    if (g_fini_marker != NULL) {
        int r = probe_host_cb(5);
        *(volatile int *)g_fini_marker = r;
    }
}

int target_fn(int x)
{
    return x + 10;
}

int guest_sleep_then_host_cb(int ms, volatile int *started)
{
    struct timespec ts;
    if (started != NULL)
        *started = 1;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
    return probe_host_cb(7);
}
