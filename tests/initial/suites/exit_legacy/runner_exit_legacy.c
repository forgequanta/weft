/*
 * Host runner for legacy libbox64 exit() baseline reproduction (task 2.5).
 *
 * Usage: runner_exit_legacy <guest.so> <threads> <iterations> <timeout_sec>
 *
 * Starts N host worker threads that continuously call guest spin_work() via
 * libbox64_call(); after a pthread barrier all are active, the main thread
 * calls guest guest_exit(42). A SIGALRM handler converts a hang into exit
 * code 124 with a [TIMEOUT] marker. Setup failures print
 * "[FAIL] exit_legacy.setup: ..." and exit 2..5.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "common.h"
#include "libbox64.h"

static void *g_spin;
static int g_iterations;
static atomic_int g_started;
static pthread_barrier_t g_barrier;

static void on_alarm(int sig)
{
    const char msg[] = "[TIMEOUT] exit_legacy alarm fired\n";
    (void)sig;
    (void)!write(STDERR_FILENO, msg, sizeof(msg) - 1);
    _exit(124);
}

static void setup_fail(const char *what, const char *detail)
{
    TEST_FAIL("exit_legacy.setup", "%s: %s", what,
              detail != NULL ? detail : "(unknown)");
    fflush(stderr);
    fflush(stdout);
}

static void *worker_main(void *arg)
{
    (void)arg;
    pthread_barrier_wait(&g_barrier);
    atomic_fetch_add_explicit(&g_started, 1, memory_order_release);
    for (;;) {
        uint64_t args[1];
        uint64_t ret = 0;
        double dret = 0.0;
        args[0] = (uint64_t)g_iterations;
        libbox64_call(g_spin, "ii", args, &ret, &dret);
    }
    return NULL;
}

int main(int argc, char **argv)
{
    const char *guest_path;
    int nthreads;
    int timeout_sec;
    int rc;
    void *handle;
    void *gexit;
    pthread_t *tids;
    struct sigaction sa;
    int i;
    uint64_t exit_args[1];
    uint64_t ret = 0;
    double dret = 0.0;

    if (argc != 5) {
        setup_fail("usage", "runner_exit_legacy <guest.so> <threads> <iters> <timeout_sec>");
        return 2;
    }
    guest_path = argv[1];
    nthreads = atoi(argv[2]);
    g_iterations = atoi(argv[3]);
    timeout_sec = atoi(argv[4]);
    if (nthreads < 1 || nthreads > 32 || g_iterations < 1 || timeout_sec < 1) {
        setup_fail("arguments", "invalid thread/iteration/timeout value");
        return 2;
    }

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_alarm;
    sigaction(SIGALRM, &sa, NULL);
    alarm((unsigned int)timeout_sec);

    rc = libbox64_init();
    if (rc != LIBBOX64_OK) {
        setup_fail("libbox64_init", libbox64_error());
        return 3;
    }

    handle = libbox64_dlopen(guest_path, 2 | 0x100 /* RTLD_NOW|RTLD_GLOBAL */);
    if (handle == NULL) {
        setup_fail("libbox64_dlopen", libbox64_error());
        return 4;
    }

    g_spin = libbox64_dlsym(handle, "spin_work");
    gexit = libbox64_dlsym(handle, "guest_exit");
    if (g_spin == NULL || gexit == NULL) {
        setup_fail("libbox64_dlsym", libbox64_error());
        return 5;
    }

    if (pthread_barrier_init(&g_barrier, NULL, (unsigned int)nthreads + 1) != 0) {
        setup_fail("pthread_barrier_init", strerror(errno));
        return 6;
    }
    tids = (pthread_t *)calloc((size_t)nthreads, sizeof(*tids));
    if (tids == NULL) {
        setup_fail("calloc", strerror(errno));
        return 6;
    }
    for (i = 0; i < nthreads; i++) {
        if (pthread_create(&tids[i], NULL, worker_main, NULL) != 0) {
            setup_fail("pthread_create", strerror(errno));
            return 6;
        }
    }

    pthread_barrier_wait(&g_barrier);
    while (atomic_load_explicit(&g_started, memory_order_acquire) < nthreads) {
        usleep(1000);
    }
    /* Give all workers time to enter translated/interpreter guest loops. */
    usleep(50000);

    printf("[OBS] exit_legacy: %d worker threads active, calling guest_exit(42)\n",
           nthreads);
    fflush(stdout);
    fflush(stderr);

    exit_args[0] = 42;
    rc = libbox64_call(gexit, "vi", exit_args, &ret, &dret);
    printf("[OBS] exit_legacy: guest_exit unexpectedly returned rc=%d ret=%d\n",
           rc, (int)ret);
    fflush(stdout);
    return 7;
}
