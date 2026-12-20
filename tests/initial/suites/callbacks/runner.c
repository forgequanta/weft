/*
 * Host-side runner for the callback/host-bridge initial suite (task 4.3).
 *
 * The runner links against $WEFT_BUILD_DIR/libweft.so. Weak symbol references
 * are used so that --compile / red-state runs still execute each case and
 * report a proper [FAIL] line when libweft does not yet implement the API.
 *
 * Each case is executed in a forked child by default so that a crash/SIGSEGV
 * in one callback scenario is reported without killing the whole runner.
 * --no-fork (or WEFT_NO_FORK=1) runs cases in-process for debugging.
 */

#define _GNU_SOURCE
#include <dlfcn.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "weft.h"
#include "../../common.h"

#pragma weak weft_load
#pragma weak weft_unload
#pragma weak weft_dlopen
#pragma weak weft_dlclose
#pragma weak weft_dlsym_with_signature
#pragma weak weft_dlerror
#pragma weak weft_register_hostfunc
#pragma weak weft_register_hostfunc_with_callback
#pragma weak weft_register_hostfunc_with_callback_arg
#pragma weak weft_register_hostfunc_with_vaargs_policy
#pragma weak weft_unregister_hostfunc

static const char *g_case_name = "callbacks";
static char g_case_label[128];
static weft_ctx *g_no_fork_hold = NULL;

#define CHECK(cond, ...)                                                   \
    do {                                                                   \
        if (!(cond)) {                                                     \
            TEST_FAIL(g_case_name, __VA_ARGS__);                           \
            return 1;                                                      \
        }                                                                  \
    } while (0)

