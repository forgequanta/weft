/* Unit tests for variadic hostfunc semantics (task 4.4, TDD).
 *
 * Covers:
 *  - register_hostfunc_with_callback runtime signature callbacks (ctx =
 *    last fixed arg, complete NBL signature, stack overflow, default
 *    promotion, bad runtime signature errors)
 *  - register_hostfunc_with_callback_arg including trailing va_list ('A')
 *    guest x86_64 va_list decoding -> host-native va_list call
 *  - register_hostfunc_with_vaargs_policy NULL_TERMINATED scanning across
 *    GPR/stack overflow with include_terminator 0/1, error paths
 *  - integration with the 4.2 dispatcher entry points (token dispatch,
 *    return value writeback, unregister safety, reentrancy/concurrency)
 */
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bridge/vaargs.h"
#include "bridge/weft_bridge.h"
#include "abi/classify.h"
#include "abi/vaargs.h"
#include "abi/weft_abi.h"
#include "registry/weft_registry.h"
#include "sig/weft_sig.h"
#include "stub/weft_stub.h"

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond)                                                        \
    do {                                                                   \
        if (cond) {                                                        \
            g_pass++;                                                      \
        } else {                                                           \
            g_fail++;                                                      \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__,        \
                    #cond);                                                \
        }                                                                  \
    } while (0)

