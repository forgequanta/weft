/*
 * Host runner for the generated-style shim linked against
 * compat/weft_nbl_runtime.c + libweft.so (never libnbl.so).
 */
#define _GNU_SOURCE 1
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "runtime/nbl_runtime.h"
#include "compat_runner.h"

struct Pair {
    int32_t a;
    double b;
};

extern const char *shim_hello(void);
extern int shim_add(int, int);
extern char *shim_str_dup(const char *);
extern void shim_free_str(char *);
extern long double shim_ld_exact(void);
extern struct Pair shim_make_pair(int, double);
extern double shim_pair_sum(struct Pair);
extern int shim_call_cb(int (*)(int, int), int, int);

static int g_cb_calls;
static int host_cb(int a, int b)
{
    g_cb_calls++;
    return a * 10 + b;
}

static int g_cb2_calls;
static int host_cb2(int a, int b)
{
    g_cb2_calls++;
    return a * 10 + b;
}

static int case_generated_wrapper(void)
{
    int expected_add = getenv("WEFT_COMPAT_TAMPER") ? 6 : 7;
    char *s;
    struct Pair p;
    long double ld;
    int r;

    CHECK(shim_add(3, 4) == expected_add, "shim_add expected %d", expected_add);
    CHECK(strcmp(shim_hello(), "hello from x86_64 shim") == 0, "shim_hello");
    s = shim_str_dup("round-trip-string");
    CHECK(s != NULL && strcmp(s, "round-trip-string") == 0, "shim_str_dup");
    shim_free_str(s);

    ld = shim_ld_exact();
    CHECK(ld > 1.0L && (ld - 1.0L) == ldexpl(1.0L, -60),
          "D precision lost: got %.36Lg", ld);

    p = shim_make_pair(7, 2.5);
    CHECK(p.a == 7 && p.b == 2.5, "shim_make_pair got {%d, %g}", p.a, p.b);
    CHECK(shim_pair_sum(p) == 9.5, "shim_pair_sum");

    g_cb_calls = 0;
    r = shim_call_cb(host_cb, 3, 4);
    CHECK(r == 34 && g_cb_calls == 1,
          "shim_call_cb expected 34/1 got %d/%d", r, g_cb_calls);
    r = shim_call_cb(host_cb, 5, 6);
    CHECK(r == 56 && g_cb_calls == 2,
          "second shim_call_cb expected 56/2 got %d/%d", r, g_cb_calls);
    return 0;
}

static int case_runtime_errors(void)
{
    int (*add)(int, int);
    int dummy = 0;

    CHECK(nbl_rt_ensure(), "nbl_rt_ensure failed");
    add = (int (*)(int, int))nbl_rt_resolve("shim_add", "iFii");
    CHECK(add != NULL && add(4, 5) == 9, "resolve shim_add failed");
    CHECK(nbl_rt_resolve("no_such_symbol", "iFv") == NULL,
          "missing symbol resolved unexpectedly");
    CHECK(nbl_rt_resolve("shim_add", "bad_sig") == NULL,
          "invalid signature resolved unexpectedly");
    CHECK(nbl_rt_resolve("shim_add", "iFiiV") == NULL,
          "host->guest variadic stub unexpectedly supported");
    CHECK(nbl_rt_register_cb(NULL, 0x1234u, "iFii") == 0,
          "NULL callback registration should be a no-op");
    CHECK(nbl_rt_register_cb((void *)&dummy, 0x1234u, "not_a_sig") < 0,
          "invalid callback signature should fail");
    CHECK(nbl_rt_unregister_cb(NULL) < 0,
          "NULL callback unregister should fail");
    return 0;
}