#define CHECK_INT(actual, expected)                                        \
    do {                                                                   \
        long long _a = (long long)(actual);                                \
        long long _e = (long long)(expected);                              \
        if (_a != _e) {                                                    \
            TEST_FAIL(g_case_name, "%s: got %lld, expected %lld",          \
                      #actual, _a, _e);                                    \
            return 1;                                                      \
        }                                                                  \
    } while (0)

#define CHECK_NEAR(actual, expected, eps)                                  \
    do {                                                                   \
        double _a = (double)(actual);                                      \
        double _e = (double)(expected);                                    \
        double _d = fabs(_a - _e);                                         \
        if (!(_d <= (eps))) {                                              \
            TEST_FAIL(g_case_name, "%s: got %.17g, expected %.17g",        \
                      #actual, _a, _e);                                    \
            return 1;                                                      \
        }                                                                  \
    } while (0)

#define RESOLVE(var, type, w, h, sym, sig)                                 \
    type var = (type)resolve_guest((w), (h), (sym), (sig));                \
    if ((var) == NULL) {                                                   \
        return 1;                                                          \
    }

struct Pair {
    int a;
    double b;
};

/* ------------------------------------------------------------------ */
/* Host callbacks                                                      */
/* ------------------------------------------------------------------ */

static int g_scalar_calls;
static int g_scalar_a;
static int g_scalar_b;

static int host_scalar(int a, int b)
{
    g_scalar_calls++;
    g_scalar_a = a;
    g_scalar_b = b;
    return a * 3 - b;
}

static int g_float_calls;

static double host_float(double a, float b)
{
    g_float_calls++;
    return a * 2.0 + (double)b;
}

static int g_string_calls;
static char g_string_buf[256];

static const char *host_string(const char *s)
{
    g_string_calls++;
    if (s == NULL) {
        return "(null)";
    }
    snprintf(g_string_buf, sizeof(g_string_buf), "cb:%s", s);
    return g_string_buf;
}

static const char *host_string_null(const char *s)
{
    (void)s;
    return NULL;
}

static int g_multi_calls[8];

#define DEF_MULTI_CB(idx)                                                  \
    static int host_c##idx(int x)                                          \
    {                                                                      \
        g_multi_calls[idx]++;                                              \
        return x + (idx + 1);                                              \
    }

DEF_MULTI_CB(0)
DEF_MULTI_CB(1)
DEF_MULTI_CB(2)
DEF_MULTI_CB(3)
DEF_MULTI_CB(4)
DEF_MULTI_CB(5)
DEF_MULTI_CB(6)
DEF_MULTI_CB(7)

static int (*const host_multi_fns[8])(int) = {
    host_c0, host_c1, host_c2, host_c3,
    host_c4, host_c5, host_c6, host_c7
};

static void reset_multi_counts(void)
{
    memset(g_multi_calls, 0, sizeof(g_multi_calls));
}

static int g_reenter_calls;
static int g_reenter_remaining;
static int (*g_reenter_stub)(int (*)(int), int, int);

static int host_reenter_cb(int x)
{
    int y;

    g_reenter_calls++;
    y = x * 2 + 1;
    if (g_reenter_remaining > 1) {
        g_reenter_remaining--;
        if (g_reenter_stub == NULL) {
            return -999;
        }
        return g_reenter_stub(host_reenter_cb, g_reenter_remaining, y);
    }
    return y;
}

static atomic_int g_thread_calls;
static atomic_int g_bg_calls;

static int host_thread_cb(int x)
{
    atomic_fetch_add(&g_thread_calls, 1);
    return (x & 7) + 1;
}

static int host_bg_cb(int x)
{
    atomic_fetch_add(&g_bg_calls, 1);
    return x + 1000;
}

static int g_pair_calls;

static struct Pair host_pair(struct Pair in)
{
    struct Pair out;

    g_pair_calls++;
    out.a = in.a * 2 + 1;
    out.b = in.b + 0.5;
    return out;
}

static int g_inout_calls;

static int host_inout(int *p)
{
    g_inout_calls++;
    if (p == NULL) {
        return -1;
    }
    *p = *p * 2 + 3;
    return 0;
}

static int g_error_calls;

static int host_error_cb(int x)
{
    (void)x;
    g_error_calls++;
    return -7;
}

static int g_unreg_calls;

static int host_unreg_cb(int x)
{
    g_unreg_calls++;
    return x + 1;
}

static int g_va_calls;
static int g_va_sig_calls;

static void host_get_args(void *ctx, char *out_sig)
{
    (void)ctx;
    g_va_sig_calls++;
    /* Guest cb_va_call passes fixed (a,b) plus one vararg c. */
    strcpy(out_sig, "iFi");
}

static int host_va_fixed(int f1, int f2, ...)
{
    va_list ap;
    int x;

    va_start(ap, f2);
    x = va_arg(ap, int);
    va_end(ap);
    g_va_calls++;
    return f1 * 100 + f2 * 10 + x;
}

static int g_null_va_calls;
static int g_null_va2_calls;
static int g_null_va_saw_null;

static int host_va_null_impl(int *counter, int tag, va_list ap)
{
    int sum = tag;
    int count = 0;
    const char *s;

    while ((s = va_arg(ap, const char *)) != NULL) {
        sum += (int)strlen(s);
        if (++count > 16) {
            return -999;
        }
    }
    g_null_va_saw_null = (s == NULL);
    (*counter)++;
    return sum;
}

static int host_va_null(int tag, ...)
{
    va_list ap;
    int r;

    va_start(ap, tag);
    r = host_va_null_impl(&g_null_va_calls, tag, ap);
    va_end(ap);
    return r;
}

static int host_va_null2(int tag, ...)
{
    va_list ap;
    const char *s1;
    const char *s2;
    int r;

    /* include_terminator=0 omits the trailing NULL from the host call list
     * (see docs/spikes/abi-nbl.md), so a NULL-sentinel reader is unsafe.
     * This count-aware consumer knows the test passes exactly two strings. */
    va_start(ap, tag);
    s1 = va_arg(ap, const char *);
    s2 = va_arg(ap, const char *);
    va_end(ap);
    g_null_va2_calls++;
    if (s1 == NULL || s2 == NULL) {
        return -999;
    }
    r = tag + (int)strlen(s1) + (int)strlen(s2);
    return r;
}

static int g_cb_arg_calls;
static int g_cb_arg_sig_calls;
static int g_cb_arg_ctx_ok;

static int host_cb_arg(void *p0, void *p1, const char *fmt, void *p3,
                       va_list ap)
{
    int a = va_arg(ap, int);
    double d = va_arg(ap, double);

    g_cb_arg_calls++;
    if (fmt == NULL || strcmp(fmt, "FMT") != 0)
        return -1;
    return (int)(uintptr_t)p0 + (int)(uintptr_t)p1 + (int)strlen(fmt) +
           (int)(uintptr_t)p3 + a * 10 + (int)(d * 100.0);
}

static void host_get_fmt_sig(void *ctx, char *out_sig)
{
    g_cb_arg_sig_calls++;
    if (ctx != NULL && strcmp((const char *)ctx, "FMT") == 0) {
        g_cb_arg_ctx_ok = 1;
        strcpy(out_sig, "iFid");
    } else {
        out_sig[0] = '\0';
    }
}

/* ------------------------------------------------------------------ */
/* Setup helpers                                                       */
/* ------------------------------------------------------------------ */

static int api_available(const char **missing)
{
    if (weft_load == NULL) { *missing = "weft_load"; return 0; }
    if (weft_unload == NULL) { *missing = "weft_unload"; return 0; }
    if (weft_dlopen == NULL) { *missing = "weft_dlopen"; return 0; }
    if (weft_dlclose == NULL) { *missing = "weft_dlclose"; return 0; }
    if (weft_dlsym_with_signature == NULL) {
        *missing = "weft_dlsym_with_signature";
        return 0;
    }
    if (weft_dlerror == NULL) { *missing = "weft_dlerror"; return 0; }
    if (weft_register_hostfunc == NULL) {
        *missing = "weft_register_hostfunc";
        return 0;
    }
    if (weft_unregister_hostfunc == NULL) {
        *missing = "weft_unregister_hostfunc";
        return 0;
    }
    *missing = NULL;
    return 1;
}

static int case_begin(const char *guest, weft_ctx **out_w, void **out_h)
{
    const char *missing = NULL;
    weft_config cfg;
    weft_ctx *w;
    void *h;

    if (!api_available(&missing)) {
        TEST_FAIL(g_case_name,
                  "libweft.so does not provide %s (runtime not implemented?)",
                  missing);
        return 1;
    }

    memset(&cfg, 0, sizeof(cfg));
    cfg.struct_size = sizeof(cfg);
    cfg.abi_version = WEFT_ABI_VERSION;
    cfg.library_paths = NULL;
    cfg.dynarec = -1;
    cfg.trace = 0;
    cfg.log_path = NULL;
    cfg.exit_policy = WEFT_EXIT_LINUX;
    cfg.host_dispatch_signal = 0;
    cfg.guest_stack_size = 0;

    w = weft_load(&cfg);
    if (w == NULL) {
        const char *e = weft_dlerror(w);
        TEST_FAIL(g_case_name, "weft_load failed%s%s",
                  e ? ": " : "", e ? e : "");
        return 1;
    }

    h = weft_dlopen(w, guest, RTLD_NOW);
    if (h == NULL) {
        const char *e = weft_dlerror(w);
        TEST_FAIL(g_case_name, "weft_dlopen(%s) failed: %s",
                  guest, e ? e : "(no error)");
        weft_unload(w);
        return 1;
    }

    *out_w = w;
    *out_h = h;
    return 0;
}

static void case_end(weft_ctx *w, void *h)
{
    if (weft_dlclose != NULL && h != NULL) {
        (void)weft_dlclose(w, h);
    }
    if (weft_unload != NULL && w != NULL) {
        (void)weft_unload(w);
    }
}

static void *resolve_guest(weft_ctx *w, void *h, const char *sym,
                           const char *sig)
{
    void *p = weft_dlsym_with_signature(w, h, sym, sig);
    if (p == NULL) {
        const char *e = weft_dlerror(w);
        TEST_FAIL(g_case_name, "weft_dlsym_with_signature(%s, %s) failed: %s",
                  sym, sig, e ? e : "(no error)");
    }
    return p;
}

static int reg_func(weft_ctx *w, const void *fn, const char *name,
                    const char *sig)
{
    return weft_register_hostfunc(w, fn, name, sig);
}

/* ------------------------------------------------------------------ */
/* Guest function pointer types                                        */
/* ------------------------------------------------------------------ */

typedef int (*guest_scalar_fn)(int (*)(int, int), int, int);
typedef double (*guest_float_fn)(double (*)(double, float), double, float);
typedef const char *(*guest_string_fn)(const char *(*)(const char *),
                                       const char *);
typedef int (*guest_multi_fn)(int, int (*[])(int));
typedef int (*guest_four_fn)(int (*)(int), int (*)(int), int (*)(int),
                             int (*)(int), int);
typedef int (*guest_eight_fn)(int (*)(int), int (*)(int), int (*)(int),
                              int (*)(int), int (*)(int), int (*)(int),
                              int (*)(int), int (*)(int), int);
typedef int (*guest_reenter_fn)(int (*)(int), int, int);
typedef int (*guest_threads_fn)(int (*)(int), int, int);
typedef int (*guest_background_fn)(int (*)(int), int);
typedef struct Pair (*guest_struct_fn)(struct Pair (*)(struct Pair),
                                       struct Pair);
typedef void (*guest_inout_fn)(int (*)(int *), int *);
typedef int (*guest_null_fn)(int (*)(int), int);
typedef int (*guest_va_call_fn)(int (*)(int, int, ...), int, int, int);
typedef int (*guest_va_null_fn)(int (*)(int, ...), int, const char *,
                                const char *, const char *);
typedef int (*guest_va_arg_fn)(int (*)(void *, void *, const char *, void *,
                                       va_list),
                               void *, void *, const char *, void *, int,
                               double);

/* ------------------------------------------------------------------ */
/* Cases                                                               */
/* ------------------------------------------------------------------ */

static int case_scalar(const char *guest)
{
    weft_ctx *w;
    void *h;
    int r;

    g_scalar_calls = 0;
    g_scalar_a = 0;
    g_scalar_b = 0;

    if (case_begin(guest, &w, &h) != 0) return 1;
    RESOLVE(guest_scalar, guest_scalar_fn, w, h, "cb_scalar", "iFpii");
    CHECK(reg_func(w, (const void *)host_scalar, "host_scalar", "iFii") ==
              WEFT_OK,
          "register_hostfunc(host_scalar, iFii) failed");

    r = guest_scalar(host_scalar, 7, -5);
    if (getenv("WEFT_CALLBACKS_TAMPER") != NULL)
        r++; /* negative self-check: harness must report FAIL */
    CHECK_INT(r, 26);
    CHECK_INT(g_scalar_calls, 1);
    CHECK_INT(g_scalar_a, 7);
    CHECK_INT(g_scalar_b, -5);

    case_end(w, h);
    TEST_PASS(g_case_name);
    return 0;
}

static int case_float(const char *guest)
{
    weft_ctx *w;
    void *h;
    double r;
    double nan_r;

    g_float_calls = 0;

    if (case_begin(guest, &w, &h) != 0) return 1;
    RESOLVE(guest_float, guest_float_fn, w, h, "cb_float", "dFpdf");
    CHECK(reg_func(w, (const void *)host_float, "host_float", "dFdf") ==
              WEFT_OK,
          "register_hostfunc(host_float, dFdf) failed");

    r = guest_float(host_float, 1.5, 2.25f);
    CHECK_NEAR(r, 5.25, 1e-12);
    CHECK_INT(g_float_calls, 1);

    nan_r = guest_float(host_float, NAN, 1.0f);
    CHECK(isnan(nan_r), "NaN through callback became %g", nan_r);
    CHECK_INT(g_float_calls, 2);

    case_end(w, h);
    TEST_PASS(g_case_name);
    return 0;
}

static int case_string(const char *guest)
{
    weft_ctx *w;
    void *h;
    const char *r;

    g_string_calls = 0;

    if (case_begin(guest, &w, &h) != 0) return 1;
    RESOLVE(guest_string, guest_string_fn, w, h, "cb_string", "pFpp");
    CHECK(reg_func(w, (const void *)host_string, "host_string", "pFp") ==
              WEFT_OK,
          "register_hostfunc(host_string, pFp) failed");

    r = guest_string(host_string, "weft");
    CHECK(r != NULL && strcmp(r, "cb:weft") == 0,
          "string callback returned \"%s\", expected \"cb:weft\"",
          r ? r : "(null)");

    r = guest_string(host_string, NULL);
    CHECK(r != NULL && strcmp(r, "(null)") == 0,
          "NULL string callback returned \"%s\", expected \"(null)\"",
          r ? r : "(null)");
    CHECK_INT(g_string_calls, 2);

    case_end(w, h);
    TEST_PASS(g_case_name);
    return 0;
}

static int case_multi(const char *guest)
{
    weft_ctx *w;
    void *h;
    int i;
    int r;
    int (*arr[4])(int);

    if (case_begin(guest, &w, &h) != 0) return 1;

    for (i = 0; i < 8; i++) {
        char name[32];
        snprintf(name, sizeof(name), "host_c%d", i);
        CHECK(reg_func(w, (const void *)host_multi_fns[i], name, "iFi") ==
                  WEFT_OK,
              "register_hostfunc(%s, iFi) failed", name);
    }

    RESOLVE(guest_four, guest_four_fn, w, h, "cb_four", "iFppppi");
    RESOLVE(guest_eight, guest_eight_fn, w, h, "cb_eight", "iFppppppppi");
    RESOLVE(guest_multi, guest_multi_fn, w, h, "cb_multi", "iFip");

    reset_multi_counts();
    r = guest_four(host_c0, host_c1, host_c2, host_c3, 10);
    CHECK_INT(r, 50);
    for (i = 0; i < 4; i++) CHECK_INT(g_multi_calls[i], 1);

    reset_multi_counts();
    r = guest_four(host_c0, NULL, host_c2, host_c3, 10);
    CHECK_INT(r, -101);
    for (i = 0; i < 8; i++) CHECK_INT(g_multi_calls[i], 0);

    reset_multi_counts();
    r = guest_eight(host_c0, host_c1, host_c2, host_c3,
                    host_c4, host_c5, host_c6, host_c7, 10);
    CHECK_INT(r, 116);
    for (i = 0; i < 8; i++) CHECK_INT(g_multi_calls[i], 1);

    reset_multi_counts();
    r = guest_eight(host_c0, host_c1, host_c2, host_c3,
                    host_c4, host_c5, host_c6, NULL, 10);
    CHECK_INT(r, -107);
    for (i = 0; i < 8; i++) CHECK_INT(g_multi_calls[i], 0);

    arr[0] = host_c0;
    arr[1] = host_c1;
    arr[2] = host_c2;
    arr[3] = host_c3;
    reset_multi_counts();
    r = guest_multi(4, arr);
    CHECK_INT(r, 16);
    for (i = 0; i < 4; i++) CHECK_INT(g_multi_calls[i], 1);

    r = guest_multi(0, arr);
    CHECK_INT(r, -1);
    r = guest_multi(4, NULL);
    CHECK_INT(r, -1);

    arr[2] = NULL;
    reset_multi_counts();
    r = guest_multi(4, arr);
    CHECK_INT(r, -102);
    for (i = 0; i < 4; i++) CHECK_INT(g_multi_calls[i], 0);

    case_end(w, h);
    TEST_PASS(g_case_name);
    return 0;
}

static int case_null_error(const char *guest)
{
    weft_ctx *w;
    void *h;
    guest_null_fn guest_null;
    guest_string_fn guest_string;
    const char *sr;
    int r;

    g_error_calls = 0;

    if (case_begin(guest, &w, &h) != 0) return 1;
    guest_null = (guest_null_fn)resolve_guest(w, h, "cb_null", "iFpi");
    if (guest_null == NULL) return 1;
    guest_string =
        (guest_string_fn)resolve_guest(w, h, "cb_string", "pFpp");
    if (guest_string == NULL) return 1;

    CHECK(reg_func(w, (const void *)host_error_cb, "host_error_cb", "iFi") ==
              WEFT_OK,
          "register_hostfunc(host_error_cb, iFi) failed");
    CHECK(reg_func(w, (const void *)host_string_null, "host_string_null",
                   "pFp") == WEFT_OK,
          "register_hostfunc(host_string_null, pFp) failed");

    r = guest_null(NULL, 42);
    CHECK_INT(r, -1000);

    r = guest_null(host_error_cb, 42);
    CHECK_INT(r, -7);
    CHECK_INT(g_error_calls, 1);

    sr = guest_string(host_string_null, "ignored");
    CHECK(sr == NULL, "NULL-returning callback became \"%s\"",
          sr ? sr : "(null)");

    case_end(w, h);
    TEST_PASS(g_case_name);
    return 0;
}

static int case_reenter(const char *guest)
{
    weft_ctx *w;
    void *h;
    guest_reenter_fn guest_reenter;
    int r;

    g_reenter_calls = 0;
    g_reenter_remaining = 0;
    g_reenter_stub = NULL;

    if (case_begin(guest, &w, &h) != 0) return 1;
    CHECK(reg_func(w, (const void *)host_reenter_cb, "host_reenter_cb",
                   "iFi") == WEFT_OK,
          "register_hostfunc(host_reenter_cb, iFi) failed");
    guest_reenter =
        (guest_reenter_fn)resolve_guest(w, h, "cb_reenter", "iFpii");
    if (guest_reenter == NULL) return 1;

    g_reenter_stub = guest_reenter;
    g_reenter_remaining = 3;
    r = guest_reenter(host_reenter_cb, 3, 1);
    CHECK_INT(r, 15);
    CHECK_INT(g_reenter_calls, 3);
    CHECK_INT(g_reenter_remaining, 1);

    r = guest_reenter(host_reenter_cb, 0, 99);
    CHECK_INT(r, 99);
    CHECK_INT(g_reenter_calls, 3);

    r = guest_reenter(NULL, 2, 5);
    CHECK_INT(r, -1);
    CHECK_INT(g_reenter_calls, 3);

    case_end(w, h);
    TEST_PASS(g_case_name);
    return 0;
}

/* Legal concurrent public hostfunc stress on the real engine: host call
 * threads keep using one stable registered callback while a toggler
 * registers/unregisters different hostfunc entries concurrently. */
static atomic_int g_stress_host_calls;

static int host_stress_cb(int a, int b)
{
    atomic_fetch_add_explicit(&g_stress_host_calls, 1, memory_order_relaxed);
    return a + b + 100;
}

static int host_stress_toggle_cb(int a, int b)
{
    return a * 3 + b;
}

struct stress_worker_arg {
    guest_scalar_fn guest_scalar;
    int tid;
    int iters;
    pthread_barrier_t *start;
    atomic_int *ok;
    atomic_int *bad;
};

static void *stress_dispatch_worker(void *opaque)
{
    struct stress_worker_arg *a = (struct stress_worker_arg *)opaque;
    int i;

    pthread_barrier_wait(a->start);
    for (i = 0; i < a->iters; i++) {
        int expect = a->tid + i + 100;
        int r = a->guest_scalar(host_stress_cb, a->tid, i);
        if (r == expect) {
            atomic_fetch_add_explicit(a->ok, 1, memory_order_relaxed);
        } else {
            if (atomic_fetch_add_explicit(a->bad, 1, memory_order_relaxed) ==
                0)
                fprintf(stderr,
                        "callbacks.concurrent_registry: unexpected result %d "
                        "(expected %d)\n",
                        r, expect);
        }
    }
    return NULL;
}

struct stress_toggle_arg {
    weft_ctx *w;
    int cycles;
    pthread_barrier_t *start;
    atomic_int *errors;
};

static void *stress_toggle_worker(void *opaque)
{
    struct stress_toggle_arg *a = (struct stress_toggle_arg *)opaque;
    int i;

    pthread_barrier_wait(a->start);
    for (i = 0; i < a->cycles; i++) {
        char name[64];
        int rc;
        snprintf(name, sizeof(name), "host_stress_toggle_%d", i & 7);
        rc = weft_register_hostfunc(a->w,
                                    (const void *)host_stress_toggle_cb,
                                    name, "iFii");
        if (rc != WEFT_OK) {
            fprintf(stderr,
                    "callbacks.concurrent_registry: register cycle %d rc=%d\n",
                    i, rc);
            atomic_fetch_add_explicit(a->errors, 1, memory_order_relaxed);
            return NULL;
        }
        sched_yield();
        rc = weft_unregister_hostfunc(a->w,
                                      (const void *)host_stress_toggle_cb,
                                      name);
        if (rc != WEFT_OK) {
            fprintf(stderr,
                    "callbacks.concurrent_registry: unregister cycle %d rc=%d\n",
                    i, rc);
            atomic_fetch_add_explicit(a->errors, 1, memory_order_relaxed);
            return NULL;
        }
        sched_yield();
    }
    return NULL;
}

static int case_concurrent_registry(const char *guest)
{
    enum { NWORKERS = 4, ITERS = 1500, CYCLES = 300 };
    weft_ctx *w;
    void *h;
    guest_scalar_fn guest_scalar;
    pthread_barrier_t start;
    pthread_t workers[NWORKERS];
    pthread_t toggler;
    struct stress_worker_arg args[NWORKERS];
    struct stress_toggle_arg toggle;
    atomic_int ok, bad, errors;
    int i;
    int rc = 0;

    atomic_init(&g_stress_host_calls, 0);
    atomic_init(&ok, 0);
    atomic_init(&bad, 0);
    atomic_init(&errors, 0);

    if (case_begin(guest, &w, &h) != 0)
        return 1;
    CHECK(reg_func(w, (const void *)host_stress_cb, "host_stress_cb",
                   "iFii") == WEFT_OK,
          "register_hostfunc(host_stress_cb) failed");
    guest_scalar =
        (guest_scalar_fn)resolve_guest(w, h, "cb_scalar", "iFpii");
    if (guest_scalar == NULL) {
        case_end(w, h);
        return 1;
    }
    pthread_barrier_init(&start, NULL, NWORKERS + 1);
    for (i = 0; i < NWORKERS; i++) {
        args[i].guest_scalar = guest_scalar;
        args[i].tid = i + 1;
        args[i].iters = ITERS;
        args[i].start = &start;
        args[i].ok = &ok;
        args[i].bad = &bad;
        CHECK(pthread_create(&workers[i], NULL, stress_dispatch_worker,
                             &args[i]) == 0,
              "pthread_create dispatch worker %d failed", i);
    }
    toggle.w = w;
    toggle.cycles = CYCLES;
    toggle.start = &start;
    toggle.errors = &errors;
    CHECK(pthread_create(&toggler, NULL, stress_toggle_worker, &toggle) == 0,
          "pthread_create registry toggler failed");
    for (i = 0; i < NWORKERS; i++)
        CHECK(pthread_join(workers[i], NULL) == 0,
              "pthread_join dispatch worker %d failed", i);
    CHECK(pthread_join(toggler, NULL) == 0, "pthread_join toggler failed");
    pthread_barrier_destroy(&start);
    CHECK(atomic_load_explicit(&errors, memory_order_relaxed) == 0,
          "registry toggler reported %d errors",
          atomic_load_explicit(&errors, memory_order_relaxed));
    CHECK(atomic_load_explicit(&bad, memory_order_relaxed) == 0,
          "dispatch workers reported %d unexpected results",
          atomic_load_explicit(&bad, memory_order_relaxed));
    CHECK(atomic_load_explicit(&ok, memory_order_relaxed) > 0,
          "no successful callback dispatch observed during stress");
    CHECK(atomic_load_explicit(&g_stress_host_calls, memory_order_relaxed) >
              0,
          "host stress callback never executed");
    /* Leave the registry clean for case teardown. */
    (void)weft_unregister_hostfunc(w, (const void *)host_stress_cb,
                                   "host_stress_cb");
    case_end(w, h);
    if (rc != 0 || atomic_load_explicit(&bad, memory_order_relaxed) != 0 ||
        atomic_load_explicit(&errors, memory_order_relaxed) != 0)
        return 1;
    TEST_PASS(g_case_name);
    return 0;
}

static int case_threads(const char *guest)
{
    weft_ctx *w;
    void *h;
    guest_threads_fn guest_threads;
    guest_background_fn guest_background;
    int expected = 0;
    int r;
    int tid;
    int i;

    atomic_init(&g_thread_calls, 0);
    atomic_init(&g_bg_calls, 0);

    if (case_begin(guest, &w, &h) != 0) return 1;
    CHECK(reg_func(w, (const void *)host_thread_cb, "host_thread_cb",
                   "iFi") == WEFT_OK,
          "register_hostfunc(host_thread_cb, iFi) failed");
    CHECK(reg_func(w, (const void *)host_bg_cb, "host_bg_cb", "iFi") ==
              WEFT_OK,
          "register_hostfunc(host_bg_cb, iFi) failed");

    guest_threads =
        (guest_threads_fn)resolve_guest(w, h, "cb_threads", "iFpii");
    if (guest_threads == NULL) return 1;
    guest_background =
        (guest_background_fn)resolve_guest(w, h, "cb_background", "iFpi");
    if (guest_background == NULL) return 1;

    for (tid = 0; tid < 8; tid++) {
        for (i = 0; i < 1250; i++) {
            int x = tid * 100000 + i;
            expected += (x & 7) + 1;
        }
    }
    r = guest_threads(host_thread_cb, 8, 1250);
    CHECK_INT(r, expected);
    CHECK_INT(atomic_load(&g_thread_calls), 10000);

    r = guest_threads(NULL, 8, 10);
    CHECK_INT(r, -1);

    r = guest_background(host_bg_cb, 77);
    CHECK_INT(r, 1077);
    CHECK_INT(atomic_load(&g_bg_calls), 1);

    case_end(w, h);
    TEST_PASS(g_case_name);
    return 0;
}

static int case_struct(const char *guest)
{
    weft_ctx *w;
    void *h;
    guest_struct_fn guest_struct;
    struct Pair in;
    struct Pair out;

    g_pair_calls = 0;
    in.a = 5;
    in.b = 1.25;

    if (case_begin(guest, &w, &h) != 0) return 1;
    CHECK(reg_func(w, (const void *)host_pair, "host_pair",
                   "H{id}FH{id}") == WEFT_OK,
          "register_hostfunc(host_pair, H{id}FH{id}) failed");
    guest_struct =
        (guest_struct_fn)resolve_guest(w, h, "cb_struct", "H{id}FpH{id}");
    if (guest_struct == NULL) return 1;

    out = guest_struct(host_pair, in);
    CHECK_INT(out.a, 11);
    CHECK_NEAR(out.b, 1.75, 1e-12);
    CHECK_INT(g_pair_calls, 1);

    out = guest_struct(NULL, in);
    CHECK_INT(out.a, -1);
    CHECK_NEAR(out.b, -1.0, 1e-12);
    CHECK_INT(g_pair_calls, 1);

    case_end(w, h);
    TEST_PASS(g_case_name);
    return 0;
}

static int case_inout(const char *guest)
{
    weft_ctx *w;
    void *h;
    guest_inout_fn guest_inout;
    int v;
    int v2;

    g_inout_calls = 0;

    if (case_begin(guest, &w, &h) != 0) return 1;
    CHECK(reg_func(w, (const void *)host_inout, "host_inout", "iFp") ==
              WEFT_OK,
          "register_hostfunc(host_inout, iFp) failed");
    guest_inout =
        (guest_inout_fn)resolve_guest(w, h, "cb_inout", "vFpp");
    if (guest_inout == NULL) return 1;

    v = 20;
    guest_inout(host_inout, &v);
    CHECK_INT(v, 43);
    CHECK_INT(g_inout_calls, 1);

    v2 = 5;
    guest_inout(NULL, &v2);
    CHECK_INT(v2, 5);
    guest_inout(host_inout, NULL);
    CHECK_INT(g_inout_calls, 1);

    case_end(w, h);
    TEST_PASS(g_case_name);
    return 0;
}

static int host_other(int a, int b)
{
    return a + b;
}

static int case_registry(const char *guest)
{
    weft_ctx *w;
    void *h;
    int rc;

    if (case_begin(guest, &w, &h) != 0) return 1;

    rc = reg_func(w, (const void *)host_scalar, "host_scalar", "iFii");
    CHECK(rc == WEFT_OK, "first register returned %d", rc);

    rc = reg_func(w, (const void *)host_scalar, "host_scalar", "iFii");
    CHECK(rc == WEFT_OK, "duplicate same-signature register returned %d", rc);

    rc = reg_func(w, (const void *)host_scalar, "host_scalar", "iFiii");
    CHECK(rc == WEFT_ERR_CONFLICT,
          "same name different signature returned %d, expected %d",
          rc, WEFT_ERR_CONFLICT);

    rc = reg_func(w, (const void *)host_scalar, "host_scalar_alt", "iFiii");
    CHECK(rc == WEFT_ERR_CONFLICT,
          "same pointer different signature returned %d, expected %d",
          rc, WEFT_ERR_CONFLICT);

    rc = reg_func(w, NULL, "null_entry", "iFii");
    CHECK(rc < 0, "NULL entry registration returned %d", rc);

    rc = reg_func(w, (const void *)host_other, NULL, "iFii");
    CHECK(rc < 0, "NULL name registration returned %d", rc);

    rc = reg_func(w, (const void *)host_other, "", "iFii");
    CHECK(rc < 0, "empty name registration returned %d", rc);

    rc = reg_func(w, (const void *)host_other, "host_bad_sig", "not-a-sig");
    CHECK(rc < 0, "invalid signature registration returned %d", rc);

    rc = weft_unregister_hostfunc(w, (const void *)host_scalar,
                                  "host_scalar");
    CHECK(rc == WEFT_OK, "unregister returned %d", rc);

    rc = weft_unregister_hostfunc(w, (const void *)host_scalar,
                                  "host_scalar");
    CHECK(rc < 0, "second unregister returned %d", rc);

    rc = weft_unregister_hostfunc(w, NULL, NULL);
    CHECK(rc < 0, "unregister(NULL, NULL) returned %d", rc);

    case_end(w, h);
    TEST_PASS(g_case_name);
    return 0;
}

static int case_unregister(const char *guest)
{
    weft_ctx *w;
    void *h;
    guest_null_fn guest_null;
    int r;

    g_unreg_calls = 0;

    if (case_begin(guest, &w, &h) != 0) return 1;
    guest_null = (guest_null_fn)resolve_guest(w, h, "cb_null", "iFpi");
    if (guest_null == NULL) return 1;

    CHECK(reg_func(w, (const void *)host_unreg_cb, "host_unreg_cb",
                   "iFi") == WEFT_OK,
          "register_hostfunc(host_unreg_cb, iFi) failed");

    r = guest_null(host_unreg_cb, 41);
    CHECK_INT(r, 42);
    CHECK_INT(g_unreg_calls, 1);

    CHECK(weft_unregister_hostfunc(w, (const void *)host_unreg_cb,
                                   "host_unreg_cb") == WEFT_OK,
          "unregister_hostfunc(host_unreg_cb) failed");
    CHECK(weft_unregister_hostfunc(w, (const void *)host_unreg_cb,
                                   "host_unreg_cb") < 0,
          "second unregister_hostfunc(host_unreg_cb) should fail");
    /* Old bridge pointers are caller UB after unregister; do not call them.
     * Host call count must remain at the one pre-unregister invocation. */
    CHECK_INT(g_unreg_calls, 1);

    case_end(w, h);
    TEST_PASS(g_case_name);
    return 0;
}

static int case_vaargs(const char *guest)
{
    weft_ctx *w;
    void *h;
    guest_va_call_fn guest_va_call;
    guest_va_null_fn guest_va_null;
    guest_va_arg_fn guest_va_arg;
    int rc;
    int r;

    g_va_calls = 0;
    g_va_sig_calls = 0;
    g_null_va_calls = 0;
    g_null_va2_calls = 0;
    g_null_va_saw_null = 0;
    g_cb_arg_calls = 0;
    g_cb_arg_sig_calls = 0;
    g_cb_arg_ctx_ok = 0;

    if (case_begin(guest, &w, &h) != 0) return 1;

    CHECK(weft_register_hostfunc_with_callback != NULL,
          "libweft.so does not provide weft_register_hostfunc_with_callback");
    CHECK(weft_register_hostfunc_with_vaargs_policy != NULL,
          "libweft.so does not provide weft_register_hostfunc_with_vaargs_policy");
    CHECK(weft_register_hostfunc_with_callback_arg != NULL,
          "libweft.so does not provide weft_register_hostfunc_with_callback_arg");

    guest_va_call =
        (guest_va_call_fn)resolve_guest(w, h, "cb_va_call", "iFpiii");
    if (guest_va_call == NULL) return 1;
    guest_va_null =
        (guest_va_null_fn)resolve_guest(w, h, "cb_va_null", "iFpippp");
    if (guest_va_null == NULL) return 1;
    guest_va_arg =
        (guest_va_arg_fn)resolve_guest(w, h, "cb_va_arg", "iFpppppid");
    if (guest_va_arg == NULL) return 1;

    /* Runtime-signature callback path: fixed iFiiV + callback vFpp. */
    rc = weft_register_hostfunc_with_callback(
        w, (const void *)host_va_fixed, "host_va_fixed", "iFiiV",
        (const void *)host_get_args, "vFpp");
    CHECK(rc == WEFT_OK, "register_hostfunc_with_callback returned %d", rc);

    r = guest_va_call(host_va_fixed, 7, 9, 3);
    CHECK_INT(r, 793);
    CHECK_INT(g_va_calls, 1);
    CHECK_INT(g_va_sig_calls, 1);

    /* NULL-terminated policy, include_terminator = 1. */
    rc = weft_register_hostfunc_with_vaargs_policy(
        w, (const void *)host_va_null, "host_va_null", "iFiV",
        WEFT_VAARGS_NULL_TERMINATED, 'p', 1);
    CHECK(rc == WEFT_OK,
          "register_hostfunc_with_vaargs_policy(inc=1) returned %d", rc);

    r = guest_va_null(host_va_null, 10, "ab", "cde", NULL);
    CHECK_INT(r, 15);
    CHECK_INT(g_null_va_calls, 1);
    CHECK_INT(g_null_va_saw_null, 1);

    /* NULL-terminated policy, include_terminator = 0. */
    rc = weft_register_hostfunc_with_vaargs_policy(
        w, (const void *)host_va_null2, "host_va_null2", "iFiV",
        WEFT_VAARGS_NULL_TERMINATED, 'p', 0);
    CHECK(rc == WEFT_OK,
          "register_hostfunc_with_vaargs_policy(inc=0) returned %d", rc);

    r = guest_va_null(host_va_null2, 20, "x", "yz", NULL);
    CHECK_INT(r, 23);
    CHECK_INT(g_null_va2_calls, 1);

    /* Selected fixed-argument signature callback (va_list tail registration),
     * with a real guest call and return value check. */
    rc = weft_register_hostfunc_with_callback_arg(
        w, (const void *)host_cb_arg, "host_cb_arg", "iFppppA",
        (const void *)host_get_fmt_sig, "vFpp", 2);
    CHECK(rc == WEFT_OK,
          "register_hostfunc_with_callback_arg returned %d", rc);

    r = guest_va_arg(host_cb_arg, (void *)(uintptr_t)1,
                     (void *)(uintptr_t)2, "FMT", (void *)(uintptr_t)4, 7,
                     1.5);
    CHECK_INT(r, 230);
    CHECK_INT(g_cb_arg_calls, 1);
    CHECK_INT(g_cb_arg_sig_calls, 1);
    CHECK_INT(g_cb_arg_ctx_ok, 1);

    rc = weft_register_hostfunc_with_callback_arg(
        w, (const void *)host_cb_arg, "host_cb_arg", "iFppppA",
        (const void *)host_get_fmt_sig, "vFpp", 99);
    CHECK(rc < 0,
          "register_hostfunc_with_callback_arg(bad index) returned %d", rc);

    case_end(w, h);
    TEST_PASS(g_case_name);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Driver                                                              */
/* ------------------------------------------------------------------ */

typedef struct test_case {
    const char *name;
    int (*fn)(const char *guest);
} test_case;

static const test_case g_cases[] = {
    { "scalar", case_scalar },
    { "float", case_float },
    { "string", case_string },
    { "multi", case_multi },
    { "null_error", case_null_error },
    { "reenter", case_reenter },
    { "threads", case_threads },
    { "concurrent_registry", case_concurrent_registry },
    { "struct", case_struct },
    { "inout", case_inout },
    { "registry", case_registry },
    { "unregister", case_unregister },
    { "vaargs", case_vaargs }
};

static int case_timeout_ms(void)
{
    const char *v = getenv("WEFT_CASE_TIMEOUT");
    if (v != NULL && v[0] != '\0') {
        char *end = NULL;
        long sec = strtol(v, &end, 10);
        if (end != NULL && *end == '\0' && sec > 0)
            return (int)(sec * 1000);
    }
    return 10000;
}

static int wait_child_timeout(pid_t pid, int *status, int timeout_ms,
                              int *timed_out)
{
    int elapsed = 0;
    *timed_out = 0;
    for (;;) {
        pid_t r = waitpid(pid, status, WNOHANG);
        if (r == pid) {
            if (WIFSIGNALED(*status))
                (void)kill(-pid, SIGKILL);
            return 0;
        }
        if (r < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (elapsed >= timeout_ms) {
            *timed_out = 1;
            (void)kill(-pid, SIGKILL);
            (void)kill(pid, SIGKILL);
            while (waitpid(pid, status, 0) < 0 && errno == EINTR)
                ;
            return 0;
        }
        usleep(10000);
        elapsed += 10;
    }
}

static int run_case_forked(const test_case *tc, const char *guest)
{
    pid_t pid;
    int status = 0;

    fflush(stdout);
    pid = fork();
    if (pid < 0) {
        TEST_FAIL(g_case_name, "fork failed: %s", strerror(errno));
        return 1;
    }
    if (pid == 0) {
        (void)setpgid(0, 0);
        int rc = tc->fn(guest);
        fflush(stdout);
        _exit(rc == 0 ? 0 : 1);
    }
    (void)setpgid(pid, pid);

    {
        int timed_out = 0;
        int timeout_ms = case_timeout_ms();
        if (wait_child_timeout(pid, &status, timeout_ms, &timed_out) < 0) {
            TEST_FAIL(g_case_name, "waitpid failed: %s", strerror(errno));
            return 1;
        }
        if (timed_out) {
            TEST_FAIL(g_case_name, "child timed out after %dms", timeout_ms);
            return 1;
        }
    }
    if (WIFSIGNALED(status)) {
        TEST_FAIL(g_case_name, "child died with signal %d",
                  WTERMSIG(status));
        return 1;
    }
    if (!WIFEXITED(status)) {
        TEST_FAIL(g_case_name, "child did not exit normally (status=0x%x)",
                  status);
        return 1;
    }
    if (WEXITSTATUS(status) != 0) {
        if (WEXITSTATUS(status) != 1) {
            TEST_FAIL(g_case_name, "child exited with code %d",
                      WEXITSTATUS(status));
        }
        return 1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    const char *guest = getenv("WEFT_CALLBACKS_GUEST");
    int no_fork = 0;
    int failed = 0;
    size_t i;
    const char *env_nofork = getenv("WEFT_NO_FORK");

    if (env_nofork != NULL && env_nofork[0] != '\0' &&
        strcmp(env_nofork, "0") != 0) {
        no_fork = 1;
    }

    for (i = 1; i < (size_t)argc; i++) {
        if (strcmp(argv[i], "--no-fork") == 0) {
            no_fork = 1;
        } else if (strcmp(argv[i], "--guest") == 0 && (int)i + 1 < argc) {
            guest = argv[++i];
        } else if (strncmp(argv[i], "--guest=", 8) == 0) {
            guest = argv[i] + 8;
        } else if (argv[i][0] != '-') {
            guest = argv[i];
        } else {
            fprintf(stderr, "callbacks runner: unknown option %s\n", argv[i]);
            return 2;
        }
    }

    if (guest == NULL || guest[0] == '\0') {
        fprintf(stderr,
                "callbacks runner: missing guest .so (use --guest PATH)\n");
        return 2;
    }

    /* In --no-fork debug mode keep one context alive so the shared engine
     * core is not torn down/reinitialized between cases (box64 engine
     * reload-after-cleanup is outside the callback suite's scope). */
    if (no_fork) {
        weft_config hold_cfg;
        memset(&hold_cfg, 0, sizeof(hold_cfg));
        hold_cfg.struct_size = sizeof(hold_cfg);
        hold_cfg.abi_version = WEFT_ABI_VERSION;
        hold_cfg.dynarec = -1;
        hold_cfg.exit_policy = WEFT_EXIT_LINUX;
        if (weft_load != NULL)
            g_no_fork_hold = weft_load(&hold_cfg);
        if (g_no_fork_hold == NULL) {
            TEST_FAIL("callbacks", "no-fork keepalive weft_load failed: %s",
                      weft_dlerror(NULL) ? weft_dlerror(NULL)
                                         : "(no error)");
            return 1;
        }
    }

    for (i = 0; i < sizeof(g_cases) / sizeof(g_cases[0]); i++) {
        int rc;
        snprintf(g_case_label, sizeof(g_case_label), "callbacks.%s",
                 g_cases[i].name);
        g_case_name = g_case_label;
        if (no_fork) {
            rc = g_cases[i].fn(guest);
        } else {
            rc = run_case_forked(&g_cases[i], guest);
        }
        if (rc != 0) {
            failed++;
        }
    }

    if (g_no_fork_hold != NULL) {
        weft_unload(g_no_fork_hold);
        g_no_fork_hold = NULL;
    }
    if (failed != 0) {
        return 1;
    }
    return 0;
}