#define CHECK_RC(expr, expected)                                           \
    do {                                                                   \
        int _rc = (expr);                                                  \
        if (_rc == (expected)) {                                           \
            g_pass++;                                                      \
        } else {                                                           \
            g_fail++;                                                      \
            fprintf(stderr, "FAIL %s:%d: %s = %d, expected %d\n",          \
                    __FILE__, __LINE__, #expr, _rc, (expected));           \
        }                                                                  \
    } while (0)

/* ---- values / frame construction ---- */

static int parse_ok(const char *sig, weft_sig_parsed **out)
{
    char err[256];
    int rc;
    err[0] = '\0';
    *out = NULL;
    rc = weft_sig_parse(sig, out, err, sizeof(err));
    if (rc != WEFT_OK) {
        g_fail++;
        fprintf(stderr, "FAIL parse_ok(\"%s\") rc=%d err=\"%s\"\n", sig, rc,
                err);
    }
    return rc;
}

static weft_abi_value val_int(uint64_t v)
{
    weft_abi_value x;
    memset(&x, 0, sizeof(x));
    x.kind = WEFT_ABI_VALUE_INT;
    x.u64 = v;
    return x;
}

static weft_abi_value val_ptr(const void *p)
{
    return val_int((uint64_t)(uintptr_t)p);
}

static weft_abi_value val_f32(float f)
{
    uint32_t u;
    weft_abi_value x;
    memcpy(&u, &f, sizeof(u));
    memset(&x, 0, sizeof(x));
    x.kind = WEFT_ABI_VALUE_F32;
    x.u64 = u;
    return x;
}

static weft_abi_value val_f64(double d)
{
    uint64_t u;
    weft_abi_value x;
    memcpy(&u, &d, sizeof(u));
    memset(&x, 0, sizeof(x));
    x.kind = WEFT_ABI_VALUE_F64;
    x.u64 = u;
    return x;
}

static weft_sig_type mk_type(weft_sig_kind kind)
{
    weft_sig_type t;
    memset(&t, 0, sizeof(t));
    t.kind = kind;
    t.array_count = 1;
    return t;
}

typedef struct test_call {
    unsigned char stack_mem[8192] __attribute__((aligned(16)));
    weft_x64_call_frame packed;
    weft_bridge_frame frame;
} test_call;

static void bridge_from_packed(test_call *tc)
{
    int i;
    memset(&tc->frame, 0, sizeof(tc->frame));
    tc->frame.regs.rdi = tc->packed.iregs[0];
    tc->frame.regs.rsi = tc->packed.iregs[1];
    tc->frame.regs.rdx = tc->packed.iregs[2];
    tc->frame.regs.rcx = tc->packed.iregs[3];
    tc->frame.regs.r8 = tc->packed.iregs[4];
    tc->frame.regs.r9 = tc->packed.iregs[5];
    for (i = 0; i < 8; i++) {
        tc->frame.regs.xmm[i][0] = tc->packed.xmm[i][0];
        tc->frame.regs.xmm[i][1] = tc->packed.xmm[i][1];
    }
    /* SysV entry: first stack argument is at [rsp+8]. */
    tc->frame.regs.rsp = (uint64_t)(uintptr_t)(tc->stack_mem + 8);
}

static int build_va_call(test_call *tc, const char *fixed_sig_str,
                         const weft_abi_value *fixed_args,
                         const weft_sig_type *var_types,
                         const weft_abi_value *var_args, size_t var_count,
                         void *sret, size_t sret_size)
{
    weft_sig_parsed *fixed = NULL;
    char err[256];
    int rc;

    err[0] = '\0';
    rc = weft_sig_parse(fixed_sig_str, &fixed, err, sizeof(err));
    if (rc != WEFT_OK) {
        fprintf(stderr, "parse \"%s\" failed: %s\n", fixed_sig_str, err);
        return rc;
    }
    memset(tc, 0, sizeof(*tc));
    tc->packed.stack = tc->stack_mem + 16;
    tc->packed.stack_size = sizeof(tc->stack_mem) - 16;
    rc = weft_va_build_call_frame(fixed, fixed_args, var_types, var_args,
                                  var_count, sret, sret_size, &tc->packed,
                                  err, sizeof(err));
    weft_sig_free(fixed);
    if (rc != WEFT_OK) {
        fprintf(stderr, "va_build_call_frame \"%s\" failed: %s\n",
                fixed_sig_str, err);
        return rc;
    }
    bridge_from_packed(tc);
    return WEFT_OK;
}

static int dispatch_call(weft_registry *reg, uint32_t token, test_call *tc,
                         weft_bridge_frame *out, char *errbuf, size_t errlen)
{
    memset(out, 0, sizeof(*out));
    return weft_bridge_vaargs_dispatch_frame(reg, token, &tc->frame, out,
                                             errbuf, errlen);
}

static int32_t out_rax_i32(const weft_bridge_frame *out)
{
    return (int32_t)(uint32_t)out->regs.rax;
}

/* ---- host functions / callbacks ---- */

static int g_host_va3_calls;
static int g_host_fixed8_calls;
static int g_host_ovf6_calls;
static int g_host_double8_calls;
static int g_host_float_calls;
static int g_host_fmt_calls;
static int g_host_tagged_calls;
static int g_pol1_calls;
static int g_pol0_calls;
static int g_pol_overflow_calls;
static int g_host_unused_calls;

static int host_unused(void)
{
    g_host_unused_calls++;
    return -1;
}

static int host_va3(int f1, int f2, int v1, int v2, int v3)
{
    g_host_va3_calls++;
    return f1 + f2 * 10 + v1 * 100 + v2 * 1000 + v3 * 10000;
}

static int host_va_fixed8(int f1, int f2, int f3, int f4, int f5, int f6,
                          int f7, int f8, int v1, int v2)
{
    g_host_fixed8_calls++;
    return f1 * 1 + f2 * 2 + f3 * 3 + f4 * 4 + f5 * 5 + f6 * 6 + f7 * 7 +
           f8 * 8 + v1 * 9 + v2 * 10;
}

static int host_va_ovf6(int f1, int f2, int f3, int f4, int f5, int f6,
                        int v1, int v2, int v3, int v4, int v5, int v6,
                        int v7, int v8)
{
    g_host_ovf6_calls++;
    return f1 * 1 + f2 * 2 + f3 * 3 + f4 * 4 + f5 * 5 + f6 * 6 + v1 * 7 +
           v2 * 8 + v3 * 9 + v4 * 10 + v5 * 11 + v6 * 12 + v7 * 13 +
           v8 * 14;
}

static int host_va_double8(double d1, double d2, double d3, double d4,
                           double d5, double d6, double d7, double d8, ...)
{
    va_list ap;
    double v1, v2;
    g_host_double8_calls++;
    va_start(ap, d8);
    v1 = va_arg(ap, double);
    v2 = va_arg(ap, double);
    va_end(ap);
    return (int)(d1 + d2 + d3 + d4 + d5 + d6 + d7 + d8 + v1 + v2);
}

static int host_va_float(int tag, ...)
{
    va_list ap;
    double d;
    g_host_float_calls++;
    va_start(ap, tag);
    d = va_arg(ap, double);
    va_end(ap);
    return tag + (int)(d * 100.0);
}

static int host_va_fmt(void *p0, void *p1, const char *fmt, void *p3,
                       va_list ap)
{
    int a = va_arg(ap, int);
    double d = va_arg(ap, double);
    g_host_fmt_calls++;
    if (fmt == NULL)
        return -1;
    return (int)(uintptr_t)p0 + (int)(uintptr_t)p1 + (int)strlen(fmt) +
           (int)(uintptr_t)p3 + a * 10 + (int)(d * 100.0);
}

static int host_va_tagged(const char *tag, va_list ap)
{
    int a = va_arg(ap, int);
    int b = va_arg(ap, int);
    g_host_tagged_calls++;
    if (tag == NULL)
        return -1;
    return (int)strlen(tag) * 100 + a * 10 + b;
}

static int host_policy_inc1(int tag, ...)
{
    va_list ap;
    const char *s;
    int sum = tag;
    int count = 0;
    int saw_null = 0;
    g_pol1_calls++;
    va_start(ap, tag);
    while ((s = va_arg(ap, const char *)) != NULL) {
        sum += (int)strlen(s);
        count++;
    }
    saw_null = 1;
    va_end(ap);
    return sum * 100 + count * 10 + saw_null;
}

static int host_policy_inc0(int tag, ...)
{
    va_list ap;
    const char *s1;
    const char *s2;
    g_pol0_calls++;
    va_start(ap, tag);
    s1 = va_arg(ap, const char *);
    s2 = va_arg(ap, const char *);
    va_end(ap);
    if (s1 == NULL || s2 == NULL)
        return -999;
    return tag * 100 + (int)strlen(s1) * 10 + (int)strlen(s2);
}

static int host_policy_overflow(int t1, int t2, ...)
{
    va_list ap;
    const char *s;
    int count = 0;
    int sum = 0;
    g_pol_overflow_calls++;
    va_start(ap, t2);
    while ((s = va_arg(ap, const char *)) != NULL) {
        sum += (int)strlen(s);
        count++;
    }
    va_end(ap);
    return t1 * 1000 + t2 * 100 + sum * 10 + count;
}

static int g_sig_calls;
static int g_expect_ctx;
static int g_cb_fmt_ok;
static atomic_int g_cb_thread_calls;

static void cb_rt3(void *ctx, char *out_sig)
{
    g_sig_calls++;
    if ((int)(intptr_t)ctx == g_expect_ctx)
        strcpy(out_sig, "iFiii");
    else
        out_sig[0] = '\0';
}

static void cb_rt_fixed8(void *ctx, char *out_sig)
{
    g_sig_calls++;
    if ((int)(intptr_t)ctx == 8)
        strcpy(out_sig, "iFii");
    else
        out_sig[0] = '\0';
}

static void cb_rt_ovf6(void *ctx, char *out_sig)
{
    g_sig_calls++;
    if ((int)(intptr_t)ctx == 6)
        strcpy(out_sig, "iFiiiiiiii");
    else
        out_sig[0] = '\0';
}

static void cb_rt_double8(void *ctx, char *out_sig)
{
    (void)ctx;
    g_sig_calls++;
    strcpy(out_sig, "iFdd");
}

static void cb_rt_float(void *ctx, char *out_sig)
{
    g_sig_calls++;
    if ((int)(intptr_t)ctx == 5)
        strcpy(out_sig, "iFf");
    else
        out_sig[0] = '\0';
}

static void cb_fmt(void *ctx, char *out_sig)
{
    g_sig_calls++;
    if (ctx != NULL && strcmp((const char *)ctx, "FMT") == 0) {
        g_cb_fmt_ok = 1;
        strcpy(out_sig, "iFid");
    } else {
        out_sig[0] = '\0';
    }
}

static void cb_tag(void *ctx, char *out_sig)
{
    g_sig_calls++;
    if (ctx != NULL && strcmp((const char *)ctx, "TAG") == 0) {
        g_cb_fmt_ok = 1;
        strcpy(out_sig, "iFii");
    } else {
        out_sig[0] = '\0';
    }
}

static void cb_bad_empty(void *ctx, char *out_sig)
{
    (void)ctx;
    g_sig_calls++;
    out_sig[0] = '\0';
}

static void cb_bad_text(void *ctx, char *out_sig)
{
    (void)ctx;
    g_sig_calls++;
    strcpy(out_sig, "not_a_signature");
}

static void cb_bad_v(void *ctx, char *out_sig)
{
    (void)ctx;
    g_sig_calls++;
    strcpy(out_sig, "iFiiV");
}

static void cb_thread(void *ctx, char *out_sig)
{
    (void)ctx;
    atomic_fetch_add(&g_cb_thread_calls, 1);
    strcpy(out_sig, "iFiii");
}

/* ---- 1. with_callback runtime signature semantics ---- */

static void test_with_callback(void)
{
    weft_registry *reg = NULL;
    const weft_reg_entry *ent = NULL;
    test_call tc;
    weft_bridge_frame out;
    char err[256];
    uint32_t token;
    weft_abi_value fargs[8];
    weft_sig_type vtypes[8];
    weft_abi_value vvals[8];
    int i;

    CHECK_RC(weft_registry_create(&reg), WEFT_OK);
    if (reg == NULL)
        return;

    /* Fixed iFiiV (1,2) + runtime iFiii (3,4,5), ctx = last fixed arg 2. */
    CHECK_RC(weft_hostfunc_register_with_callback(
                 reg, (const void *)&host_va3, "va3", "iFiiV",
                 (const void *)&cb_rt3, "vFpp", &ent),
             WEFT_OK);
    CHECK(ent != NULL && ent->callback_mode == WEFT_REG_CALLBACK_SIGNATURE);
    token = atomic_load(&ent->token);
    g_expect_ctx = 2;
    g_sig_calls = 0;
    g_host_va3_calls = 0;
    fargs[0] = val_int(1);
    fargs[1] = val_int(2);
    vtypes[0] = mk_type(WEFT_SIG_I32);
    vtypes[1] = mk_type(WEFT_SIG_I32);
    vtypes[2] = mk_type(WEFT_SIG_I32);
    vvals[0] = val_int(3);
    vvals[1] = val_int(4);
    vvals[2] = val_int(5);
    CHECK_RC(build_va_call(&tc, "iFiiV", fargs, vtypes, vvals, 3, NULL, 0),
             WEFT_OK);
    err[0] = '\0';
    CHECK_RC(dispatch_call(reg, token, &tc, &out, err, sizeof(err)), WEFT_OK);
    CHECK(out_rax_i32(&out) == 54321);
    CHECK(g_sig_calls == 1);
    CHECK(g_host_va3_calls == 1);

    /* Also works through the 4.2 dispatcher entry point for V-tail
     * callback metadata (regression/integration check). */
    {
        weft_bridge_frame out4;
        memset(&out4, 0, sizeof(out4));
        CHECK_RC(weft_bridge_dispatch_frame(reg, token, &tc.frame, &out4, err,
                                            sizeof(err)),
                 WEFT_OK);
        CHECK(out_rax_i32(&out4) == 54321);
        CHECK(g_sig_calls == 2);
        memset(&out4, 0, sizeof(out4));
        CHECK_RC(weft_hostfunc_dispatch(reg, token, &tc.frame, &out4, err,
                                        sizeof(err)),
                 WEFT_OK);
        CHECK(out_rax_i32(&out4) == 54321);
        CHECK(g_sig_calls == 3);
    }

    /* Guest frame built differently: fixed 8 ints (6 GPR + 2 stack) and
     * runtime 2 ints also on stack. ctx = last fixed arg 8. */
    CHECK_RC(weft_hostfunc_register_with_callback(
                 reg, (const void *)&host_va_fixed8, "va_fixed8",
                 "iFiiiiiiiiV", (const void *)&cb_rt_fixed8, "vFpp", &ent),
             WEFT_OK);
    token = atomic_load(&ent->token);
    g_sig_calls = 0;
    g_host_fixed8_calls = 0;
    for (i = 0; i < 8; i++)
        fargs[i] = val_int((uint64_t)(i + 1));
    vtypes[0] = mk_type(WEFT_SIG_I32);
    vtypes[1] = mk_type(WEFT_SIG_I32);
    vvals[0] = val_int(9);
    vvals[1] = val_int(10);
    CHECK_RC(build_va_call(&tc, "iFiiiiiiiiV", fargs, vtypes, vvals, 2, NULL,
                           0),
             WEFT_OK);
    CHECK_RC(dispatch_call(reg, token, &tc, &out, err, sizeof(err)), WEFT_OK);
    CHECK(out_rax_i32(&out) == 385);
    CHECK(g_sig_calls == 1 && g_host_fixed8_calls == 1);

    /* Fixed 6 ints fill GPRs; runtime 8 ints all spill to stack. */
    CHECK_RC(weft_hostfunc_register_with_callback(
                 reg, (const void *)&host_va_ovf6, "va_ovf6", "iFiiiiiiV",
                 (const void *)&cb_rt_ovf6, "vFpp", &ent),
             WEFT_OK);
    token = atomic_load(&ent->token);
    for (i = 0; i < 6; i++)
        fargs[i] = val_int((uint64_t)(i + 1));
    for (i = 0; i < 8; i++) {
        vtypes[i] = mk_type(WEFT_SIG_I32);
        vvals[i] = val_int((uint64_t)(7 + i));
    }
    CHECK_RC(build_va_call(&tc, "iFiiiiiiV", fargs, vtypes, vvals, 8, NULL, 0),
             WEFT_OK);
    CHECK_RC(dispatch_call(reg, token, &tc, &out, err, sizeof(err)), WEFT_OK);
    CHECK(out_rax_i32(&out) == 1015); /* sum k^2 for k=1..14 */

    /* 8 fixed doubles fill XMM0-7; 2 runtime doubles spill to stack. */
    CHECK_RC(weft_hostfunc_register_with_callback(
                 reg, (const void *)&host_va_double8, "va_double8",
                 "iFddddddddV", (const void *)&cb_rt_double8, "vFpp", &ent),
             WEFT_OK);
    token = atomic_load(&ent->token);
    for (i = 0; i < 8; i++)
        fargs[i] = val_f64((double)(i + 1));
    vtypes[0] = mk_type(WEFT_SIG_F64);
    vtypes[1] = mk_type(WEFT_SIG_F64);
    vvals[0] = val_f64(9.0);
    vvals[1] = val_f64(10.0);
    CHECK_RC(build_va_call(&tc, "iFddddddddV", fargs, vtypes, vvals, 2, NULL,
                           0),
             WEFT_OK);
    CHECK_RC(dispatch_call(reg, token, &tc, &out, err, sizeof(err)), WEFT_OK);
    CHECK(out_rax_i32(&out) == 55);
    CHECK(g_host_double8_calls == 1);

    /* Default promotion: guest passes float vararg; runtime signature "f"
     * is promoted to double and host va_arg(double) reads 2.5. */
    CHECK_RC(weft_hostfunc_register_with_callback(
                 reg, (const void *)&host_va_float, "va_float", "iFiV",
                 (const void *)&cb_rt_float, "vFpp", &ent),
             WEFT_OK);
    token = atomic_load(&ent->token);
    g_expect_ctx = 5;
    g_sig_calls = 0;
    g_host_float_calls = 0;
    fargs[0] = val_int(5);
    vtypes[0] = mk_type(WEFT_SIG_F32);
    vvals[0] = val_f32(2.5f);
    CHECK_RC(build_va_call(&tc, "iFiV", fargs, vtypes, vvals, 1, NULL, 0),
             WEFT_OK);
    CHECK_RC(dispatch_call(reg, token, &tc, &out, err, sizeof(err)), WEFT_OK);
    CHECK(out_rax_i32(&out) == 255);
    CHECK(g_sig_calls == 1 && g_host_float_calls == 1);

    /* Bad runtime signatures fail safely without calling host. */
    {
        static const char *bad_names[] = { "va_bad_empty", "va_bad_text",
                                           "va_bad_v" };
        static const void *bad_cbs[] = {
            (const void *)&cb_bad_empty, (const void *)&cb_bad_text,
            (const void *)&cb_bad_v
        };
        for (i = 0; i < 3; i++) {
            CHECK_RC(weft_hostfunc_register_with_callback(
                         reg, (const void *)&host_va3, bad_names[i], "iFiiV",
                         bad_cbs[i], "vFpp", &ent),
                     WEFT_OK);
            token = atomic_load(&ent->token);
            g_host_va3_calls = 0;
            /* Rebuild args (previous frame changed shapes). */
            fargs[0] = val_int(1);
            fargs[1] = val_int(2);
            vtypes[0] = mk_type(WEFT_SIG_I32);
            vtypes[1] = mk_type(WEFT_SIG_I32);
            vtypes[2] = mk_type(WEFT_SIG_I32);
            vvals[0] = val_int(3);
            vvals[1] = val_int(4);
            vvals[2] = val_int(5);
            CHECK_RC(build_va_call(&tc, "iFiiV", fargs, vtypes, vvals, 3,
                                   NULL, 0),
                     WEFT_OK);
            err[0] = '\0';
            CHECK(dispatch_call(reg, token, &tc, &out, err, sizeof(err)) < 0);
            CHECK(err[0] != '\0');
            CHECK(g_host_va3_calls == 0);
        }
    }

    /* NULL callback / callback signature rejected at registration. */
    CHECK_RC(weft_hostfunc_register_with_callback(
                 reg, (const void *)&host_va3, "va_null_cb", "iFiiV", NULL,
                 "vFpp", NULL),
             WEFT_ERR_INVALID);
    CHECK_RC(weft_hostfunc_register_with_callback(
                 reg, (const void *)&host_va3, "va_null_cb", "iFiiV",
                 (const void *)&cb_rt3, NULL, NULL),
             WEFT_ERR_INVALID);
    CHECK_RC(weft_hostfunc_register_with_callback(
                 reg, (const void *)&host_va3, "va_null_cb", NULL,
                 (const void *)&cb_rt3, "vFpp", NULL),
             WEFT_ERR_INVALID);
    CHECK_RC(weft_hostfunc_register_with_callback(
                 reg, NULL, "va_null_cb", "iFiiV", (const void *)&cb_rt3,
                 "vFpp", NULL),
             WEFT_ERR_INVALID);

    weft_registry_destroy(reg);
}

/* ---- 2. with_callback_arg including va_list ('A') ---- */

static void test_with_callback_arg_a(void)
{
    weft_registry *reg = NULL;
    const weft_reg_entry *ent = NULL;
    test_call tc;
    weft_bridge_frame out;
    char err[256];
    uint32_t token;
    weft_va_list_builder b;
    weft_abi_value fargs[5];
    weft_sig_type vtypes[2];
    weft_abi_value vvals[2];
    weft_sig_type ptypes[2];
    weft_abi_value pvals[2];
    int rc;

    CHECK_RC(weft_registry_create(&reg), WEFT_OK);
    if (reg == NULL)
        return;

    /* Fixed iFppppA named args = 4 pointers; callback_arg_index 2 selects
     * fmt. Runtime signature iFid supplies int+double via guest x86 va_list. */
    CHECK_RC(weft_hostfunc_register_with_callback_arg(
                 reg, (const void *)&host_va_fmt, "va_fmt", "iFppppA",
                 (const void *)&cb_fmt, "vFpp", 2, &ent),
             WEFT_OK);
    CHECK(ent != NULL && ent->callback_mode == WEFT_REG_CALLBACK_ARG);
    token = atomic_load(&ent->token);

    /* Build guest x86_64 va_list with one int 7 and one double 1.5. */
    {
        weft_sig_parsed *builder_fixed = NULL;
        parse_ok("vFv", &builder_fixed);
        vtypes[0] = mk_type(WEFT_SIG_I32);
        vtypes[1] = mk_type(WEFT_SIG_F64);
        vvals[0] = val_int(7);
        vvals[1] = val_f64(1.5);
        memset(&b, 0, sizeof(b));
        rc = weft_va_list_x64_build(builder_fixed, NULL, vtypes, vvals, 2, &b,
                                    err, sizeof(err));
        CHECK_RC(rc, WEFT_OK);
        weft_sig_free(builder_fixed);
    }

    fargs[0] = val_int(1);
    fargs[1] = val_int(2);
    fargs[2] = val_ptr("FMT");
    fargs[3] = val_int(4);
    fargs[4] = val_int((uint64_t)(uintptr_t)&b.list);
    g_sig_calls = 0;
    g_cb_fmt_ok = 0;
    g_host_fmt_calls = 0;
    CHECK_RC(build_va_call(&tc, "iFppppA", fargs, NULL, NULL, 0, NULL, 0),
             WEFT_OK);
    err[0] = '\0';
    CHECK_RC(dispatch_call(reg, token, &tc, &out, err, sizeof(err)), WEFT_OK);
    /* host_va_fmt: p0+p1+strlen(fmt)+p3 + a*10 + d*100 = 1+2+3+4+70+150 */
    CHECK(out_rax_i32(&out) == 230);
    CHECK(g_sig_calls == 1);
    CHECK(g_cb_fmt_ok == 1);
    CHECK(g_host_fmt_calls == 1);
    weft_va_list_builder_destroy(&b);

    /* iFpA: single named pointer as ctx (index 0), runtime iFii via va_list. */
    CHECK_RC(weft_hostfunc_register_with_callback_arg(
                 reg, (const void *)&host_va_tagged, "va_tagged", "iFpA",
                 (const void *)&cb_tag, "vFpp", 0, &ent),
             WEFT_OK);
    token = atomic_load(&ent->token);
    {
        weft_sig_parsed *builder_fixed = NULL;
        parse_ok("vFv", &builder_fixed);
        ptypes[0] = mk_type(WEFT_SIG_I32);
        ptypes[1] = mk_type(WEFT_SIG_I32);
        pvals[0] = val_int(4);
        pvals[1] = val_int(5);
        memset(&b, 0, sizeof(b));
        CHECK_RC(weft_va_list_x64_build(builder_fixed, NULL, ptypes, pvals, 2,
                                        &b, err, sizeof(err)),
                 WEFT_OK);
        weft_sig_free(builder_fixed);
    }
    fargs[0] = val_ptr("TAG");
    fargs[1] = val_int((uint64_t)(uintptr_t)&b.list);
    g_sig_calls = 0;
    g_cb_fmt_ok = 0;
    g_host_tagged_calls = 0;
    CHECK_RC(build_va_call(&tc, "iFpA", fargs, NULL, NULL, 0, NULL, 0),
             WEFT_OK);
    CHECK_RC(dispatch_call(reg, token, &tc, &out, err, sizeof(err)), WEFT_OK);
    CHECK(out_rax_i32(&out) == 345); /* strlen("TAG")*100 + 4*10 + 5 */
    CHECK(g_sig_calls == 1 && g_cb_fmt_ok == 1 && g_host_tagged_calls == 1);
    weft_va_list_builder_destroy(&b);

    /* Invalid callback_arg_index rejected at registration. */
    CHECK_RC(weft_hostfunc_register_with_callback_arg(
                 reg, (const void *)&host_va_fmt, "va_fmt_bad", "iFppppA",
                 (const void *)&cb_fmt, "vFpp", -1, NULL),
             WEFT_ERR_INVALID);
    CHECK_RC(weft_hostfunc_register_with_callback_arg(
                 reg, (const void *)&host_va_fmt, "va_fmt_bad", "iFppppA",
                 (const void *)&cb_fmt, "vFpp", 99, NULL),
             WEFT_ERR_INVALID);
    CHECK_RC(weft_hostfunc_register_with_callback_arg(
                 reg, (const void *)&host_va_fmt, "va_fmt_bad", "iFppppA",
                 (const void *)&cb_fmt, "vFpp", 5, NULL),
             WEFT_ERR_INVALID);
    CHECK_RC(weft_hostfunc_find_by_name(reg, "va_fmt_bad", WEFT_REG_KIND_ANY,
                                        &ent),
             WEFT_ERR_NOT_FOUND);

    /* Index 4 points at the trailing A argument, not a named fixed arg:
     * the 4.1 registry validates against named_count = arg_count - 1 and
     * rejects it at registration time. */
    CHECK_RC(weft_hostfunc_register_with_callback_arg(
                 reg, (const void *)&host_va_fmt, "va_fmt_idx4", "iFppppA",
                 (const void *)&cb_fmt, "vFpp", 4, NULL),
             WEFT_ERR_INVALID);
    CHECK_RC(weft_hostfunc_find_by_name(reg, "va_fmt_idx4", WEFT_REG_KIND_ANY,
                                        &ent),
             WEFT_ERR_NOT_FOUND);

    /* Bad runtime signature from callback for A-tail fails safely. */
    {
        weft_va_list_builder b3;
        weft_sig_parsed *builder_fixed = NULL;
        CHECK_RC(weft_hostfunc_register_with_callback_arg(
                     reg, (const void *)&host_va_fmt, "va_fmt_bad_sig",
                     "iFppppA", (const void *)&cb_bad_text, "vFpp", 2, &ent),
                 WEFT_OK);
        token = atomic_load(&ent->token);
        parse_ok("vFv", &builder_fixed);
        vtypes[0] = mk_type(WEFT_SIG_I32);
        vtypes[1] = mk_type(WEFT_SIG_F64);
        vvals[0] = val_int(7);
        vvals[1] = val_f64(1.5);
        memset(&b3, 0, sizeof(b3));
        CHECK_RC(weft_va_list_x64_build(builder_fixed, NULL, vtypes, vvals, 2,
                                        &b3, err, sizeof(err)),
                 WEFT_OK);
        weft_sig_free(builder_fixed);
        fargs[0] = val_int(1);
        fargs[1] = val_int(2);
        fargs[2] = val_ptr("FMT");
        fargs[3] = val_int(4);
        fargs[4] = val_int((uint64_t)(uintptr_t)&b3.list);
        CHECK_RC(build_va_call(&tc, "iFppppA", fargs, NULL, NULL, 0, NULL, 0),
                 WEFT_OK);
        g_host_fmt_calls = 0;
        err[0] = '\0';
        CHECK(dispatch_call(reg, token, &tc, &out, err, sizeof(err)) < 0);
        CHECK(err[0] != '\0');
        CHECK(g_host_fmt_calls == 0);
        weft_va_list_builder_destroy(&b3);
    }

    weft_registry_destroy(reg);
}

/* ---- 3. NULL_TERMINATED vaargs policy ---- */

static void test_vaargs_policy(void)
{
    weft_registry *reg = NULL;
    const weft_reg_entry *ent = NULL;
    test_call tc;
    weft_bridge_frame out;
    char err[256];
    uint32_t token;
    weft_abi_value fargs[2];
    weft_sig_type ptypes[8];
    weft_abi_value pvals[8];
    int i;

    CHECK_RC(weft_registry_create(&reg), WEFT_OK);
    if (reg == NULL)
        return;

    /* include_terminator=1: host variadic sees tag, "ab", "cde", NULL. */
    CHECK_RC(weft_hostfunc_register_with_vaargs_policy(
                 reg, (const void *)&host_policy_inc1, "pol_inc1", "iFiV",
                 WEFT_VAARGS_NULL_TERMINATED, 'p', 1, &ent),
             WEFT_OK);
    CHECK(ent != NULL && ent->vaargs_policy == WEFT_VAARGS_NULL_TERMINATED);
    token = atomic_load(&ent->token);
    fargs[0] = val_int(10);
    ptypes[0] = mk_type(WEFT_SIG_PTR);
    ptypes[1] = mk_type(WEFT_SIG_PTR);
    ptypes[2] = mk_type(WEFT_SIG_PTR);
    pvals[0] = val_ptr("ab");
    pvals[1] = val_ptr("cde");
    pvals[2] = val_int(0);
    g_pol1_calls = 0;
    CHECK_RC(build_va_call(&tc, "iFiV", fargs, ptypes, pvals, 3, NULL, 0),
             WEFT_OK);
    err[0] = '\0';
    CHECK_RC(dispatch_call(reg, token, &tc, &out, err, sizeof(err)), WEFT_OK);
    /* sum=10+2+3=15, count=2, saw_null=1 -> 1521 */
    CHECK(out_rax_i32(&out) == 1521);
    CHECK(g_pol1_calls == 1);

    /* include_terminator=0: same guest args, host sees only two strings. */
    CHECK_RC(weft_hostfunc_register_with_vaargs_policy(
                 reg, (const void *)&host_policy_inc0, "pol_inc0", "iFiV",
                 WEFT_VAARGS_NULL_TERMINATED, 'p', 0, &ent),
             WEFT_OK);
    token = atomic_load(&ent->token);
    g_pol0_calls = 0;
    CHECK_RC(build_va_call(&tc, "iFiV", fargs, ptypes, pvals, 3, NULL, 0),
             WEFT_OK);
    CHECK_RC(dispatch_call(reg, token, &tc, &out, err, sizeof(err)), WEFT_OK);
    CHECK(out_rax_i32(&out) == 1023); /* 10*100 + 2*10 + 3 */
    CHECK(g_pol0_calls == 1);

    /* Policy scan across GP registers then stack overflow: fixed 2 ints
     * leave 4 GP pointer registers; 6 strings + NULL => 2 strings and NULL
     * on the stack. */
    CHECK_RC(weft_hostfunc_register_with_vaargs_policy(
                 reg, (const void *)&host_policy_overflow, "pol_ovf", "iFiiV",
                 WEFT_VAARGS_NULL_TERMINATED, 'p', 1, &ent),
             WEFT_OK);
    token = atomic_load(&ent->token);
    fargs[0] = val_int(1);
    fargs[1] = val_int(2);
    for (i = 0; i < 6; i++) {
        static const char *strs[6] = { "a", "bb", "ccc",
                                       "dddd", "eeeee", "ffffff" };
        ptypes[i] = mk_type(WEFT_SIG_PTR);
        pvals[i] = val_ptr(strs[i]);
    }
    ptypes[6] = mk_type(WEFT_SIG_PTR);
    pvals[6] = val_int(0);
    g_pol_overflow_calls = 0;
    CHECK_RC(build_va_call(&tc, "iFiiV", fargs, ptypes, pvals, 7, NULL, 0),
             WEFT_OK);
    CHECK_RC(dispatch_call(reg, token, &tc, &out, err, sizeof(err)), WEFT_OK);
    /* t1*1000 + t2*100 + sum(1..6)*10 + count(6) = 1000+200+210+6 */
    CHECK(out_rax_i32(&out) == 1416);
    CHECK(g_pol_overflow_calls == 1);

    /* No terminator in register/stack arguments: capacity/stack exhaustion
     * returns a diagnostic error and never calls host. */
    {
        weft_sig_type no_null_types[10];
        weft_abi_value no_null_vals[10];
        const weft_reg_entry *inc1_ent = NULL;
        uint32_t inc1_token;
        for (i = 0; i < 10; i++) {
            no_null_types[i] = mk_type(WEFT_SIG_PTR);
            no_null_vals[i] = val_int((uint64_t)(0x1111 + i));
        }
        CHECK_RC(weft_hostfunc_find_by_name(reg, "pol_inc1",
                                            WEFT_REG_KIND_FUNC, &inc1_ent),
                 WEFT_OK);
        inc1_token = atomic_load(&inc1_ent->token);
        fargs[0] = val_int(77);
        CHECK_RC(build_va_call(&tc, "iFiV", fargs, no_null_types, no_null_vals,
                               10, NULL, 0),
                 WEFT_OK);
        /* Fill remaining stack window with nonzero bytes so no accidental
         * NULL terminator exists. */
        memset(tc.stack_mem, 0xFF, sizeof(tc.stack_mem));
        g_pol1_calls = 0;
        err[0] = '\0';
        CHECK(dispatch_call(reg, inc1_token, &tc, &out, err, sizeof(err)) < 0);
        CHECK(err[0] != '\0');
        CHECK(g_pol1_calls == 0);
    }

    /* Invalid registration parameters. */
    CHECK_RC(weft_hostfunc_register_with_vaargs_policy(
                 reg, (const void *)&host_unused, "pol_bad", "iFiV",
                 (weft_vaargs_policy)99, 'p', 0, NULL),
             WEFT_ERR_INVALID);
    CHECK_RC(weft_hostfunc_register_with_vaargs_policy(
                 reg, (const void *)&host_unused, "pol_bad", "iFiV",
                 WEFT_VAARGS_NULL_TERMINATED, 'Z', 0, NULL),
             WEFT_ERR_INVALID);
    CHECK_RC(weft_hostfunc_register_with_vaargs_policy(
                 reg, (const void *)&host_unused, "pol_bad", "iFiV",
                 WEFT_VAARGS_NULL_TERMINATED, 'p', 2, NULL),
             WEFT_ERR_INVALID);
    CHECK_RC(weft_hostfunc_register_with_vaargs_policy(
                 reg, (const void *)&host_unused, "pol_bad", "iFiV",
                 WEFT_VAARGS_NONE, 'p', 0, NULL),
             WEFT_ERR_INVALID);

    /* Syntactically valid but unsupported policy type 'i': the 4.1 registry
     * accepts it, and 4.4 dispatch rejects it before calling host. */
    {
        const weft_reg_entry *bad = NULL;
        uint32_t bad_token;
        CHECK_RC(weft_hostfunc_register_with_vaargs_policy(
                     reg, (const void *)&host_unused, "pol_bad_type_i", "iFiV",
                     WEFT_VAARGS_NULL_TERMINATED, 'i', 1, &bad),
                 WEFT_OK);
        bad_token = atomic_load(&bad->token);
        fargs[0] = val_int(10);
        ptypes[0] = mk_type(WEFT_SIG_PTR);
        pvals[0] = val_int(0);
        CHECK_RC(build_va_call(&tc, "iFiV", fargs, ptypes, pvals, 1, NULL, 0),
                 WEFT_OK);
        g_host_unused_calls = 0;
        err[0] = '\0';
        CHECK_RC(dispatch_call(reg, bad_token, &tc, &out, err, sizeof(err)),
                 WEFT_ERR_UNSUPPORTED);
        CHECK(err[0] != '\0');
        CHECK(g_host_unused_calls == 0);
    }

    weft_registry_destroy(reg);
}

/* ---- 4. dispatcher integration / unregister / errors ---- */

static void test_dispatch_integration_errors(void)
{
    weft_registry *reg = NULL;
    const weft_reg_entry *ent = NULL;
    test_call tc;
    weft_bridge_frame out;
    char err[256];
    uint32_t token;
    weft_abi_value fargs[2];
    weft_sig_type vtypes[3];
    weft_abi_value vvals[3];

    CHECK_RC(weft_registry_create(&reg), WEFT_OK);
    if (reg == NULL)
        return;

    /* Register and dispatch through guest-regs convenience wrapper. */
    CHECK_RC(weft_hostfunc_register_with_callback(
                 reg, (const void *)&host_va3, "va_regs", "iFiiV",
                 (const void *)&cb_rt3, "vFpp", &ent),
             WEFT_OK);
    token = atomic_load(&ent->token);
    g_expect_ctx = 2;
    fargs[0] = val_int(1);
    fargs[1] = val_int(2);
    vtypes[0] = mk_type(WEFT_SIG_I32);
    vtypes[1] = mk_type(WEFT_SIG_I32);
    vtypes[2] = mk_type(WEFT_SIG_I32);
    vvals[0] = val_int(3);
    vvals[1] = val_int(4);
    vvals[2] = val_int(5);
    CHECK_RC(build_va_call(&tc, "iFiiV", fargs, vtypes, vvals, 3, NULL, 0),
             WEFT_OK);
    {
        weft_guest_regs oregs;
        memset(&oregs, 0, sizeof(oregs));
        CHECK_RC(weft_bridge_vaargs_dispatch(reg, token, &tc.frame.regs, &oregs,
                                             err, sizeof(err)),
                 WEFT_OK);
        CHECK((int)oregs.rax == 54321);
        /* Out regs may alias input. */
        oregs = tc.frame.regs;
        CHECK_RC(weft_bridge_vaargs_dispatch(reg, token, &oregs, &oregs, err,
                                             sizeof(err)),
                 WEFT_OK);
        CHECK((int)oregs.rax == 54321);
    }

    /* Unknown / zero tokens fail with diagnostic error. */
    err[0] = '\0';
    CHECK_RC(weft_bridge_vaargs_dispatch_frame(reg, 99999, &tc.frame, &out,
                                               err, sizeof(err)),
             WEFT_ERR_NOT_FOUND);
    CHECK(err[0] != '\0');
    CHECK_RC(weft_bridge_vaargs_dispatch_frame(reg, 0, &tc.frame, &out, err,
                                               sizeof(err)),
             WEFT_ERR_INVALID);

    /* Unregistered token fails safely and host is not called. */
    CHECK_RC(weft_hostfunc_unregister(reg, (const void *)&host_va3, "va_regs"),
             WEFT_OK);
    g_host_va3_calls = 0;
    err[0] = '\0';
    CHECK_RC(dispatch_call(reg, token, &tc, &out, err, sizeof(err)),
             WEFT_ERR_NOT_FOUND);
    CHECK(err[0] != '\0');
    CHECK(g_host_va3_calls == 0);

    /* NULL/unsupported direct arguments. */
    CHECK_RC(weft_bridge_vaargs_call_direct(NULL, "iFiiV", ent->parsed, ent,
                                            &tc.frame, &out, err,
                                            sizeof(err)),
             WEFT_ERR_INVALID);
    CHECK_RC(weft_bridge_vaargs_call_direct((const void *)&host_va3, NULL,
                                            ent->parsed, ent, &tc.frame, &out,
                                            err, sizeof(err)),
             WEFT_ERR_INVALID);
    CHECK_RC(weft_bridge_vaargs_call_direct((const void *)&host_va3, "iFiiV",
                                            NULL, ent, &tc.frame, &out, err,
                                            sizeof(err)),
             WEFT_ERR_INVALID);
    CHECK_RC(weft_bridge_vaargs_call_entry(NULL, &tc.frame, &out, err,
                                           sizeof(err)),
             WEFT_ERR_INVALID);

    weft_registry_destroy(reg);
}

/* ---- 5. concurrency basic ---- */

#define VA_THREADS 4
#define VA_ITERS   100

typedef struct va_thread_arg {
    weft_registry *reg;
    uint32_t token;
    int tid;
    int errors;
} va_thread_arg;

static void *va_thread_worker(void *p)
{
    va_thread_arg *a = (va_thread_arg *)p;
    int i;
    for (i = 0; i < VA_ITERS; i++) {
        test_call tc;
        weft_bridge_frame out;
        char err[128];
        weft_abi_value fargs[2];
        weft_sig_type vtypes[3];
        weft_abi_value vvals[3];
        int base = a->tid * 1000 + i;
        int expected;
        fargs[0] = val_int((uint64_t)base);
        fargs[1] = val_int((uint64_t)(base + 1));
        vtypes[0] = mk_type(WEFT_SIG_I32);
        vtypes[1] = mk_type(WEFT_SIG_I32);
        vtypes[2] = mk_type(WEFT_SIG_I32);
        vvals[0] = val_int(3);
        vvals[1] = val_int(4);
        vvals[2] = val_int(5);
        expected = base + (base + 1) * 10 + 3 * 100 + 4 * 1000 + 5 * 10000;
        if (build_va_call(&tc, "iFiiV", fargs, vtypes, vvals, 3, NULL, 0) !=
            WEFT_OK) {
            a->errors++;
            continue;
        }
        memset(&out, 0, sizeof(out));
        err[0] = '\0';
        if (dispatch_call(a->reg, a->token, &tc, &out, err, sizeof(err)) !=
                WEFT_OK ||
            out_rax_i32(&out) != expected) {
            a->errors++;
        }
    }
    return NULL;
}

static void test_concurrency(void)
{
    weft_registry *reg = NULL;
    const weft_reg_entry *ent = NULL;
    pthread_t threads[VA_THREADS];
    va_thread_arg args[VA_THREADS];
    char err[256];
    uint32_t token;
    int i;
    int total_errors = 0;

    CHECK_RC(weft_registry_create(&reg), WEFT_OK);
    if (reg == NULL)
        return;
    CHECK_RC(weft_hostfunc_register_with_callback(
                 reg, (const void *)&host_va3, "va_thread", "iFiiV",
                 (const void *)&cb_thread, "vFpp", &ent),
             WEFT_OK);
    token = atomic_load(&ent->token);
    atomic_store(&g_cb_thread_calls, 0);

    for (i = 0; i < VA_THREADS; i++) {
        args[i].reg = reg;
        args[i].token = token;
        args[i].tid = i;
        args[i].errors = 0;
        pthread_create(&threads[i], NULL, va_thread_worker, &args[i]);
    }
    for (i = 0; i < VA_THREADS; i++) {
        pthread_join(threads[i], NULL);
        total_errors += args[i].errors;
    }
    CHECK(total_errors == 0);
    CHECK(atomic_load(&g_cb_thread_calls) == VA_THREADS * VA_ITERS);
    (void)err;
    weft_registry_destroy(reg);
}

int main(void)
{
    test_with_callback();
    test_with_callback_arg_a();
    test_vaargs_policy();
    test_dispatch_integration_errors();
    test_concurrency();

    if (g_fail != 0) {
        fprintf(stderr, "bridge vaargs tests: %d passed, %d failed\n", g_pass,
                g_fail);
        return 1;
    }
    printf("bridge vaargs tests: %d passed, %d failed\n", g_pass, g_fail);
    return 0;
}
