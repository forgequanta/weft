#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <signal.h>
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
static int (*g_guest_inner_nested)(int);
static int (*g_guest_read_errno)(void);

static int host_fail_errno(int value)
{
    errno = value;
    return 1;
}

static int host_nested_bridge(int value)
{
    errno = 777;
    int r = g_guest_inner_nested ? g_guest_inner_nested(value) : -999;
    int host_errno_after = errno;
    return (r == value && host_errno_after == 777) ? 1 : 0;
}

static int host_nested_preserve(int outer)
{
    errno = 777;
    int r = g_guest_read_errno ? g_guest_read_errno() : -999;
    int host_errno_after = errno;
    return (r == outer && host_errno_after == 777) ? 1 : 0;
}

static void *sym(const char *name, const char *sig)
{
    void *p = weft_dlsym_with_signature(g_w, g_lib, name, sig);
    if (!p)
        TEST_FAIL("errno", "dlsym(%s, %s) failed: %s", name, sig,
                  weft_dlerror(g_w) ? weft_dlerror(g_w) : "(null)");
    return p;
}

static int setup(void)
{
    g_w = weft_load(NULL);
    if (!g_w) {
        TEST_FAIL("errno", "weft_load failed");
        return -1;
    }
    if (weft_register_hostfunc(g_w, (const void *)host_fail_errno,
                               "host_fail_errno", "iFi") != WEFT_OK) {
        TEST_FAIL("errno", "register hostfunc failed: %s",
                  weft_dlerror(g_w) ? weft_dlerror(g_w) : "(null)");
        return -1;
    }
    if (weft_register_hostfunc(g_w, (const void *)host_nested_bridge,
                               "host_nested_bridge", "iFi") != WEFT_OK) {
        TEST_FAIL("errno", "register nested hostfunc failed: %s",
                  weft_dlerror(g_w) ? weft_dlerror(g_w) : "(null)");
        return -1;
    }
    if (weft_register_hostfunc(g_w, (const void *)host_nested_preserve,
                               "host_nested_preserve", "iFi") != WEFT_OK) {
        TEST_FAIL("errno", "register nested preserve hostfunc failed: %s",
                  weft_dlerror(g_w) ? weft_dlerror(g_w) : "(null)");
        return -1;
    }
    g_lib = weft_dlopen(g_w, g_guest_path, RTLD_NOW);
    if (!g_lib) {
        TEST_FAIL("errno", "weft_dlopen failed: %s",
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

static int case_host_errno_roundtrip(void)
{
    if (setup() != 0)
        return 1;
    int (*fn)(void) = (int (*)(void))sym("guest_fail_and_return_errno", "iFv");
    errno = EDOM;
    int guest_seen = fn();
    int host_after = errno;
    teardown();
    if (guest_seen != ENOENT || host_after != EDOM) {
        TEST_FAIL("errno", "guest_seen=%d host_after=%d", guest_seen,
                  host_after);
        return 1;
    }
    return 0;
}

static int case_guest_errno_callback(void)
{
    if (setup() != 0)
        return 1;
    int (*fn)(int) = (int (*)(int))sym("guest_call_host_and_check", "iFi");
    int v = fn(1234);
    teardown();
    if (v != 1) {
        TEST_FAIL("errno", "guest errno not preserved across hostfunc");
        return 1;
    }
    return 0;
}

static int case_guest_errno_wrapper(void)
{
    if (setup() != 0)
        return 1;
    int (*fn)(int) = (int (*)(int))sym("guest_set_and_read", "iFi");
    int v = fn(4321);
    teardown();
    if (v != 4321) {
        TEST_FAIL("errno", "guest errno wrapper mismatch %d", v);
        return 1;
    }
    return 0;
}

static int case_nested_host_guest_host_errno(void)
{
    if (setup() != 0)
        return 1;
    g_guest_inner_nested = (int (*)(int))sym("guest_inner_nested", "iFi");
    int (*outer)(int, int) = (int (*)(int, int))sym("guest_outer_nested", "iFii");
    errno = EDOM;
    int v = outer(1234, 5678);
    int host_after = errno;
    g_guest_inner_nested = NULL;
    teardown();
    if (v != 1 || host_after != EDOM) {
        TEST_FAIL("errno", "nested outer=%d host_after=%d", v, host_after);
        return 1;
    }
    return 0;
}

static int case_nested_guest_errno_preserved(void)
{
    if (setup() != 0)
        return 1;
    g_guest_read_errno = (int (*)(void))sym("guest_read_errno", "iFv");
    int (*outer)(int) = (int (*)(int))sym("guest_outer_preserve", "iFi");
    errno = EDOM;
    int v = outer(2345);
    int host_after = errno;
    g_guest_read_errno = NULL;
    teardown();
    if (v != 1 || host_after != EDOM) {
        TEST_FAIL("errno", "nested preserve outer=%d host_after=%d", v,
                  host_after);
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
        TEST_FAIL("errno", "missing --guest");
        return 2;
    }
    int fails = 0;
    fails += run_case("errno.host_roundtrip", case_host_errno_roundtrip);
    fails += run_case("errno.guest_callback", case_guest_errno_callback);
    fails += run_case("errno.guest_wrapper", case_guest_errno_wrapper);
    fails += run_case("errno.nested_host_guest_host_errno",
                      case_nested_host_guest_host_errno);
    fails += run_case("errno.nested_guest_errno_preserved",
                      case_nested_guest_errno_preserved);
    return fails == 0 ? 0 : 1;
}
