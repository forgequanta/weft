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

static void *sym(const char *name, const char *sig)
{
    void *p = weft_dlsym_with_signature(g_w, g_lib, name, sig);
    if (!p)
        TEST_FAIL("pthread_once", "dlsym(%s, %s) failed: %s", name, sig,
                  weft_dlerror(g_w) ? weft_dlerror(g_w) : "(null)");
    return p;
}

static int setup(void)
{
    g_w = weft_load(NULL);
    if (!g_w) {
        TEST_FAIL("pthread_once", "weft_load failed");
        return -1;
    }
    g_lib = weft_dlopen(g_w, g_guest_path, RTLD_NOW);
    if (!g_lib) {
        TEST_FAIL("pthread_once", "weft_dlopen failed: %s",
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

struct slow_arg {
    int (*fn)(void);
    int rc;
};

static void *slow_thread(void *p)
{
    struct slow_arg *a = (struct slow_arg *)p;
    a->rc = a->fn();
    return NULL;
}

static int case_concurrent_slow(void)
{
    if (setup() != 0)
        return 1;
    int (*fn)(void) = (int (*)(void))sym("once_slow", "iFv");
    pthread_t th[8];
    struct slow_arg args[8];
    for (int i = 0; i < 8; ++i) {
        args[i].fn = fn;
        args[i].rc = -1;
        if (pthread_create(&th[i], NULL, slow_thread, &args[i]) != 0) {
            teardown();
            TEST_FAIL("pthread_once", "pthread_create failed");
            return 1;
        }
    }
    int ok = 1;
    for (int i = 0; i < 8; ++i) {
        pthread_join(th[i], NULL);
        if (args[i].rc != 11)
            ok = 0;
    }
    teardown();
    if (!ok) {
        TEST_FAIL("pthread_once", "concurrent slow once failed");
        return 1;
    }
    return 0;
}

static int case_state_done(void)
{
    if (setup() != 0)
        return 1;
    int (*fn)(void) = (int (*)(void))sym("once_state_value", "iFv");
    int v = fn();
    teardown();
    if (v != 2) {
        TEST_FAIL("pthread_once", "done state=%d expected 2", v);
        return 1;
    }
    return 0;
}

static int case_nested(void)
{
    if (setup() != 0)
        return 1;
    int (*fn)(void) = (int (*)(void))sym("once_nested", "iFv");
    int v = fn();
    teardown();
    if (v != 11) {
        TEST_FAIL("pthread_once", "nested once result=%d expected 11", v);
        return 1;
    }
    return 0;
}

struct exit_arg {
    int (*fn)(void);
    int rc;
};

static void *exit_thread(void *p)
{
    struct exit_arg *a = (struct exit_arg *)p;
    a->rc = a->fn();
    return NULL;
}

static int case_pthread_exit(void)
{
    if (setup() != 0)
        return 1;
    int (*fn)(void) = (int (*)(void))sym("once_exit_caller", "iFv");
    int (*total)(void) = (int (*)(void))sym("once_exit_total", "iFv");
    pthread_t t1, t2;
    struct exit_arg a1 = {fn, -999}, a2 = {fn, -999};
    pthread_create(&t1, NULL, exit_thread, &a1);
    pthread_create(&t2, NULL, exit_thread, &a2);
    pthread_join(t1, NULL);
    pthread_join(t2, NULL);
    int tot = total();
    teardown();
    int ok = ((a1.rc == 2 && a2.rc == -999) ||
              (a2.rc == 2 && a1.rc == -999)) && tot == 2;
    if (!ok) {
        TEST_FAIL("pthread_once", "pthread_exit cleanup rc=%d/%d total=%d",
                  a1.rc, a2.rc, tot);
        return 1;
    }
    return 0;
}

static int case_pthread_cancel(void)
{
    if (setup() != 0)
        return 1;
    int (*fn)(void) = (int (*)(void))sym("once_cancel_caller", "iFv");
    int (*total)(void) = (int (*)(void))sym("once_cancel_total", "iFv");
    pthread_t t1, t2;
    struct exit_arg a1 = {fn, -999}, a2 = {fn, -999};
    pthread_create(&t1, NULL, exit_thread, &a1);
    pthread_create(&t2, NULL, exit_thread, &a2);
    pthread_join(t1, NULL);
    pthread_join(t2, NULL);
    int tot = total();
    teardown();
    int ok = ((a1.rc == 2 && a2.rc == -999) ||
              (a2.rc == 2 && a1.rc == -999)) && tot == 2;
    if (!ok) {
        TEST_FAIL("pthread_once", "pthread_cancel cleanup rc=%d/%d total=%d",
                  a1.rc, a2.rc, tot);
        return 1;
    }
    return 0;
}

static int case_longjmp(void)
{
    if (setup() != 0)
        return 1;
    int (*fn)(void) = (int (*)(void))sym("once_longjmp_test", "iFv");
    int v = fn();
    teardown();
    if (v != 1) {
        TEST_FAIL("pthread_once", "guest longjmp recovery failed (%d)", v);
        return 1;
    }
    return 0;
}

static int case_fork_inprogress(void)
{
    if (setup() != 0)
        return 1;
    int (*start)(void) = (int (*)(void))sym("once_fork_start", "iFv");
    int (*entered)(void) = (int (*)(void))sym("once_fork_entered", "iFv");
    int (*release)(void) = (int (*)(void))sym("once_fork_release", "iFv");
    int (*child)(void) = (int (*)(void))sym("once_fork_child", "iFv");
    pthread_t th;
    struct exit_arg a = {start, -1};
    pthread_create(&th, NULL, exit_thread, &a);
    for (int i = 0; i < 2000 && !entered(); ++i)
        usleep(1000);
    if (!entered()) {
        release();
        pthread_join(th, NULL);
        teardown();
        TEST_FAIL("pthread_once", "callback did not start before fork");
        return 1;
    }
    pid_t pid = fork();
    if (pid == 0) {
        int v = child();
        _exit(v == 1 ? 0 : 3);
    }
    if (pid < 0) {
        release();
        pthread_join(th, NULL);
        teardown();
        TEST_FAIL("pthread_once", "fork failed");
        return 1;
    }
    release();
    pthread_join(th, NULL);
    int st = 0;
    waitpid(pid, &st, 0);
    teardown();
    if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
        TEST_FAIL("pthread_once", "fork child recovery failed status=%d", st);
        return 1;
    }
    return 0;
}

static int case_errno(void)
{
    if (setup() != 0)
        return 1;
    int (*fn)(int) = (int (*)(int))sym("once_errno_test", "iFi");
    int v = fn(1234);
    teardown();
    if (v != 1) {
        TEST_FAIL("pthread_once", "errno not preserved across once");
        return 1;
    }
    return 0;
}

struct cont_errno_arg {
    int (*fn)(int);
    int sentinel;
    int rc;
};

static void *cont_errno_thread(void *p)
{
    struct cont_errno_arg *a = (struct cont_errno_arg *)p;
    a->rc = a->fn(a->sentinel);
    return NULL;
}

static int case_contention_errno(void)
{
    if (setup() != 0)
        return 1;
    int (*fn)(int) = (int (*)(int))sym("once_contention_errno", "iFi");
    int (*total)(void) = (int (*)(void))sym("once_contention_total", "iFv");
    pthread_t th[6];
    struct cont_errno_arg args[6];
    for (int i = 0; i < 6; ++i) {
        args[i].fn = fn;
        args[i].sentinel = 2000 + i;
        args[i].rc = 0;
        if (pthread_create(&th[i], NULL, cont_errno_thread, &args[i]) != 0) {
            teardown();
            TEST_FAIL("pthread_once", "contention pthread_create failed");
            return 1;
        }
    }
    int ok = 1;
    for (int i = 0; i < 6; ++i) {
        pthread_join(th[i], NULL);
        if (args[i].rc != 1)
            ok = 0;
    }
    int calls = total();
    teardown();
    if (!ok || calls != 1) {
        TEST_FAIL("pthread_once",
                  "contention once errno/execution failed (calls=%d)", calls);
        return 1;
    }
    return 0;
}

static int case_done_fork_active_cleanup(void)
{
    if (setup() != 0)
        return 1;
    int (*prepare)(void) = (int (*)(void))sym("once_done_fork_prepare", "iFv");
    int (*childfn)(void) = (int (*)(void))sym("once_done_fork_child", "iFv");
    int before = prepare();
    pid_t pid = fork();
    if (pid == 0) {
        int after = childfn();
        _exit(after == before ? 0 : 4);
    }
    int st = 0;
    waitpid(pid, &st, 0);
    teardown();
    if (before != 1 || !WIFEXITED(st) || WEXITSTATUS(st) != 0) {
        TEST_FAIL("pthread_once",
                  "completed once reran in fork child (before=%d status=%d)",
                  before, st);
        return 1;
    }
    return 0;
}



static int run_case(const char *name, int (*fn)(void))
{
    pid_t pid = fork();
    if (pid == 0)
        _exit(fn());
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
        TEST_FAIL("pthread_once", "missing --guest");
        return 2;
    }
    int fails = 0;
    fails += run_case("pthread_once.concurrent_slow", case_concurrent_slow);
    fails += run_case("pthread_once.state_done", case_state_done);
    fails += run_case("pthread_once.nested", case_nested);
    fails += run_case("pthread_once.pthread_exit", case_pthread_exit);
    fails += run_case("pthread_once.pthread_cancel", case_pthread_cancel);
    fails += run_case("pthread_once.guest_longjmp", case_longjmp);
    fails += run_case("pthread_once.fork_inprogress", case_fork_inprogress);
    fails += run_case("pthread_once.errno", case_errno);
    fails += run_case("pthread_once.contention_errno", case_contention_errno);
    fails += run_case("pthread_once.completed_fork_child_no_rerun",
                      case_done_fork_active_cleanup);
    return fails == 0 ? 0 : 1;
}
