/*
 * Host runner for the optional NBL-style compat layer (compat/nbl_compat/).
 * Exercises nbl_load / Nbl dispatch table -> libweft public API -> guest/host.
 */
#define _GNU_SOURCE 1
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "nbl_compat/nbl_compat.h"
#include "compat_runner.h"

static const char *g_guest_dir = NULL;

struct Pair {
    int32_t a;
    double b;
};

static char *guest_path(const char *name)
{
    static char bufs[4][1024];
    static int idx;
    char *b = bufs[idx++ & 3];
    snprintf(b, 1024, "%s/%s", g_guest_dir ? g_guest_dir : ".", name);
    return b;
}

static const char *last_err(void)
{
    const char *e = weft_nbl_compat_last_error();
    return e ? e : "(no error)";
}

/* ---- host symbols ---------------------------------------------------- */

static int g_host_symbol_calls;
static int host_symbol(int x)
{
    g_host_symbol_calls++;
    return x * 2 + 1;
}

static int g_host_data = 7;

/* ---- host variadics / callbacks -------------------------------------- */

static int g_va_calls;
static int g_va_sig_calls;
static intptr_t g_va_ctx_seen;

static void get_va_sig(void *ctx, char *out_sig)
{
    g_va_sig_calls++;
    g_va_ctx_seen = (intptr_t)ctx;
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

static int g_fmt_sig_calls;
static intptr_t g_fmt_ctx_seen;

static void get_fmt_sig(void *ctx, char *out_sig)
{
    g_fmt_sig_calls++;
    g_fmt_ctx_seen = (intptr_t)ctx;
    strcpy(out_sig, "iFii");
}

static int host_vfmt(const char *fmt, ...)
{
    va_list ap;
    int a, b;
    if (fmt == NULL || strcmp(fmt, "FMT") != 0)
        return -999;
    va_start(ap, fmt);
    a = va_arg(ap, int);
    b = va_arg(ap, int);
    va_end(ap);
    return a * 10 + b;
}

static int host_vafmt(const char *fmt, va_list ap)
{
    int a, b;
    if (fmt == NULL || strcmp(fmt, "FMT") != 0)
        return -999;
    a = va_arg(ap, int);
    b = va_arg(ap, int);
    return a * 10 + b;
}

static int g_pol_true_calls;
static int g_pol_true_saw_null;

static int host_va_null(int tag, ...)
{
    va_list ap;
    const char *s;
    int sum = tag;
    int count = 0;
    va_start(ap, tag);
    while ((s = va_arg(ap, const char *)) != NULL) {
        if (++count > 16)
            return -999;
        sum += (int)strlen(s);
    }
    va_end(ap);
    g_pol_true_calls++;
    g_pol_true_saw_null = 1;
    return sum;
}

static int g_pol_false_calls;
static int host_va_null2(int tag, ...)
{
    va_list ap;
    const char *s1, *s2;
    va_start(ap, tag);
    s1 = va_arg(ap, const char *);
    s2 = va_arg(ap, const char *);
    va_end(ap);
    g_pol_false_calls++;
    if (s1 == NULL || s2 == NULL)
        return -999;
    return tag + (int)strlen(s1) + (int)strlen(s2);
}

static int host_unused(int x)
{
    return x;
}

static int g_bad_host_calls;
static int host_va_bad(int a, int b, ...)
{
    g_bad_host_calls++;
    return a + b;
}

static int host_va_bad2(int a, int b, ...)
{
    g_bad_host_calls++;
    return a + b;
}

static void get_bad_sig_trailing_v(void *ctx, char *out_sig)
{
    (void)ctx;
    strcpy(out_sig, "iFiV");
}

static void get_bad_sig_bare(void *ctx, char *out_sig)
{
    (void)ctx;
    strcpy(out_sig, "ii");
}

static int register_required(Nbl *n)
{
    if (!n->register_hostfunc((const void *)&host_symbol, "shim_host_symbol",
                              "iFi"))
        return 0;
    if (!n->register_hostdata(&g_host_data, "shim_host_data"))
        return 0;
    return 1;
}

/* ---- cases ----------------------------------------------------------- */

static int case_basic_and_symbols(void)
{
    Nbl *n;
    void *h;
    const char *(*hello)(void);
    int (*add)(int, int);
    char *(*dup)(const char *);
    void (*free_str)(char *);
    long double (*ld_exact)(void);
    struct Pair (*make_pair)(int, double);
    double (*pair_sum)(struct Pair);
    int (*call_symbol)(int);
    int (*read_data)(void);
    void (*write_data)(int);
    void *raw;
    int (*mstub)(int, int);
    const char *err;
    char *s;
    struct Pair p;
    void *req_h;
    int (*req_call)(int);

    n = nbl_load(1, NULL, false);
    CHECK(n != NULL, "nbl_load failed: %s", last_err());
    g_host_symbol_calls = 0;
    g_host_data = 7;

    CHECK(register_required(n), "register host symbol/data failed: %s",
          last_err());
    h = n->dlopen(guest_path("guest_hostbridge.so"), RTLD_NOW);
    CHECK(h != NULL, "dlopen guest_hostbridge failed: %s", last_err());

    hello = (const char *(*)(void))n->dlsym_with_signature(h, "hb_hello",
                                                           "pFv");
    CHECK(hello != NULL && strcmp(hello(), "hello from x86_64 hostbridge") == 0,
          "hb_hello signature/call failed: %s", last_err());
    add = (int (*)(int, int))n->dlsym_with_signature(h, "hb_add", "iFii");
    CHECK(add != NULL && add(3, 4) == 7, "hb_add failed: %s", last_err());
    dup = (char *(*)(const char *))n->dlsym_with_signature(h, "hb_str_dup",
                                                           "pFp");
    free_str = (void (*)(char *))n->dlsym_with_signature(h, "hb_free_str",
                                                          "vFp");
    CHECK(dup != NULL && free_str != NULL, "string stubs failed: %s",
          last_err());
    s = dup("nbl-compat-string");
    CHECK(s != NULL && strcmp(s, "nbl-compat-string") == 0,
          "hb_str_dup content mismatch");
    free_str(s);

    ld_exact = (long double (*)(void))n->dlsym_with_signature(h,
                                                              "hb_ld_exact",
                                                              "DFv");
    CHECK(ld_exact != NULL, "hb_ld_exact stub failed: %s", last_err());
    {
        long double ld = ld_exact();
        CHECK(ld > 1.0L && (ld - 1.0L) == 0x1p-60L,
              "D precision lost: got %.36Lg", ld);
    }

    make_pair = (struct Pair (*)(int, double))n->dlsym_with_signature(
        h, "hb_make_pair", "H{id}Fid");
    pair_sum = (double (*)(struct Pair))n->dlsym_with_signature(
        h, "hb_pair_sum", "dFH{id}");
    CHECK(make_pair != NULL && pair_sum != NULL,
          "struct stubs failed: %s", last_err());
    p = make_pair(7, 2.5);
    CHECK(p.a == 7 && p.b == 2.5, "hb_make_pair got {%d,%g}", p.a, p.b);
    CHECK(pair_sum(p) == 9.5, "hb_pair_sum");

    call_symbol = (int (*)(int))n->dlsym_with_signature(h,
                                                        "hb_call_host_symbol",
                                                        "iFi");
    CHECK(call_symbol != NULL && call_symbol(5) == 11 && g_host_symbol_calls == 1,
          "hostfunc-by-name failed: r/calls=%d/%d err=%s", call_symbol ? call_symbol(5) : -1,
          g_host_symbol_calls, last_err());
    g_host_symbol_calls = 1;
    read_data = (int (*)(void))n->dlsym_with_signature(h, "hb_read_host_data",
                                                       "iFv");
    write_data = (void (*)(int))n->dlsym_with_signature(
        h, "hb_write_host_data", "vFi");
    CHECK(read_data != NULL && write_data != NULL &&
              read_data() == 7,
          "hostdata read failed: %s", last_err());
    write_data(123);
    CHECK(g_host_data == 123 && read_data() == 123, "hostdata write failed");

    raw = n->dlsym(h, "hb_add");
    CHECK(raw != NULL, "raw dlsym hb_add failed: %s", last_err());
    mstub = (int (*)(int, int))n->method_stub("iFii", raw);
    CHECK(mstub != NULL && mstub(5, 6) == 11, "method_stub failed: %s",
          last_err());

    CHECK(n->dlsym_with_signature(h, "hb_missing", "iFv") == NULL,
          "missing symbol unexpectedly resolved");
    err = n->dlerror();
    CHECK(err != NULL && strstr(err, "hb_missing") != NULL,
          "missing symbol error text: '%s'", err ? err : "(null)");
    CHECK(n->dlsym_with_signature(h, "hb_add", "not_a_sig") == NULL,
          "invalid signature unexpectedly succeeded");
    err = n->dlerror();
    CHECK(err != NULL, "invalid signature did not set dlerror");
    CHECK(n->dlsym_with_signature(h, "hb_add", "iFiiV") == NULL,
          "host->guest variadic stub unexpectedly succeeded");
    err = n->dlerror();
    CHECK(err != NULL, "variadic stub rejection did not set dlerror");

    CHECK(n->unregister_hostfunc((const void *)&host_symbol,
                                 "shim_host_symbol"),
          "unregister host_symbol failed: %s", last_err());
    /* Old bridge pointers are caller UB after unregister and are not called. */
    CHECK(g_host_symbol_calls == 1,
          "unregister unexpectedly invoked host_symbol: calls=%d",
          g_host_symbol_calls);
    CHECK(!n->unregister_hostfunc((const void *)&host_symbol,
                                  "shim_host_symbol"),
          "second unregister should fail");
    err = n->dlerror();
    CHECK(err != NULL, "second unregister did not set dlerror");

    CHECK(n->dlopen(guest_path("guest_req_hostsym.so"), RTLD_NOW) == NULL,
          "guest requiring unregistered symbol loaded unexpectedly");
    err = n->dlerror();
    CHECK(err != NULL && strstr(err, "shim_host_symbol") != NULL,
          "missing hostfunc error text: '%s'", err ? err : "(null)");

    /* Re-registering restores name resolution for newly loaded guests. */
    CHECK(n->register_hostfunc((const void *)&host_symbol, "shim_host_symbol",
                               "iFi"),
          "re-register host_symbol failed: %s", last_err());
    req_h = n->dlopen(guest_path("guest_req_hostsym.so"), RTLD_NOW);
    CHECK(req_h != NULL, "guest requiring re-registered symbol failed: %s",
          last_err());
    req_call = (int (*)(int))n->dlsym_with_signature(req_h, "req_call",
                                                     "iFi");
    CHECK(req_call != NULL && req_call(4) == 9 && g_host_symbol_calls == 2,
          "re-registered hostfunc call failed: r/calls=%d/%d err=%s",
          req_call ? req_call(4) : -1, g_host_symbol_calls, last_err());
    CHECK(n->dlclose(req_h) == 0, "dlclose req_h failed: %s", last_err());
    (void)call_symbol;

    CHECK(n->dlclose(h) == 0, "dlclose failed: %s", last_err());
    nbl_unload(n);
    return 0;
}

static int case_vaargs_callbacks(void)
{
    Nbl *n;
    void *h;
    int (*call_va_fixed)(int (*)(int, int, ...), int, int, int);
    int (*call_va_fmt)(int (*)(const char *, ...), const char *, int, int);
    int (*call_va_ap)(int (*)(const char *, va_list), const char *, int, int);
    int (*call_va_null)(int (*)(int, ...), int, const char *, const char *,
                        const char *);
    const char *err;

    n = nbl_load(1, NULL, false);
    CHECK(n != NULL, "nbl_load failed: %s", last_err());
    CHECK(register_required(n), "register host symbol/data failed: %s",
          last_err());
    h = n->dlopen(guest_path("guest_hostbridge.so"), RTLD_NOW);
    CHECK(h != NULL, "dlopen guest_hostbridge failed: %s", last_err());

    call_va_fixed = (int (*)(int (*)(int, int, ...), int, int, int))
        n->dlsym_with_signature(h, "hb_call_va_fixed", "iFpiii");
    call_va_fmt = (int (*)(int (*)(const char *, ...), const char *, int, int))
        n->dlsym_with_signature(h, "hb_call_va_fmt", "iFppii");
    call_va_ap = (int (*)(int (*)(const char *, va_list), const char *, int,
                          int))
        n->dlsym_with_signature(h, "hb_call_va_ap", "iFppii");
    call_va_null =
        (int (*)(int (*)(int, ...), int, const char *, const char *,
                 const char *))
            n->dlsym_with_signature(h, "hb_call_va_null", "iFpippp");
    CHECK(call_va_fixed && call_va_fmt && call_va_ap && call_va_null,
          "variadic guest stubs failed: %s", last_err());

    /* c_signature is restricted to vFpp; invalid forms fail gracefully. */
    CHECK(!n->register_hostfunc_with_callback(
              (const void *)&host_va_fixed, "host_va_fixed_bad1", "iFiiV",
              (const void *)&get_va_sig, "vFp"),
          "c_signature vFp unexpectedly accepted");
    err = n->dlerror();
    CHECK(err != NULL, "bad c_signature did not set dlerror");
    CHECK(!n->register_hostfunc_with_callback(
              (const void *)&host_va_fixed, "host_va_fixed_bad2", "iFiiV",
              (const void *)&get_va_sig, "vFppp"),
          "c_signature vFppp unexpectedly accepted");
    (void)n->dlerror();

    g_va_calls = 0;
    g_va_sig_calls = 0;
    g_va_ctx_seen = 0;
    CHECK(n->register_hostfunc_with_callback(
              (const void *)&host_va_fixed, "host_va_fixed", "iFiiV",
              (const void *)&get_va_sig, "vFpp"),
          "register_hostfunc_with_callback failed: %s", last_err());
    CHECK(call_va_fixed(host_va_fixed, 7, 9, 3) == 793 && g_va_calls == 1 &&
              g_va_sig_calls == 1 && g_va_ctx_seen == 9,
          "with_callback result/ctx wrong: calls=%d sigcalls=%d ctx=%ld",
          g_va_calls, g_va_sig_calls, (long)g_va_ctx_seen);

    /* with_callback_arg selected fixed argument index 0 (format ptr). */
    g_fmt_sig_calls = 0;
    g_fmt_ctx_seen = 0;
    CHECK(n->register_hostfunc_with_callback_arg(
              (const void *)&host_vfmt, "host_vfmt", "iFpV",
              (const void *)&get_fmt_sig, "vFpp", 0),
          "register_hostfunc_with_callback_arg(V) failed: %s", last_err());
    CHECK(call_va_fmt(host_vfmt, "FMT", 4, 5) == 45 &&
              g_fmt_sig_calls == 1 && g_fmt_ctx_seen != 0,
          "with_callback_arg(V) call failed: sigcalls=%d ctx=%ld",
          g_fmt_sig_calls, (long)g_fmt_ctx_seen);

    /* with_callback_arg with trailing A (guest va_list -> host va_list). */
    g_fmt_sig_calls = 0;
    g_fmt_ctx_seen = 0;
    CHECK(n->register_hostfunc_with_callback_arg(
              (const void *)&host_vafmt, "host_vafmt", "iFpA",
              (const void *)&get_fmt_sig, "vFpp", 0),
          "register_hostfunc_with_callback_arg(A) failed: %s", last_err());
    CHECK(call_va_ap(host_vafmt, "FMT", 4, 5) == 45 &&
              g_fmt_sig_calls == 1 && g_fmt_ctx_seen != 0,
          "with_callback_arg(A) call failed: sigcalls=%d ctx=%ld",
          g_fmt_sig_calls, (long)g_fmt_ctx_seen);
    CHECK(!n->register_hostfunc_with_callback_arg(
              (const void *)&host_vafmt, "host_vafmt_bad", "iFpA",
              (const void *)&get_fmt_sig, "vFpp", 99),
          "out-of-range callback_arg_index unexpectedly accepted");
    (void)n->dlerror();

    /* NULL-terminated policy, include_terminator = true. */
    g_pol_true_calls = 0;
    g_pol_true_saw_null = 0;
    CHECK(n->register_hostfunc_with_vaargs_policy(
              (const void *)&host_va_null, "host_va_null", "iFiV",
              NBL_VAARGS_NULL_TERMINATED, 'p', true),
          "register policy(inc=1) failed: %s", last_err());
    CHECK(call_va_null(host_va_null, 10, "ab", "cde", NULL) == 15 &&
              g_pol_true_calls == 1 && g_pol_true_saw_null == 1,
          "policy(inc=1) call failed: calls=%d saw=%d", g_pol_true_calls,
          g_pol_true_saw_null);

    /* NULL-terminated policy, include_terminator = false. */
    g_pol_false_calls = 0;
    CHECK(n->register_hostfunc_with_vaargs_policy(
              (const void *)&host_va_null2, "host_va_null2", "iFiV",
              NBL_VAARGS_NULL_TERMINATED, 'p', false),
          "register policy(inc=0) failed: %s", last_err());
    CHECK(call_va_null(host_va_null2, 20, "x", "yz", NULL) == 23 &&
              g_pol_false_calls == 1,
          "policy(inc=0) call failed: calls=%d", g_pol_false_calls);

    CHECK(!n->register_hostfunc_with_vaargs_policy(
              (const void *)&host_unused, "host_va_bad", "iFiV",
              NBL_VAARGS_NULL_TERMINATED, 'i', true),
          "NULL_TERMINATED with type 'i' unexpectedly accepted");
    err = n->dlerror();
    CHECK(err != NULL, "bad policy type did not set dlerror");
    CHECK(!n->register_hostfunc_with_vaargs_policy(
              (const void *)&host_unused, "host_va_bad2", "iFiV",
              (NblVaargsPolicy)99, 'p', true),
          "unknown policy enum unexpectedly accepted");
    (void)n->dlerror();

    CHECK(n->dlclose(h) == 0, "dlclose failed");
    nbl_unload(n);
    return 0;
}

static int case_errors_no_abort(void)
{
    Nbl *n;
    void *h;

    n = nbl_load(1, NULL, false);
    CHECK(n != NULL, "nbl_load failed: %s", last_err());
    CHECK(n->dlsym_with_signature(NULL, "x", "iFii") == NULL,
          "NULL dlsym handle unexpectedly succeeded");
    CHECK(n->dlopen(guest_path("does_not_exist.so"), RTLD_NOW) == NULL,
          "missing guest library unexpectedly loaded");
    CHECK(n->dlerror() != NULL, "missing library did not set dlerror");
    CHECK(!n->register_hostfunc(NULL, "x", "iFi"),
          "NULL hostfunc entry unexpectedly accepted");
    CHECK(n->dlerror() != NULL, "NULL hostfunc did not set dlerror");
    CHECK(!n->register_hostfunc((const void *)&host_symbol, "", "iFi"),
          "empty hostfunc name unexpectedly accepted");
    (void)n->dlerror();
    CHECK(!n->register_hostfunc((const void *)&host_symbol, "bad_sig", "nope"),
          "invalid hostfunc signature unexpectedly accepted");
    (void)n->dlerror();
    CHECK(!n->register_hostfunc_with_callback(
              (const void *)&host_symbol, "cb_bad", "iFii",
              (const void *)&get_va_sig, "vFpp"),
          "non-variadic fixed signature unexpectedly accepted");
    (void)n->dlerror();
    CHECK(!n->register_hostdata(NULL, "data_bad"),
          "NULL hostdata addr unexpectedly accepted");
    (void)n->dlerror();
    CHECK(!n->register_hostdata(&g_host_data, ""),
          "empty hostdata name unexpectedly accepted");
    (void)n->dlerror();
    CHECK(n->method_stub("nope", (const void *)&host_symbol) == NULL,
          "invalid method_stub signature unexpectedly succeeded");
    (void)n->dlerror();

    /* Repeated load/unload and dlopen/dlclose cycles. */
    h = n->dlopen(guest_path("guest_hostbridge.so"), RTLD_NOW);
    CHECK(h == NULL, "guest with unresolved host symbols loaded unexpectedly");
    (void)n->dlerror();
    nbl_unload(n);
    n = nbl_load(1, NULL, false);
    CHECK(n != NULL, "second nbl_load failed: %s", last_err());
    CHECK(register_required(n), "register required failed: %s", last_err());
    h = n->dlopen(guest_path("guest_hostbridge.so"), RTLD_NOW);
    CHECK(h != NULL, "reload dlopen failed: %s", last_err());
    CHECK(n->dlclose(h) == 0, "reload dlclose failed");
    h = n->dlopen(guest_path("guest_hostbridge.so"), RTLD_NOW);
    CHECK(h != NULL, "second dlopen failed: %s", last_err());
    {
        int (*add)(int, int) = (int (*)(int, int))n->dlsym_with_signature(
            h, "hb_add", "iFii");
        CHECK(add != NULL && add(8, 9) == 17, "reload add failed: %s",
              last_err());
    }
    CHECK(n->dlclose(h) == 0, "second dlclose failed");
    nbl_unload(n);
    return 0;
}

static int case_bad_runtime_signature(void)
{
    Nbl *n;
    void *h;
    int (*call_va_fixed)(int (*)(int, int, ...), int, int, int);
    int r;

    n = nbl_load(1, NULL, false);
    CHECK(n != NULL, "nbl_load failed: %s", last_err());
    CHECK(register_required(n), "register host symbol/data failed: %s",
          last_err());
    h = n->dlopen(guest_path("guest_hostbridge.so"), RTLD_NOW);
    CHECK(h != NULL, "dlopen guest_hostbridge failed: %s", last_err());
    call_va_fixed = (int (*)(int (*)(int, int, ...), int, int, int))
        n->dlsym_with_signature(h, "hb_call_va_fixed", "iFpiii");
    CHECK(call_va_fixed != NULL, "hb_call_va_fixed stub failed: %s",
          last_err());

    /* Runtime signature must be a complete <ret>F<args> signature with no
     * trailing V; bad callback output fails safely (no abort/host call). */
    g_bad_host_calls = 0;
    CHECK(n->register_hostfunc_with_callback(
              (const void *)&host_va_bad, "host_va_bad_trailing_v", "iFiiV",
              (const void *)&get_bad_sig_trailing_v, "vFpp"),
          "register bad-signature hostfunc failed: %s", last_err());
    r = call_va_fixed(host_va_bad, 1, 2, 3);
    CHECK(g_bad_host_calls == 0,
          "host called despite trailing-V runtime signature (r=%d)", r);
    CHECK(n->register_hostfunc_with_callback(
              (const void *)&host_va_bad2, "host_va_bad_bare", "iFiiV",
              (const void *)&get_bad_sig_bare, "vFpp"),
          "register bare-signature hostfunc failed: %s", last_err());
    r = call_va_fixed(host_va_bad2, 1, 2, 3);
    CHECK(g_bad_host_calls == 0,
          "host called despite argument-only runtime signature (r=%d)", r);
    (void)r;
    CHECK(n->dlclose(h) == 0, "dlclose failed");
    nbl_unload(n);
    return 0;
}

static int case_repeat_load_unload(void)
{
    int i;
    for (i = 0; i < 3; ++i) {
        Nbl *n = nbl_load(1, NULL, false);
        void *h;
        int (*add)(int, int);
        CHECK(n != NULL, "loop %d nbl_load failed: %s", i, last_err());
        CHECK(register_required(n), "loop %d register failed: %s", i,
              last_err());
        h = n->dlopen(guest_path("guest_hostbridge.so"), RTLD_NOW);
        CHECK(h != NULL, "loop %d dlopen failed: %s", i, last_err());
        add = (int (*)(int, int))n->dlsym_with_signature(h, "hb_add", "iFii");
        CHECK(add != NULL && add(i, 10) == i + 10,
              "loop %d add failed: %s", i, last_err());
        CHECK(n->dlclose(h) == 0, "loop %d dlclose failed", i);
        nbl_unload(n);
    }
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
        else if (strcmp(argv[i], "--guest-dir") == 0 && i + 1 < argc)
            g_guest_dir = argv[++i];
    }
    if (g_guest_dir == NULL)
        g_guest_dir = getenv("WEFT_COMPAT_GUEST_DIR");

    fails += compat_run_case("compat.basic_and_symbols",
                             case_basic_and_symbols, no_fork);
    fails += compat_run_case("compat.vaargs_callbacks", case_vaargs_callbacks,
                             no_fork);
    fails += compat_run_case("compat.bad_runtime_signature",
                             case_bad_runtime_signature, no_fork);
    fails += compat_run_case("compat.errors_no_abort", case_errors_no_abort,
                             no_fork);
    fails += compat_run_case("compat.repeat_load_unload",
                             case_repeat_load_unload, no_fork);
    return fails == 0 ? 0 : 1;
}