static int case_callback_unregister_contract(void)
{
    int (*call_cb)(int (*)(int, int), int, int);
    int r;

    CHECK(nbl_rt_ensure(), "nbl_rt_ensure failed");
    call_cb = (int (*)(int (*)(int, int), int, int))nbl_rt_resolve(
        "shim_call_cb", "iFpii");
    CHECK(call_cb != NULL, "resolve shim_call_cb failed");

    g_cb_calls = 0;
    g_cb2_calls = 0;
    CHECK(nbl_rt_register_cb((void *)&host_cb, 0x1234u, "iFii") == 0,
          "register_cb failed");
    CHECK(nbl_rt_register_cb((void *)&host_cb, 0x1234u, "iFii") == 0,
          "duplicate same signature should reuse");
    CHECK(nbl_rt_register_cb((void *)&host_cb, 0x1235u, "dFdd") < 0,
          "same pointer with different signature should fail");

    r = call_cb(host_cb, 3, 4);
    CHECK(r == 34 && g_cb_calls == 1,
          "callback call expected 34/1 got %d/%d", r, g_cb_calls);

    CHECK(nbl_rt_unregister_cb((void *)&host_cb) == 0, "unregister_cb failed");
    /* Old bridge pointers are caller UB after unregister and are not called.
     * Observable checks cover host not being invoked, duplicate unregister
     * failure, re-registration, and an unrelated callback still working. */
    CHECK(g_cb_calls == 1,
          "unregister unexpectedly invoked host callback: calls=%d",
          g_cb_calls);
    CHECK(nbl_rt_unregister_cb((void *)&host_cb) < 0,
          "second unregister_cb should fail");

    CHECK(nbl_rt_register_cb((void *)&host_cb, 0x1234u, "iFii") == 0,
          "re-register after unregister should succeed");
    CHECK(nbl_rt_unregister_cb((void *)&host_cb) == 0,
          "second-cycle unregister_cb failed");
    CHECK(nbl_rt_unregister_cb((void *)&host_cb) < 0,
          "duplicate unregister after re-register should fail");

    CHECK(nbl_rt_register_cb((void *)&host_cb2, 0x2234u, "iFii") == 0,
          "register_cb(host_cb2) failed");
    r = call_cb(host_cb2, 5, 6);
    CHECK(r == 56 && g_cb2_calls == 1,
          "new callback call expected 56/1 got %d/%d", r, g_cb2_calls);
    CHECK(g_cb_calls == 1,
          "new callback invocation leaked into unregistered host_cb: %d",
          g_cb_calls);
    CHECK(nbl_rt_unregister_cb((void *)&host_cb2) == 0,
          "unregister_cb(host_cb2) failed");
    CHECK(nbl_rt_unregister_cb((void *)&host_cb2) < 0,
          "duplicate unregister_cb(host_cb2) should fail");
    return 0;
}

static int case_shutdown_reload(void)
{
    int (*add1)(int, int);
    int (*add2)(int, int);

    CHECK(nbl_rt_ensure(), "initial ensure failed");
    add1 = (int (*)(int, int))nbl_rt_resolve("shim_add", "iFii");
    CHECK(add1 != NULL && add1(2, 3) == 5, "first add failed");
    nbl_rt_shutdown();
    nbl_rt_shutdown();
    CHECK(nbl_rt_ensure(), "re-ensure failed");
    add2 = (int (*)(int, int))nbl_rt_resolve("shim_add", "iFii");
    CHECK(add2 != NULL && add2(4, 6) == 10, "second add failed");
    nbl_rt_shutdown();
    return 0;
}

int main(int argc, char **argv)
{
    int no_fork = 0;
    int fails = 0;
    int i;

    for (i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--no-fork") == 0)
            no_fork = 1;
    }
    fails += compat_run_case("shim.generated_wrapper",
                             case_generated_wrapper, no_fork);
    fails += compat_run_case("shim.runtime_errors", case_runtime_errors,
                             no_fork);
    fails += compat_run_case("shim.callback_unregister_contract",
                             case_callback_unregister_contract, no_fork);
    fails += compat_run_case("shim.shutdown_reload", case_shutdown_reload,
                             no_fork);
    return fails == 0 ? 0 : 1;
}
