#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "weft.h"
#include "../../common.h"

static const char *g_guest_path;
static weft_ctx *g_w;
static void *g_lib;
static int g_mode = 1;
static int g_other_mode = 10;

static int host_mode_cb(void) { return g_mode; }
static int host_other_cb(void) { return g_other_mode; }

static int setup(void)
{
    g_w = weft_load(NULL);
    if (!g_w) {
        TEST_FAIL("callback_reregister", "weft_load failed");
        return -1;
    }
    if (weft_register_hostfunc(g_w, (const void *)host_mode_cb,
                               "host_mode_cb", "iFv") != WEFT_OK) {
        TEST_FAIL("callback_reregister", "register host_mode_cb failed: %s",
                  weft_dlerror(g_w) ? weft_dlerror(g_w) : "(null)");
        return -1;
    }
    g_lib = weft_dlopen(g_w, g_guest_path, RTLD_NOW);
    if (!g_lib) {
        TEST_FAIL("callback_reregister", "dlopen failed: %s",
                  weft_dlerror(g_w) ? weft_dlerror(g_w) : "(null)");
        return -1;
    }
    return 0;
}

static void teardown(void)
{
    if (g_w)
        weft_unload(g_w);
}

static int child_reregister(void)
{
    if (setup() != 0)
        return 2;
    int (*call)(void) = (int (*)(void))weft_dlsym_with_signature(
        g_w, g_lib, "call_host_mode_cb", "iFv");
    if (!call)
        return 3;
    if (call() != 1)
        return 4;
    if (weft_unregister_hostfunc(g_w, (const void *)host_mode_cb,
                                 "host_mode_cb") != WEFT_OK)
        return 5;
    g_mode = 2;
    if (weft_register_hostfunc(g_w, (const void *)host_mode_cb,
                               "host_mode_cb", "iFv") != WEFT_OK)
        return 6;
    if (call() != 2)
        return 7;
    teardown();
    return 0;
}

static int child_diff_signature(void)
{
    if (setup() != 0)
        return 2;
    if (weft_unregister_hostfunc(g_w, (const void *)host_mode_cb,
                                 "host_mode_cb") != WEFT_OK)
        return 3;
    int rc = weft_register_hostfunc(g_w, (const void *)host_mode_cb,
                                    "host_mode_cb", "iFii");
    teardown();
    return rc != WEFT_OK ? 0 : 4;
}

struct call_arg {
    int (*call)(void);
    volatile int *stop;
    int bad;
};

static void *call_loop(void *p)
{
    struct call_arg *a = (struct call_arg *)p;
    while (!*a->stop) {
        for (int i = 0; i < 100; ++i) {
            if (a->call() != 1) {
                a->bad = 1;
                return NULL;
            }
        }
    }
    return NULL;
}

static int child_alternate_concurrent(void)
{
    if (setup() != 0)
        return 2;
    int (*call)(void) = (int (*)(void))weft_dlsym_with_signature(
        g_w, g_lib, "call_host_mode_cb", "iFv");
    if (!call)
        return 3;
    volatile int stop = 0;
    struct call_arg arg = {call, &stop, 0};
    pthread_t th[4];
    for (int i = 0; i < 4; ++i)
        pthread_create(&th[i], NULL, call_loop, &arg);
    /* Use many distinct host_entry keys so the real engine keeps calling
     * addAlternate() (which publishes a fresh immutable snapshot) while
     * reader threads resolve/call concurrently. */
    static unsigned char dummy_entries[400][16];
    for (int i = 0; i < 400; ++i) {
        char name[64];
        snprintf(name, sizeof(name), "host_other_%d", i);
        const void *entry = (const void *)&dummy_entries[i][0];
        if (weft_register_hostfunc(g_w, entry, name, "iFv") != WEFT_OK) {
            stop = 1;
            for (int j = 0; j < 4; ++j)
                pthread_join(th[j], NULL);
            teardown();
            return 4;
        }
        if (weft_unregister_hostfunc(g_w, entry, name) != WEFT_OK) {
            stop = 1;
            for (int j = 0; j < 4; ++j)
                pthread_join(th[j], NULL);
            teardown();
            return 5;
        }
    }
    stop = 1;
    for (int i = 0; i < 4; ++i)
        pthread_join(th[i], NULL);
    int bad = arg.bad;
    teardown();
    return bad ? 6 : 0;
}

static int run_case(const char *name, int (*fn)(void))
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
    for (int i = 1; i + 1 < argc; i += 2) {
        if (strcmp(argv[i], "--guest") == 0)
            g_guest_path = argv[i + 1];
    }
    if (!g_guest_path) {
        TEST_FAIL("callback_reregister", "missing --guest");
        return 2;
    }
    int fails = 0;
    fails += run_case("callback_reregister.reregister", child_reregister);
    fails += run_case("callback_reregister.diff_signature", child_diff_signature);
    fails += run_case("callback_reregister.alternate_concurrent",
                      child_alternate_concurrent);
    return fails ? 1 : 0;
}
