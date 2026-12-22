#define _GNU_SOURCE
#include <dlfcn.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "weft.h"
#include "../../common.h"

static const char *g_guest;
static weft_ctx *g_w;
static void *g_lib;
static atomic_int g_ready;
static atomic_int g_done;
static atomic_int g_sender_done;
static pthread_t g_target_tid;

static int host_signal_ready(void)
{
    atomic_store(&g_ready, 1);
    return 0;
}

static int host_signal_done(void)
{
    atomic_store(&g_done, 1);
    for (int i = 0; i < 2000 && !atomic_load(&g_sender_done); ++i) {
        struct timespec ts = {0, 1000 * 1000};
        nanosleep(&ts, NULL);
    }
    return 0;
}

static void *signal_sender(void *unused)
{
    (void)unused;
    while (!atomic_load(&g_ready)) {
        struct timespec ts = {0, 100 * 1000};
        nanosleep(&ts, NULL);
    }
    int sent = 0;
    while (!atomic_load(&g_done)) {
        if (pthread_kill(g_target_tid, SIGUSR1) == 0)
            ++sent;
        struct timespec ts = {0, 100 * 1000};
        nanosleep(&ts, NULL);
    }
    atomic_store(&g_sender_done, 1);
    return (void *)(intptr_t)sent;
}

static int setup(void)
{
    g_w = weft_load(NULL);
    if (!g_w)
        return 2;
    if (weft_register_hostfunc(g_w, (const void *)host_signal_ready,
                               "host_signal_ready", "iFv") != WEFT_OK ||
        weft_register_hostfunc(g_w, (const void *)host_signal_done,
                               "host_signal_done", "iFv") != WEFT_OK)
        return 3;
    g_lib = weft_dlopen(g_w, g_guest, RTLD_NOW);
    if (!g_lib)
        return 4;
    return 0;
}

static int child_loop(void)
{
    if (setup() != 0)
        return 2;
    int (*fn)(int) = (int (*)(int))weft_dlsym_with_signature(
        g_w, g_lib, "signal_loop", "iFi");
    if (!fn)
        return 3;
    int r = fn(200);
    weft_unload(g_w);
    return r == 200 ? 0 : 4;
}

static int child_sync_flags(void)
{
    if (setup() != 0)
        return 2;
    int (*fn)(uint32_t) = (int (*)(uint32_t))weft_dlsym_with_signature(
        g_w, g_lib, "sync_flags_test", "iFI");
    if (!fn)
        return 3;
    int r1 = fn(0x8d5u);
    int r2 = fn(0x2u);
    weft_unload(g_w);
    if (r1 != 1 || r2 != 1) {
        fprintf(stderr, "sync_flags_test r1=%d r2=%d\n", r1, r2);
        return 4;
    }
    return 0;
}

static int child_async_sentinels(void)
{
    if (setup() != 0)
        return 2;
    int (*fn)(void) = (int (*)(void))weft_dlsym_with_signature(
        g_w, g_lib, "async_sentinel_test", "iFv");
    if (!fn)
        return 3;
    atomic_store(&g_ready, 0);
    atomic_store(&g_done, 0);
    atomic_store(&g_sender_done, 0);
    g_target_tid = pthread_self();
    pthread_t th;
    if (pthread_create(&th, NULL, signal_sender, NULL) != 0)
        return 4;
    int r = fn();
    atomic_store(&g_done, 1);
    void *ret = NULL;
    pthread_join(th, &ret);
    weft_unload(g_w);
    if (r <= 0) {
        fprintf(stderr, "async_sentinel_test failed r=%d\n", r);
        return 5;
    }
    return 0;
}

static int run_child(const char *name, int (*fn)(void))
{
    pid_t pid = fork();
    if (pid == 0) {
        alarm(30);
        _exit(fn());
    }
    int st = 0;
    waitpid(pid, &st, 0);
    if (WIFSIGNALED(st)) {
        TEST_FAIL(name, "crashed signal %d", WTERMSIG(st));
        return 1;
    }
    if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
        TEST_FAIL(name, "failed status %d", st);
        return 1;
    }
    TEST_PASS(name);
    return 0;
}

int main(int argc, char **argv)
{
    for (int i = 1; i + 1 < argc; i += 2)
        if (strcmp(argv[i], "--guest") == 0)
            g_guest = argv[i + 1];
    if (!g_guest) {
        TEST_FAIL("dynarec_signal", "missing --guest");
        return 2;
    }
    int fails = 0;
    fails += run_child("dynarec_signal.signal_loop", child_loop);
    fails += run_child("dynarec_signal.sync_flags", child_sync_flags);
    fails += run_child("dynarec_signal.async_hostcall_sentinels",
                       child_async_sentinels);
    return fails ? 1 : 0;
}
