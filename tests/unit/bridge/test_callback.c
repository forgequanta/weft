/* Unit tests for the generic guest->host callback dispatcher and hostfunc
 * bridge helpers (task 4.2, TDD).
 *
 * Uses a mock guest register frame built from weft_x64_pack_call and real
 * host libffi via weft_stub. No libweft-engine.so is required.
 */
#include <dlfcn.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdarg.h>
#include <math.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "bridge/weft_bridge.h"
#include "bridge/vaargs.h"
#include "abi/classify.h"
#include "abi/vaargs.h"
#include "abi/weft_abi.h"
#include "registry/weft_registry.h"
#include "sig/weft_sig.h"
#include "stub/weft_stub.h"
#include "../../fixtures/mock_engine/mock_engine_test_helpers.h"

static int g_pass = 0;
static int g_fail = 0;
static int g_skipped = 0;

#ifndef WEFT_TEST_SKIP_RETURN_CODE
#define WEFT_TEST_SKIP_RETURN_CODE 77
#endif

static int test_force_no_engine(void)
{
    const char *v = getenv("WEFT_FORCE_NO_ENGINE");
    return v != NULL && v[0] != '\0' && strcmp(v, "0") != 0;
}

static int test_force_no_zig(void)
{
    const char *v = getenv("WEFT_FORCE_NO_ZIG");
    return v != NULL && v[0] != '\0' && strcmp(v, "0") != 0;
}

static int test_zig_available(void)
{
    if (test_force_no_zig())
        return 0;
    return system("command -v zig >/dev/null 2>&1") == 0;
}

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

/* ---- value helpers ---- */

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

static uint32_t f32_bits(float f)
{
    uint32_t u;
    memcpy(&u, &f, sizeof(u));
    return u;
}

static uint64_t f64_bits(double d)
{
    uint64_t u;
    memcpy(&u, &d, sizeof(u));
    return u;
}

static float bits_f32(uint32_t u)
{
    float f;
    memcpy(&f, &u, sizeof(f));
    return f;
}

static double bits_f64(uint64_t u)
{
    double d;
    memcpy(&d, &u, sizeof(d));
    return d;
}

static weft_abi_value val_f32(float f)
{
    weft_abi_value x;
    memset(&x, 0, sizeof(x));
    x.kind = WEFT_ABI_VALUE_F32;
    x.u64 = f32_bits(f);
    return x;
}

static weft_abi_value val_f64(double d)
{
    weft_abi_value x;
    memset(&x, 0, sizeof(x));
    x.kind = WEFT_ABI_VALUE_F64;
    x.u64 = f64_bits(d);
    return x;
}

static weft_abi_value val_ld(long double ld)
{
    unsigned char bin[16], x87[16];
    weft_abi_value x;
    char err[128];
    memcpy(bin, &ld, sizeof(bin));
    err[0] = '\0';
    if (weft_long_double_binary128_to_x87(bin, x87, err, sizeof(err)) !=
        WEFT_OK) {
        g_fail++;
        fprintf(stderr, "FAIL long double conversion: %s\n", err);
        memset(x87, 0, sizeof(x87));
    }
    memset(&x, 0, sizeof(x));
    x.kind = WEFT_ABI_VALUE_LONG_DOUBLE;
    memcpy(x.bytes, x87, 16);
    return x;
}

static long double ld_from_x87(const unsigned char x87[16])
{
    unsigned char bin[16];
    char err[128];
    long double out;
    err[0] = '\0';
    if (weft_long_double_x87_to_binary128(x87, bin, err, sizeof(err)) !=
        WEFT_OK) {
        g_fail++;
        fprintf(stderr, "FAIL x87->binary128: %s\n", err);
        return 0.0L;
    }
    memcpy(&out, bin, sizeof(out));
    return out;
}

static weft_abi_value val_mem(const void *p, size_t n)
{
    weft_abi_value x;
    memset(&x, 0, sizeof(x));
    x.kind = WEFT_ABI_VALUE_MEMORY;
    x.ptr = p;
    x.size = n;
    return x;
}

/* ---- mock guest frame construction ---- */

typedef struct test_guest_call {
    unsigned char stack_mem[2048] __attribute__((aligned(16)));
    weft_x64_call_frame packed;
    weft_bridge_frame frame;
} test_guest_call;

static int build_guest_call(const weft_sig_parsed *sig,
                            const weft_abi_value *args, void *sret_buf,
                            size_t sret_size, test_guest_call *gc)
{
    char err[256];
    int rc;
    int i;

    memset(gc, 0, sizeof(*gc));
    gc->packed.stack = gc->stack_mem + 16;
    gc->packed.stack_size = sizeof(gc->stack_mem) - 16;
    rc = weft_x64_pack_call(sig, args, sret_buf, sret_size, &gc->packed, err,
                            sizeof(err));
    if (rc != WEFT_OK) {
        fprintf(stderr, "pack_call failed: %s\n", err);
        return rc;
    }
    gc->frame.regs.rdi = gc->packed.iregs[0];
    gc->frame.regs.rsi = gc->packed.iregs[1];
    gc->frame.regs.rdx = gc->packed.iregs[2];
    gc->frame.regs.rcx = gc->packed.iregs[3];
    gc->frame.regs.r8 = gc->packed.iregs[4];
    gc->frame.regs.r9 = gc->packed.iregs[5];
    for (i = 0; i < 8; i++) {
        gc->frame.regs.xmm[i][0] = gc->packed.xmm[i][0];
        gc->frame.regs.xmm[i][1] = gc->packed.xmm[i][1];
    }
    /* SysV entry: rsp points at return address, first stack arg is [rsp+8].
     * stack_mem+16 is 16-byte aligned and is packed.stack offset 0. */
    gc->frame.regs.rsp = (uint64_t)(uintptr_t)(gc->stack_mem + 8);
    return WEFT_OK;
}

static int unpack_guest_return(const weft_sig_parsed *sig,
                               const weft_bridge_frame *out, void *sret_buf,
                               size_t sret_size, weft_abi_value *ret)
{
    weft_x64_call_frame f;
    char err[256];

    memset(&f, 0, sizeof(f));
    f.rax = out->regs.rax;
    f.rdx = out->regs.rdx;
    f.xmm_ret[0][0] = out->regs.xmm[0][0];
    f.xmm_ret[0][1] = out->regs.xmm[0][1];
    f.xmm_ret[1][0] = out->regs.xmm[1][0];
    f.xmm_ret[1][1] = out->regs.xmm[1][1];
    memcpy(f.x87_ret, out->x87_ret, 16);
    if (sret_buf != NULL && sret_size > 0) {
        f.sret = sret_buf;
        f.sret_size = sret_size;
        f.sret_used = 1;
    }
    return weft_x64_unpack_return(&sig->ret, &f, ret, err, sizeof(err));
}

/* ---- host C functions (native LoongArch64 ABI) ---- */

static int g_unexpected_calls = 0;

static int host_unexpected(void)
{
    g_unexpected_calls++;
    return 7;
}

static int host_add3(int a, int b, int c)
{
    return a + b * 10 + c * 100;
}

static long host_small(int8_t a, uint16_t b, int32_t c, void *p)
{
    return (long)a + (long)b + (long)c + (long)(uintptr_t)p;
}

static double host_mix(int a, float f, double d, const char *s)
{
    double r = (double)a + (double)f + d;
    if (s == NULL)
        return r - 100.0;
    return r + (double)strlen(s);
}

static float host_fadd(float a, float b)
{
    return a + b;
}

static void *host_echo(void *p)
{
    return p;
}

static long host_sum10(long a1, long a2, long a3, long a4, long a5, long a6,
                       long a7, long a8, long a9, long a10)
{
    return a1 * 1 + a2 * 2 + a3 * 3 + a4 * 4 + a5 * 5 + a6 * 6 + a7 * 7 +
           a8 * 8 + a9 * 9 + a10 * 10;
}

static double host_sum10d(double d1, double d2, double d3, double d4,
                          double d5, double d6, double d7, double d8,
                          double d9, double d10)
{
    return d1 * 1 + d2 * 2 + d3 * 3 + d4 * 4 + d5 * 5 + d6 * 6 + d7 * 7 +
           d8 * 8 + d9 * 9 + d10 * 10;
}

static double host_mixed(int i1, int i2, int i3, int i4, int i5, int i6,
                         int i7, int i8, double d1, double d2, double d3,
                         double d4, double d5, double d6, double d7,
                         double d8, double d9, double d10)
{
    double s = (double)(i1 + i2 + i3 + i4 + i5 + i6 + i7 + i8);
    return s + d1 + d2 + d3 + d4 + d5 + d6 + d7 + d8 + d9 + d10;
}

struct S8 { int a; int b; };
struct S12 { int a; int b; int c; };
struct S16DD { double a; double b; };
struct S16Mix { double d; long l; };
struct S24 { long a; long b; long c; };
struct S32 { double a; double b; double c; double d; };
struct Nested { struct { int a; int b; } inner; short c; };
struct Arr { int a[3]; };
union U4 { int i; float f; };
union U8 { long l; double d; };

static struct S8 host_s8(struct S8 s)
{
    struct S8 r = { s.b, s.a };
    return r;
}

static struct S12 host_s12(struct S12 s)
{
    struct S12 r = { s.a + 1, s.b + 2, s.c + 3 };
    return r;
}

static struct S16DD host_s16dd(struct S16DD s)
{
    struct S16DD r = { s.a * 2.0, s.b * 3.0 };
    return r;
}

static struct S16Mix host_s16mix(struct S16Mix s)
{
    struct S16Mix r = { s.d + 0.5, s.l - 7 };
    return r;
}

static struct S24 host_s24(struct S24 s)
{
    struct S24 r = { s.a + 1, s.b + 2, s.c + 3 };
    return r;
}

static struct S32 host_s32(struct S32 s)
{
    struct S32 r = { s.a + 1, s.b + 2, s.c + 3, s.d + 4 };
    return r;
}

static struct S16Mix host_after6(int a1, int a2, int a3, int a4, int a5,
                                 int a6, struct S16Mix s)
{
    struct S16Mix r;
    r.d = s.d + (double)(a1 + a2 + a3 + a4 + a5 + a6);
    r.l = s.l + 100;
    return r;
}

static int host_nested(struct Nested n)
{
    return n.inner.a + n.inner.b * 10 + n.c * 100;
}

static int host_arr(struct Arr a)
{
    return a.a[0] + a.a[1] * 10 + a.a[2] * 100;
}

static int host_u4(union U4 u)
{
    return u.i;
}

static long host_u8(union U8 u)
{
    return u.l;
}

static int host_inout(int *p, int delta)
{
    if (p == NULL)
        return -1;
    *p += delta;
    return *p;
}

static long double host_ld_add(long double a, long double b)
{
    return a + b;
}

static long double host_ld_inc(long double a)
{
    return a + 1.0L;
}

static int host_sum8(int a1, int a2, int a3, int a4, int a5, int a6,
                     int a7, int a8)
{
    return a1 * 1 + a2 * 2 + a3 * 3 + a4 * 4 + a5 * 5 + a6 * 6 + a7 * 7 +
           a8 * 8;
}

/* variadic host functions (metadata-driven dispatch) */
static void runtime_cb3(void *ctx, char *out_sig)
{
    if ((int)(intptr_t)ctx == 2)
        strcpy(out_sig, "vFiii");
    else
        out_sig[0] = '\0';
}

static void runtime_cb8(void *ctx, char *out_sig)
{
    if ((int)(intptr_t)ctx == 2)
        strcpy(out_sig, "vFiiiiiiii");
    else
        out_sig[0] = '\0';
}

static void runtime_cb_arg(void *ctx, char *out_sig)
{
    if (ctx != NULL && strcmp((const char *)ctx, "ABC") == 0)
        strcpy(out_sig, "vFii");
    else
        out_sig[0] = '\0';
}

static void bad_cb(void *ctx, char *out_sig)
{
    (void)ctx;
    strcpy(out_sig, "broken");
}

static int host_rt3(int f1, int f2, int v1, int v2, int v3)
{
    return f1 + f2 * 2 + v1 * 10 + v2 * 100 + v3 * 1000;
}

static int host_rt8(int f1, int f2, int v1, int v2, int v3, int v4, int v5,
                    int v6, int v7, int v8)
{
    return f1 + f2 * 2 + v1 * 1 + v2 * 2 + v3 * 3 + v4 * 4 + v5 * 5 +
           v6 * 6 + v7 * 7 + v8 * 8;
}

static int host_fmt(const char *fmt, int a, int b)
{
    int len = fmt != NULL ? (int)strlen(fmt) : -1;
    return len + a * 10 + b * 100;
}

/* ---- 1. scalars, pointers, small ints, floats ---- */

static void test_scalars_pointers(void)
{
    weft_registry *reg = NULL;
    const weft_reg_entry *ent = NULL;
    weft_sig_parsed *sig = NULL;
    test_guest_call gc;
    weft_bridge_frame out;
    weft_abi_value args[4];
    char err[256];
    uint32_t token;
    int guest_int = 50;

    CHECK_RC(weft_registry_create(&reg), WEFT_OK);
    if (reg == NULL)
        return;

    /* hostfunc registration + lookup + token binding via hostfunc.c */
    CHECK_RC(weft_hostfunc_register(reg, (const void *)&host_add3, "host_add3",
                                    "iFiii", &ent),
             WEFT_OK);
    CHECK(ent != NULL && ent->kind == WEFT_REG_KIND_FUNC);
    CHECK(atomic_load(&ent->token) != 0);
    CHECK(atomic_load(&ent->guest_bridge) != NULL);
    CHECK_RC(weft_hostfunc_find_by_name(reg, "host_add3", WEFT_REG_KIND_FUNC,
                                        &ent),
             WEFT_OK);
    CHECK(ent != NULL);
    token = atomic_load(&ent->token);
    weft_registry_entry_release(ent);
    ent = NULL;
    CHECK_RC(weft_hostfunc_find_by_token(reg, token, &ent), WEFT_OK);
    CHECK(ent != NULL);
    weft_registry_entry_release(ent);
    ent = NULL;

    parse_ok("iFiii", &sig);
    args[0] = val_int(7);
    args[1] = val_int(8);
    args[2] = val_int(9);
    CHECK_RC(build_guest_call(sig, args, NULL, 0, &gc), WEFT_OK);
    memset(&out, 0, sizeof(out));
    err[0] = '\0';
    CHECK_RC(weft_bridge_dispatch_frame(reg, token, &gc.frame, &out, err,
                                        sizeof(err)),
             WEFT_OK);
    CHECK((int)out.regs.rax == 7 + 80 + 900);
    /* Convenience wrapper with weft_guest_regs. */
    {
        weft_guest_regs oregs;
        memset(&oregs, 0, sizeof(oregs));
        CHECK_RC(weft_bridge_dispatch(reg, token, &gc.frame.regs, &oregs, err,
                                      sizeof(err)),
                 WEFT_OK);
        CHECK((int)oregs.rax == 7 + 80 + 900);
    }
    weft_sig_free(sig);

    /* Small ints, pointer, float/double, string, NULL pointer. */
    {
        weft_reg_entry *e = NULL;
        CHECK_RC(weft_registry_register_func(reg, (const void *)&host_small,
                                             "host_small", "lFbSip", &e),
                 WEFT_OK);
        CHECK_RC(weft_registry_set_bridge(reg, (const void *)&host_small,
                                          "host_small", (void *)0x100, 0),
                 WEFT_OK);
        token = atomic_load(&e->token);
        parse_ok("lFbSip", &sig);
        args[0] = val_int((uint8_t)(int8_t)-5);
        args[1] = val_int(0xBEEF);
        args[2] = val_int((uint32_t)(int32_t)-1234);
        args[3] = val_int(0x1234);
        CHECK_RC(build_guest_call(sig, args, NULL, 0, &gc), WEFT_OK);
        CHECK_RC(weft_bridge_dispatch_frame(reg, token, &gc.frame, &out, err,
                                            sizeof(err)),
                 WEFT_OK);
        CHECK((long)out.regs.rax ==
              (long)(int8_t)-5 + 0xBEEF + (long)(int32_t)-1234 + 0x1234);
        weft_sig_free(sig);
    }

    {
        weft_reg_entry *e = NULL;
        CHECK_RC(weft_registry_register_func(reg, (const void *)&host_mix,
                                             "host_mix", "dFifdp", &e),
                 WEFT_OK);
        CHECK_RC(weft_registry_set_bridge(reg, (const void *)&host_mix,
                                          "host_mix", (void *)0x101, 0),
                 WEFT_OK);
        token = atomic_load(&e->token);
        parse_ok("dFifdp", &sig);
        args[0] = val_int(1);
        args[1] = val_f32(0.5f);
        args[2] = val_f64(2.5);
        args[3] = val_ptr("hello");
        CHECK_RC(build_guest_call(sig, args, NULL, 0, &gc), WEFT_OK);
        CHECK_RC(weft_bridge_dispatch_frame(reg, token, &gc.frame, &out, err,
                                            sizeof(err)),
                 WEFT_OK);
        CHECK(bits_f64(out.regs.xmm[0][0]) == 9.0); /* 1+0.5+2.5+5 */
        /* NULL string pointer is safe. */
        args[3] = val_ptr(NULL);
        CHECK_RC(build_guest_call(sig, args, NULL, 0, &gc), WEFT_OK);
        CHECK_RC(weft_bridge_dispatch_frame(reg, token, &gc.frame, &out, err,
                                            sizeof(err)),
                 WEFT_OK);
        CHECK(bits_f64(out.regs.xmm[0][0]) == -96.0); /* 4 - 100 */
        weft_sig_free(sig);
    }

    {
        weft_reg_entry *e = NULL;
        CHECK_RC(weft_registry_register_func(reg, (const void *)&host_fadd,
                                             "host_fadd", "fFff", &e),
                 WEFT_OK);
        CHECK_RC(weft_registry_set_bridge(reg, (const void *)&host_fadd,
                                          "host_fadd", (void *)0x102, 0),
                 WEFT_OK);
        token = atomic_load(&e->token);
        parse_ok("fFff", &sig);
        args[0] = val_f32(1.25f);
        args[1] = val_f32(2.5f);
        CHECK_RC(build_guest_call(sig, args, NULL, 0, &gc), WEFT_OK);
        CHECK_RC(weft_bridge_dispatch_frame(reg, token, &gc.frame, &out, err,
                                            sizeof(err)),
                 WEFT_OK);
        CHECK(bits_f32((uint32_t)out.regs.xmm[0][0]) == 3.75f);
        weft_sig_free(sig);
    }

    {
        weft_reg_entry *e = NULL;
        CHECK_RC(weft_registry_register_func(reg, (const void *)&host_echo,
                                             "host_echo", "pFp", &e),
                 WEFT_OK);
        CHECK_RC(weft_registry_set_bridge(reg, (const void *)&host_echo,
                                          "host_echo", (void *)0x103, 0),
                 WEFT_OK);
        token = atomic_load(&e->token);
        parse_ok("pFp", &sig);
        args[0] = val_int(0xCAFEBABEULL);
        CHECK_RC(build_guest_call(sig, args, NULL, 0, &gc), WEFT_OK);
        CHECK_RC(weft_bridge_dispatch_frame(reg, token, &gc.frame, &out, err,
                                            sizeof(err)),
                 WEFT_OK);
        CHECK(out.regs.rax == 0xCAFEBABEULL);
        weft_sig_free(sig);
    }

    /* Inout pointer: host writes guest memory visible in guest buffer. */
    {
        weft_reg_entry *e = NULL;
        CHECK_RC(weft_registry_register_func(reg, (const void *)&host_inout,
                                             "host_inout", "iFpi", &e),
                 WEFT_OK);
        CHECK_RC(weft_registry_set_bridge(reg, (const void *)&host_inout,
                                          "host_inout", (void *)0x104, 0),
                 WEFT_OK);
        token = atomic_load(&e->token);
        parse_ok("iFpi", &sig);
        args[0] = val_ptr(&guest_int);
        args[1] = val_int(7);
        CHECK_RC(build_guest_call(sig, args, NULL, 0, &gc), WEFT_OK);
        CHECK_RC(weft_bridge_dispatch_frame(reg, token, &gc.frame, &out, err,
                                            sizeof(err)),
                 WEFT_OK);
        CHECK((int)out.regs.rax == 57);
        CHECK(guest_int == 57);
        weft_sig_free(sig);
    }

    weft_registry_destroy(reg);
}

/* ---- 2. register spill on stack, mixed overflow, rollback ---- */

static void test_register_overflow(void)
{
    weft_registry *reg = NULL;
    weft_sig_parsed *sig = NULL;
    weft_reg_entry *e = NULL;
    test_guest_call gc;
    weft_bridge_frame out;
    weft_abi_value args[20];
    char err[256];
    uint32_t token;
    int i;

    CHECK_RC(weft_registry_create(&reg), WEFT_OK);
    if (reg == NULL)
        return;

    /* 10 integer args: 6 GPR + 4 stack. */
    CHECK_RC(weft_registry_register_func(reg, (const void *)&host_sum10,
                                         "host_sum10", "lFllllllllll", &e),
             WEFT_OK);
    CHECK_RC(weft_registry_set_bridge(reg, (const void *)&host_sum10,
                                      "host_sum10", (void *)0x200, 0),
             WEFT_OK);
    token = atomic_load(&e->token);
    parse_ok("lFllllllllll", &sig);
    for (i = 0; i < 10; i++)
        args[i] = val_int((uint64_t)(i + 1));
    CHECK_RC(build_guest_call(sig, args, NULL, 0, &gc), WEFT_OK);
    CHECK_RC(weft_bridge_dispatch_frame(reg, token, &gc.frame, &out, err,
                                        sizeof(err)),
             WEFT_OK);
    CHECK((long)out.regs.rax == 385);
    weft_sig_free(sig);

    /* 10 double args: 8 XMM + 2 stack. */
    CHECK_RC(weft_registry_register_func(reg, (const void *)&host_sum10d,
                                         "host_sum10d", "dFdddddddddd", &e),
             WEFT_OK);
    CHECK_RC(weft_registry_set_bridge(reg, (const void *)&host_sum10d,
                                      "host_sum10d", (void *)0x201, 0),
             WEFT_OK);
    token = atomic_load(&e->token);
    parse_ok("dFdddddddddd", &sig);
    for (i = 0; i < 10; i++)
        args[i] = val_f64((double)(i + 1));
    CHECK_RC(build_guest_call(sig, args, NULL, 0, &gc), WEFT_OK);
    CHECK_RC(weft_bridge_dispatch_frame(reg, token, &gc.frame, &out, err,
                                        sizeof(err)),
             WEFT_OK);
    CHECK(bits_f64(out.regs.xmm[0][0]) == 385.0);
    weft_sig_free(sig);

    /* Mixed 8 int + 10 double overflow. */
    CHECK_RC(weft_registry_register_func(reg, (const void *)&host_mixed,
                                         "host_mixed", "dFiiiiiiiidddddddddd",
                                         &e),
             WEFT_OK);
    CHECK_RC(weft_registry_set_bridge(reg, (const void *)&host_mixed,
                                      "host_mixed", (void *)0x202, 0),
             WEFT_OK);
    token = atomic_load(&e->token);
    parse_ok("dFiiiiiiiidddddddddd", &sig);
    for (i = 0; i < 8; i++)
        args[i] = val_int((uint64_t)(i + 1));
    for (i = 0; i < 10; i++)
        args[8 + i] = val_f64((double)(i + 1));
    CHECK_RC(build_guest_call(sig, args, NULL, 0, &gc), WEFT_OK);
    CHECK_RC(weft_bridge_dispatch_frame(reg, token, &gc.frame, &out, err,
                                        sizeof(err)),
             WEFT_OK);
    CHECK(bits_f64(out.regs.xmm[0][0]) == 91.0);
    weft_sig_free(sig);

    /* 6 int args exhaust GPRs; H{di} requiring INT+SSE spills whole to stack
     * (no partial register consumption) and return is SSE+INTEGER. */
    CHECK_RC(weft_registry_register_func(reg, (const void *)&host_after6,
                                         "host_after6", "H{dl}FiiiiiiH{dl}",
                                         &e),
             WEFT_OK);
    CHECK_RC(weft_registry_set_bridge(reg, (const void *)&host_after6,
                                      "host_after6", (void *)0x203, 0),
             WEFT_OK);
    token = atomic_load(&e->token);
    parse_ok("H{dl}FiiiiiiH{dl}", &sig);
    for (i = 0; i < 6; i++)
        args[i] = val_int((uint64_t)(i + 1));
    {
        struct S16Mix in = { 1.5, 700 };
        struct S16Mix expected = { 1.5 + 21.0, 800 };
        weft_abi_value ret;
        args[6] = val_mem(&in, sizeof(in));
        CHECK_RC(build_guest_call(sig, args, NULL, 0, &gc), WEFT_OK);
        CHECK_RC(weft_bridge_dispatch_frame(reg, token, &gc.frame, &out, err,
                                            sizeof(err)),
                 WEFT_OK);
        memset(&ret, 0, sizeof(ret));
        CHECK_RC(unpack_guest_return(sig, &out, NULL, 0, &ret), WEFT_OK);
        CHECK(ret.kind == WEFT_ABI_VALUE_MEMORY && ret.size == sizeof(struct S16Mix));
        /* Return H{dl}: eightbyte0 SSE -> xmm0, eightbyte1 INTEGER -> rax. */
        CHECK(bits_f64(out.regs.xmm[0][0]) == expected.d);
        CHECK(out.regs.rax == (uint64_t)expected.l);
    }
    weft_sig_free(sig);

    weft_registry_destroy(reg);
}

/* ---- 3. structs, nested/array/union, sret returns ---- */

static int dispatch_one(weft_registry *reg, const char *name,
                        const char *sigstr, const weft_abi_value *args,
                        void *sret_buf, size_t sret_size,
                        weft_bridge_frame *out, weft_sig_parsed **sig_out)
{
    const weft_reg_entry *ent = NULL;
    weft_sig_parsed *sig = NULL;
    test_guest_call gc;
    char err[256];
    uint32_t token;
    int rc;

    rc = weft_registry_find_by_name(reg, name, WEFT_REG_KIND_FUNC, &ent);
    if (rc != WEFT_OK)
        return rc;
    token = atomic_load(&ent->token);
    weft_registry_entry_release(ent);
    ent = NULL;
    if (parse_ok(sigstr, &sig) != WEFT_OK)
        return -999;
    rc = build_guest_call(sig, args, sret_buf, sret_size, &gc);
    if (rc != WEFT_OK) {
        weft_sig_free(sig);
        return rc;
    }
    err[0] = '\0';
    memset(out, 0, sizeof(*out));
    rc = weft_bridge_dispatch_frame(reg, token, &gc.frame, out, err,
                                    sizeof(err));
    if (rc != WEFT_OK)
        fprintf(stderr, "dispatch %s failed rc=%d err=%s\n", name, rc, err);
    if (sig_out != NULL)
        *sig_out = sig;
    else
        weft_sig_free(sig);
    return rc;
}

static void test_structs_and_sret(void)
{
    weft_registry *reg = NULL;
    weft_sig_parsed *sig = NULL;
    weft_bridge_frame out;
    weft_abi_value ret;
    char err[256];

    CHECK_RC(weft_registry_create(&reg), WEFT_OK);
    if (reg == NULL)
        return;

    /* 8B struct H{ii} -> one GPR; return in rax. */
    CHECK_RC(weft_hostfunc_register(reg, (const void *)&host_s8, "host_s8", "H{ii}FH{ii}", NULL),
             WEFT_OK);
    {
        struct S8 in = { 11, 22 };
        weft_abi_value args[1];
        args[0] = val_mem(&in, sizeof(in));
        CHECK_RC(dispatch_one(reg, "host_s8", "H{ii}FH{ii}", args, NULL, 0,
                              &out, &sig),
                 WEFT_OK);
        memset(&ret, 0, sizeof(ret));
        CHECK_RC(unpack_guest_return(sig, &out, NULL, 0, &ret), WEFT_OK);
        {
            struct S8 r;
            memcpy(&r, ret.bytes, sizeof(r));
            CHECK(r.a == 22 && r.b == 11);
        }
        weft_sig_free(sig);
    }

    /* 12B struct H{iii} -> two GPRs. */
    CHECK_RC(weft_hostfunc_register(reg, (const void *)&host_s12, "host_s12", "H{iii}FH{iii}", NULL),
             WEFT_OK);
    {
        struct S12 in = { 1, 2, 3 };
        weft_abi_value args[1];
        args[0] = val_mem(&in, sizeof(in));
        CHECK_RC(dispatch_one(reg, "host_s12", "H{iii}FH{iii}", args, NULL, 0,
                              &out, &sig),
                 WEFT_OK);
        memset(&ret, 0, sizeof(ret));
        CHECK_RC(unpack_guest_return(sig, &out, NULL, 0, &ret), WEFT_OK);
        {
            struct S12 r;
            memcpy(&r, ret.bytes, sizeof(r));
            CHECK(r.a == 2 && r.b == 4 && r.c == 6);
        }
        weft_sig_free(sig);
    }

    /* 16B SSE+SSE H{dd} and mixed H{dl} / H{ld}. */
    CHECK_RC(weft_hostfunc_register(reg, (const void *)&host_s16dd, "host_s16dd", "H{dd}FH{dd}", NULL),
             WEFT_OK);
    {
        struct S16DD in = { 2.5, 4.0 };
        weft_abi_value args[1];
        args[0] = val_mem(&in, sizeof(in));
        CHECK_RC(dispatch_one(reg, "host_s16dd", "H{dd}FH{dd}", args, NULL, 0,
                              &out, &sig),
                 WEFT_OK);
        CHECK(bits_f64(out.regs.xmm[0][0]) == 5.0);
        CHECK(bits_f64(out.regs.xmm[1][0]) == 12.0);
        weft_sig_free(sig);
    }

    CHECK_RC(weft_hostfunc_register(reg, (const void *)&host_s16mix, "host_s16mix", "H{dl}FH{dl}", NULL),
             WEFT_OK);
    {
        struct S16Mix in = { 10.25, 50 };
        weft_abi_value args[1];
        args[0] = val_mem(&in, sizeof(in));
        CHECK_RC(dispatch_one(reg, "host_s16mix", "H{dl}FH{dl}", args, NULL, 0,
                              &out, &sig),
                 WEFT_OK);
        memset(&ret, 0, sizeof(ret));
        CHECK_RC(unpack_guest_return(sig, &out, NULL, 0, &ret), WEFT_OK);
        {
            struct S16Mix r;
            memcpy(&r, ret.bytes, sizeof(r));
            CHECK(r.d == 10.75 && r.l == 43);
        }
        weft_sig_free(sig);
    }

    /* 24B/32B structs: stack args, hidden sret guest memory, rax=sret ptr. */
    CHECK_RC(weft_hostfunc_register(reg, (const void *)&host_s24, "host_s24", "H{lll}FH{lll}", NULL),
             WEFT_OK);
    {
        struct S24 in = { 100, 200, 300 };
        struct S24 guest_ret;
        weft_abi_value args[1];
        memset(&guest_ret, 0, sizeof(guest_ret));
        args[0] = val_mem(&in, sizeof(in));
        /* Reserve a fake sret pointer through pack; use real guest buffer. */
        CHECK_RC(weft_registry_find_by_name(reg, "host_s24", WEFT_REG_KIND_FUNC,
                                            NULL),
                 WEFT_ERR_INVALID);
        CHECK_RC(dispatch_one(reg, "host_s24", "H{lll}FH{lll}", args,
                              &guest_ret, sizeof(guest_ret), &out, &sig),
                 WEFT_OK);
        CHECK(out.regs.rax == (uint64_t)(uintptr_t)&guest_ret);
        CHECK(guest_ret.a == 101 && guest_ret.b == 202 && guest_ret.c == 303);
        memset(&ret, 0, sizeof(ret));
        CHECK_RC(unpack_guest_return(sig, &out, &guest_ret, sizeof(guest_ret),
                                     &ret),
                 WEFT_OK);
        CHECK(ret.kind == WEFT_ABI_VALUE_MEMORY &&
              ret.ptr == (const void *)&guest_ret);
        weft_sig_free(sig);
    }

    CHECK_RC(weft_hostfunc_register(reg, (const void *)&host_s32, "host_s32", "H{dddd}FH{dddd}", NULL),
             WEFT_OK);
    {
        struct S32 in = { 1.0, 2.0, 3.0, 4.0 };
        struct S32 guest_ret;
        weft_abi_value args[1];
        memset(&guest_ret, 0, sizeof(guest_ret));
        args[0] = val_mem(&in, sizeof(in));
        CHECK_RC(dispatch_one(reg, "host_s32", "H{dddd}FH{dddd}", args,
                              &guest_ret, sizeof(guest_ret), &out, &sig),
                 WEFT_OK);
        CHECK(out.regs.rax == (uint64_t)(uintptr_t)&guest_ret);
        CHECK(guest_ret.a == 2.0 && guest_ret.b == 4.0 &&
              guest_ret.c == 6.0 && guest_ret.d == 8.0);
        weft_sig_free(sig);
    }

    /* Nested struct, array-in-struct, 4B/8B unions. */
    CHECK_RC(weft_hostfunc_register(reg, (const void *)&host_nested, "host_nested", "iFH{H{ii}s}", NULL),
             WEFT_OK);
    {
        struct Nested in;
        weft_abi_value args[1];
        in.inner.a = 3;
        in.inner.b = 4;
        in.c = 5;
        args[0] = val_mem(&in, sizeof(in));
        CHECK_RC(dispatch_one(reg, "host_nested", "iFH{H{ii}s}", args, NULL, 0,
                              &out, &sig),
                 WEFT_OK);
        CHECK((int)out.regs.rax == 3 + 40 + 500);
        weft_sig_free(sig);
    }

    CHECK_RC(weft_hostfunc_register(reg, (const void *)&host_arr, "host_arr", "iFH{i3}", NULL),
             WEFT_OK);
    {
        struct Arr in = { { 7, 8, 9 } };
        weft_abi_value args[1];
        args[0] = val_mem(&in, sizeof(in));
        CHECK_RC(dispatch_one(reg, "host_arr", "iFH{i3}", args, NULL, 0, &out,
                              &sig),
                 WEFT_OK);
        CHECK((int)out.regs.rax == 7 + 80 + 900);
        weft_sig_free(sig);
    }

    CHECK_RC(weft_hostfunc_register(reg, (const void *)&host_u4, "host_u4", "iFU{if}", NULL),
             WEFT_OK);
    {
        union U4 in;
        weft_abi_value args[1];
        in.i = 0x12345678;
        args[0] = val_mem(&in, sizeof(in));
        CHECK_RC(dispatch_one(reg, "host_u4", "iFU{if}", args, NULL, 0, &out,
                              &sig),
                 WEFT_OK);
        CHECK((int)out.regs.rax == 0x12345678);
        weft_sig_free(sig);
    }

    CHECK_RC(weft_hostfunc_register(reg, (const void *)&host_u8, "host_u8", "lFU{ld}", NULL),
             WEFT_OK);
    {
        union U8 in;
        weft_abi_value args[1];
        memset(&in, 0, sizeof(in));
        in.l = 0x1122334455667788LL;
        args[0] = val_mem(&in, sizeof(in));
        CHECK_RC(dispatch_one(reg, "host_u8", "lFU{ld}", args, NULL, 0, &out,
                              &sig),
                 WEFT_OK);
        CHECK((long)out.regs.rax == 0x1122334455667788LL);
        weft_sig_free(sig);
    }

    (void)err;
    weft_registry_destroy(reg);
}

/* ---- 4. long double (x87 stack param + x87 return) ---- */

static void test_long_double(void)
{
    weft_registry *reg = NULL;
    weft_sig_parsed *sig = NULL;
    weft_bridge_frame out;
    weft_abi_value args[2];
    char err[256];
    uint32_t token;
    const weft_reg_entry *ent = NULL;

    CHECK_RC(weft_registry_create(&reg), WEFT_OK);
    if (reg == NULL)
        return;
    CHECK_RC(weft_hostfunc_register(reg, (const void *)&host_ld_add,
                                    "host_ld_add", "DFDD", &ent),
             WEFT_OK);
    token = atomic_load(&ent->token);
    parse_ok("DFDD", &sig);
    args[0] = val_ld(1.5L);
    args[1] = val_ld(2.25L);
    {
        test_guest_call gc;
        CHECK_RC(build_guest_call(sig, args, NULL, 0, &gc), WEFT_OK);
        CHECK_RC(weft_bridge_dispatch_frame(reg, token, &gc.frame, &out, err,
                                            sizeof(err)),
                 WEFT_OK);
        CHECK(ld_from_x87(out.x87_ret) == 3.75L);
    }
    weft_sig_free(sig);

    /* Extended precision: 1 + 2^-60 exact through x87 <-> binary128. */
    CHECK_RC(weft_hostfunc_register(reg, (const void *)&host_ld_inc,
                                    "host_ld_inc", "DFD", &ent),
             WEFT_OK);
    token = atomic_load(&ent->token);
    parse_ok("DFD", &sig);
    {
        long double tiny = 1.0L / 1152921504606846976.0L; /* 2^-60 */
        long double expected = 1.0L + tiny;
        test_guest_call gc;
        args[0] = val_ld(tiny);
        CHECK_RC(build_guest_call(sig, args, NULL, 0, &gc), WEFT_OK);
        CHECK_RC(weft_bridge_dispatch_frame(reg, token, &gc.frame, &out, err,
                                            sizeof(err)),
                 WEFT_OK);
        CHECK(ld_from_x87(out.x87_ret) == expected);
        weft_sig_free(sig);
    }

    weft_registry_destroy(reg);
}

/* ---- 5. custom memory ops (fake guest stack + sret addresses) ---- */

typedef struct mem_region {
    uint64_t base;
    unsigned char *host;
    size_t size;
} mem_region;

typedef struct fake_mem {
    mem_region regions[2];
    int count;
} fake_mem;

static int fake_mem_read(void *user, uint64_t addr, void *dst, size_t len)
{
    fake_mem *m = (fake_mem *)user;
    int i;
    for (i = 0; i < m->count; i++) {
        mem_region *r = &m->regions[i];
        if (addr >= r->base && addr - r->base <= r->size &&
            len <= r->size - (size_t)(addr - r->base)) {
            memcpy(dst, r->host + (addr - r->base), len);
            return 0;
        }
    }
    return -1;
}

static int fake_mem_write(void *user, uint64_t addr, const void *src,
                          size_t len)
{
    fake_mem *m = (fake_mem *)user;
    int i;
    for (i = 0; i < m->count; i++) {
        mem_region *r = &m->regions[i];
        if (addr >= r->base && addr - r->base <= r->size &&
            len <= r->size - (size_t)(addr - r->base)) {
            memcpy(r->host + (addr - r->base), src, len);
            return 0;
        }
    }
    return -1;
}

static void test_custom_mem_ops(void)
{
    weft_registry *reg = NULL;
    const weft_reg_entry *ent = NULL;
    weft_sig_parsed *sig = NULL;
    weft_bridge_frame in;
    weft_bridge_frame out;
    weft_abi_value args[8];
    char err[256];
    uint32_t token;
    int i;
    const uint64_t fake_stack_base = 0x7fff12340000ULL;
    const uint64_t fake_sret_addr = 0x7fff12350000ULL;

    CHECK_RC(weft_registry_create(&reg), WEFT_OK);
    if (reg == NULL)
        return;
    CHECK_RC(weft_hostfunc_register(reg, (const void *)&host_sum8,
                                    "host_sum8", "iFiiiiiiii", &ent),
             WEFT_OK);
    token = atomic_load(&ent->token);
    parse_ok("iFiiiiiiii", &sig);
    for (i = 0; i < 8; i++)
        args[i] = val_int((uint64_t)(i + 1));
    {
        test_guest_call gc;
        unsigned char stack_copy[256];
        fake_mem mem;
        memset(&mem, 0, sizeof(mem));
        memset(stack_copy, 0, sizeof(stack_copy));
        CHECK_RC(build_guest_call(sig, args, NULL, 0, &gc), WEFT_OK);
        CHECK(gc.packed.stack_used > 0 && gc.packed.stack_used <= sizeof(stack_copy));
        memcpy(stack_copy, gc.packed.stack, gc.packed.stack_used);
        mem.regions[0].base = fake_stack_base;
        mem.regions[0].host = stack_copy;
        mem.regions[0].size = sizeof(stack_copy);
        mem.count = 1;

        in = gc.frame;
        in.regs.rsp = fake_stack_base - 8; /* rsp+8 == fake_stack_base */
        in.mem.user = &mem;
        in.mem.read = fake_mem_read;
        in.mem.write = fake_mem_write;
        memset(&out, 0, sizeof(out));
        CHECK_RC(weft_bridge_dispatch_frame(reg, token, &in, &out, err,
                                            sizeof(err)),
                 WEFT_OK);
        CHECK((int)out.regs.rax == 204); /* sum i*(i+1) for i=0..7? 1*1..8*8=204 */
    }
    weft_sig_free(sig);

    /* sret writeback through mem ops mapping. */
    CHECK_RC(weft_hostfunc_register(reg, (const void *)&host_s24,
                                    "host_s24_mem", "H{lll}FH{lll}", &ent),
             WEFT_OK);
    token = atomic_load(&ent->token);
    parse_ok("H{lll}FH{lll}", &sig);
    {
        struct S24 in_s = { 10, 20, 30 };
        struct S24 guest_ret;
        test_guest_call gc;
        unsigned char stack_copy[512];
        fake_mem mem;
        weft_abi_value *unpacked = NULL;
        size_t unpacked_count = 0;
        uint64_t sret_addr = 0;
        args[0] = val_mem(&in_s, sizeof(in_s));
        memset(&guest_ret, 0, sizeof(guest_ret));
        memset(&mem, 0, sizeof(mem));
        memset(stack_copy, 0, sizeof(stack_copy));
        CHECK_RC(build_guest_call(sig, args, (void *)(uintptr_t)fake_sret_addr,
                                  sizeof(guest_ret), &gc),
                 WEFT_OK);
        CHECK(gc.packed.stack_used > 0 &&
              gc.packed.stack_used <= sizeof(stack_copy));
        memcpy(stack_copy, gc.packed.stack, gc.packed.stack_used);
        mem.regions[0].base = fake_stack_base;
        mem.regions[0].host = stack_copy;
        mem.regions[0].size = sizeof(stack_copy);
        mem.regions[1].base = fake_sret_addr;
        mem.regions[1].host = (unsigned char *)&guest_ret;
        mem.regions[1].size = sizeof(guest_ret);
        mem.count = 2;

        in = gc.frame;
        in.regs.rsp = fake_stack_base - 8;
        in.mem.user = &mem;
        in.mem.read = fake_mem_read;
        in.mem.write = fake_mem_write;

        /* Also directly exercise unpack_args for the hidden sret capture. */
        CHECK_RC(weft_bridge_unpack_args(sig, &in, &unpacked, &unpacked_count,
                                         &sret_addr, err, sizeof(err)),
                 WEFT_OK);
        CHECK(unpacked_count == 1 && sret_addr == fake_sret_addr);
        weft_bridge_values_free(unpacked, unpacked_count);

        memset(&out, 0, sizeof(out));
        CHECK_RC(weft_bridge_dispatch_frame(reg, token, &in, &out, err,
                                            sizeof(err)),
                 WEFT_OK);
        CHECK(out.regs.rax == fake_sret_addr);
        CHECK(guest_ret.a == 11 && guest_ret.b == 22 && guest_ret.c == 33);
    }
    weft_sig_free(sig);

    weft_registry_destroy(reg);
}

/* ---- 6. error paths ---- */

static void test_errors(void)
{
    weft_registry *reg = NULL;
    const weft_reg_entry *ent = NULL;
    const weft_reg_entry *data_ent = NULL;
    weft_sig_parsed *sig = NULL;
    test_guest_call gc;
    weft_bridge_frame out;
    weft_abi_value args[4];
    char err[256];
    uint32_t token;
    static int data_var = 3;

    CHECK_RC(weft_registry_create(&reg), WEFT_OK);
    if (reg == NULL)
        return;

    /* NULL / invalid arguments. */
    parse_ok("iFiii", &sig);
    args[0] = val_int(1);
    args[1] = val_int(2);
    args[2] = val_int(3);
    CHECK_RC(build_guest_call(sig, args, NULL, 0, &gc), WEFT_OK);
    CHECK_RC(weft_bridge_call_direct(NULL, sig, NULL, &gc.frame, &out, err,
                                     sizeof(err)),
             WEFT_ERR_INVALID);
    CHECK_RC(weft_bridge_call_direct((const void *)&host_add3, NULL, NULL,
                                     &gc.frame, &out, err, sizeof(err)),
             WEFT_ERR_INVALID);
    CHECK_RC(weft_bridge_call_direct((const void *)&host_add3, sig, NULL, NULL,
                                     &out, err, sizeof(err)),
             WEFT_ERR_INVALID);
    CHECK_RC(weft_bridge_call_direct((const void *)&host_add3, sig, NULL,
                                     &gc.frame, NULL, err, sizeof(err)),
             WEFT_ERR_INVALID);
    weft_sig_free(sig);

    /* Invalid signature and NULL entry registration errors via hostfunc.c. */
    CHECK_RC(weft_hostfunc_register(reg, (const void *)&host_add3, "bad",
                                    "iF!", NULL),
             WEFT_ERR_SIGNATURE);
    CHECK_RC(weft_hostfunc_register(reg, NULL, "bad", "vFv", NULL),
             WEFT_ERR_INVALID);
    CHECK_RC(weft_hostfunc_find_by_name(reg, "bad", WEFT_REG_KIND_ANY, &ent),
             WEFT_ERR_NOT_FOUND);

    /* Unsupported union >8B rejected by stub (no host call, no crash). */
    g_unexpected_calls = 0;
    parse_ok("vFU{d2}", &sig);
    {
        struct S16DD dummy_union = { 1.0, 2.0 };
        args[0] = val_mem(&dummy_union, sizeof(dummy_union));
        CHECK_RC(build_guest_call(sig, args, NULL, 0, &gc), WEFT_OK);
    }
    CHECK(weft_bridge_call_direct((const void *)&host_unexpected, sig, NULL,
                                  &gc.frame, &out, err, sizeof(err)) < 0);
    CHECK(g_unexpected_calls == 0);
    weft_sig_free(sig);

    /* Unknown token. */
    err[0] = '\0';
    CHECK_RC(weft_bridge_dispatch(reg, 99999, &gc.frame.regs, &out.regs, err,
                                  sizeof(err)),
             WEFT_ERR_NOT_FOUND);
    CHECK(err[0] != '\0');
    CHECK_RC(weft_bridge_dispatch(reg, 0, &gc.frame.regs, &out.regs, err,
                                  sizeof(err)),
             WEFT_ERR_INVALID);

    /* Register, dispatch OK, unregister, then dispatch tombstoned token. */
    CHECK_RC(weft_hostfunc_register(reg, (const void *)&host_add3, "gone",
                                    "iFiii", &ent),
             WEFT_OK);
    token = atomic_load(&ent->token);
    args[0] = val_int(1);
    args[1] = val_int(2);
    args[2] = val_int(3);
    parse_ok("iFiii", &sig);
    CHECK_RC(build_guest_call(sig, args, NULL, 0, &gc), WEFT_OK);
    CHECK_RC(weft_bridge_dispatch_frame(reg, token, &gc.frame, &out, err,
                                        sizeof(err)),
             WEFT_OK);
    CHECK((int)out.regs.rax == 321);
    CHECK_RC(weft_hostfunc_find_by_token(reg, token, &ent), WEFT_OK);
    CHECK_RC(weft_hostfunc_unregister(reg, (const void *)&host_add3, "gone"),
             WEFT_OK);
    CHECK(weft_registry_entry_is_valid(ent) == 0);
    weft_registry_entry_release(ent);
    ent = NULL;
    err[0] = '\0';
    CHECK_RC(weft_bridge_dispatch_frame(reg, token, &gc.frame, &out, err,
                                        sizeof(err)),
             WEFT_ERR_NOT_FOUND);
    CHECK(err[0] != '\0');
    /* Name lookup fails after unregister. */
    CHECK_RC(weft_hostfunc_find_by_name(reg, "gone", WEFT_REG_KIND_FUNC, &ent),
             WEFT_ERR_NOT_FOUND);
    weft_sig_free(sig);

    /* Hostdata is non-callable even if bridged with a token. */
    {
        weft_reg_entry *data_e = NULL;
        CHECK_RC(weft_registry_register_hostdata(reg, &data_var, "data_var",
                                                 &data_e),
                 WEFT_OK);
        data_ent = data_e;
    }
    CHECK_RC(weft_registry_set_bridge(reg, &data_var, "data_var",
                                      (void *)0x500, 0),
             WEFT_OK);
    token = atomic_load(&data_ent->token);
    parse_ok("vFv", &sig);
    CHECK_RC(build_guest_call(sig, NULL, NULL, 0, &gc), WEFT_OK);
    err[0] = '\0';
    CHECK_RC(weft_bridge_dispatch_frame(reg, token, &gc.frame, &out, err,
                                        sizeof(err)),
             WEFT_ERR_CONFLICT);
    CHECK(err[0] != '\0');
    weft_sig_free(sig);

    /* Vaargs policy path is explicitly deferred to 4.4 (safe UNSUPPORTED). */
    CHECK_RC(weft_hostfunc_register_with_vaargs_policy(
                 reg, (const void *)&host_fmt, "va_policy_only", "iFppV",
                 WEFT_VAARGS_NULL_TERMINATED, 'p', 1, &ent),
             WEFT_OK);
    token = atomic_load(&ent->token);
    parse_ok("iFppV", &sig);
    args[0] = val_ptr("A");
    args[1] = val_ptr(NULL);
    CHECK_RC(build_guest_call(sig, args, NULL, 0, &gc), WEFT_OK);
    err[0] = '\0';
    CHECK_RC(weft_bridge_dispatch_frame(reg, token, &gc.frame, &out, err,
                                        sizeof(err)),
             WEFT_ERR_UNSUPPORTED);
    CHECK(err[0] != '\0');
    weft_sig_free(sig);

    /* Explicit bridge registration + bind helper. */
    {
        const weft_reg_entry *be = NULL;
        CHECK_RC(weft_hostfunc_register_bridge(reg, (const void *)&host_add3,
                                               "explicit", "iFiii",
                                               (void *)0x777, 900, &be),
                 WEFT_OK);
        CHECK(be != NULL);
        CHECK(atomic_load(&be->token) == 900);
        CHECK(atomic_load(&be->guest_bridge) == (void *)0x777);
        CHECK_RC(weft_hostfunc_bind_bridge(reg, (const void *)&host_add3,
                                           "explicit", (void *)0x778, 901),
                 WEFT_ERR_CONFLICT);
        CHECK_RC(weft_hostfunc_register_bridge(reg, (const void *)&host_fadd,
                                               "nobridge", "fFff", NULL, 0,
                                               &be),
                 WEFT_OK);
        CHECK(be != NULL && atomic_load(&be->token) == 0);
        CHECK_RC(weft_hostfunc_bind_bridge(reg, (const void *)&host_fadd,
                                           "nobridge", (void *)0x888, 0),
                 WEFT_OK);
        CHECK(atomic_load(&be->token) > 900);
        CHECK(atomic_load(&be->guest_bridge) == (void *)0x888);
    }

    weft_registry_destroy(reg);
}

/* ---- 7. variadic runtime-signature callbacks ---- */

static void test_varargs_runtime_callback(void)
{
    weft_registry *reg = NULL;
    const weft_reg_entry *ent = NULL;
    weft_sig_parsed *sig = NULL;
    test_guest_call gc;
    weft_bridge_frame out;
    weft_abi_value args[12];
    char err[256];
    uint32_t token;
    int i;

    CHECK_RC(weft_registry_create(&reg), WEFT_OK);
    if (reg == NULL)
        return;

    /* with_callback: iFiiV + runtime vFiii */
    CHECK_RC(weft_hostfunc_register_with_callback(
                 reg, (const void *)&host_rt3, "host_rt3", "iFiiV",
                 (const void *)&runtime_cb3, "vFpp", &ent),
             WEFT_OK);
    CHECK(ent != NULL && ent->callback_mode == WEFT_REG_CALLBACK_SIGNATURE);
    token = atomic_load(&ent->token);
    parse_ok("iFiiiii", &sig); /* complete arg list used by guest to pack */
    args[0] = val_int(1);
    args[1] = val_int(2);
    args[2] = val_int(3);
    args[3] = val_int(4);
    args[4] = val_int(5);
    CHECK_RC(build_guest_call(sig, args, NULL, 0, &gc), WEFT_OK);
    memset(&out, 0, sizeof(out));
    err[0] = '\0';
    CHECK_RC(weft_bridge_dispatch_frame(reg, token, &gc.frame, &out, err,
                                        sizeof(err)),
             WEFT_OK);
    CHECK((int)out.regs.rax == 5435);
    weft_sig_free(sig);

    /* with_callback overflow: 8 runtime ints + 2 fixed => 10 int args. */
    CHECK_RC(weft_hostfunc_register_with_callback(
                 reg, (const void *)&host_rt8, "host_rt8", "iFiiV",
                 (const void *)&runtime_cb8, "vFpp", &ent),
             WEFT_OK);
    token = atomic_load(&ent->token);
    parse_ok("iFiiiiiiiiii", &sig);
    args[0] = val_int(1);
    args[1] = val_int(2);
    for (i = 1; i <= 8; i++)
        args[1 + i] = val_int((uint64_t)i);
    CHECK_RC(build_guest_call(sig, args, NULL, 0, &gc), WEFT_OK);
    CHECK_RC(weft_bridge_dispatch_frame(reg, token, &gc.frame, &out, err,
                                        sizeof(err)),
             WEFT_OK);
    CHECK((int)out.regs.rax == 209);
    weft_sig_free(sig);

    /* with_callback_arg: iFpV fixed arg index 0 supplies ctx pointer. */
    CHECK_RC(weft_hostfunc_register_with_callback_arg(
                 reg, (const void *)&host_fmt, "host_fmt", "iFpV",
                 (const void *)&runtime_cb_arg, "vFpp", 0, &ent),
             WEFT_OK);
    token = atomic_load(&ent->token);
    parse_ok("iFpii", &sig);
    args[0] = val_ptr("ABC");
    args[1] = val_int(4);
    args[2] = val_int(5);
    CHECK_RC(build_guest_call(sig, args, NULL, 0, &gc), WEFT_OK);
    CHECK_RC(weft_bridge_dispatch_frame(reg, token, &gc.frame, &out, err,
                                        sizeof(err)),
             WEFT_OK);
    CHECK((int)out.regs.rax == 543);
    weft_sig_free(sig);

    /* Bad runtime callback output signature fails safely with diagnostic. */
    {
        CHECK_RC(weft_hostfunc_register_with_callback(
                     reg, (const void *)&host_rt3, "host_rt3_bad", "iFiiV",
                     (const void *)&bad_cb, "vFpp", &ent),
                 WEFT_OK);
        token = atomic_load(&ent->token);
        parse_ok("iFiiiii", &sig);
        args[0] = val_int(1);
        args[1] = val_int(2);
        args[2] = val_int(3);
        args[3] = val_int(4);
        args[4] = val_int(5);
        CHECK_RC(build_guest_call(sig, args, NULL, 0, &gc), WEFT_OK);
        err[0] = '\0';
        CHECK(weft_bridge_dispatch_frame(reg, token, &gc.frame, &out, err,
                                         sizeof(err)) < 0);
        CHECK(err[0] != '\0');
        weft_sig_free(sig);
    }

    weft_registry_destroy(reg);
}

/* ---- 8. reentrancy and multithreading ---- */

static weft_registry *g_reenter_reg = NULL;
static uint32_t g_reenter_token = 0;

static int host_reenter(int depth, int x)
{
    weft_sig_parsed *sig = NULL;
    char err[256];
    weft_abi_value args[2];
    test_guest_call gc;
    weft_bridge_frame out;
    int rc;
    int result;

    if (depth <= 0)
        return x;
    err[0] = '\0';
    if (weft_sig_parse("iFii", &sig, err, sizeof(err)) != WEFT_OK)
        return -1000;
    args[0] = val_int((uint64_t)(depth - 1));
    args[1] = val_int((uint64_t)(x + 1));
    if (build_guest_call(sig, args, NULL, 0, &gc) != WEFT_OK) {
        weft_sig_free(sig);
        return -1001;
    }
    memset(&out, 0, sizeof(out));
    rc = weft_bridge_dispatch_frame(g_reenter_reg, g_reenter_token, &gc.frame,
                                    &out, err, sizeof(err));
    weft_sig_free(sig);
    if (rc != WEFT_OK)
        return -2000 + rc;
    result = (int)out.regs.rax + 1;
    return result;
}

static void test_reentrancy(void)
{
    weft_registry *reg = NULL;
    const weft_reg_entry *ent = NULL;
    weft_sig_parsed *sig = NULL;
    test_guest_call gc;
    weft_bridge_frame out;
    weft_abi_value args[2];
    char err[256];

    CHECK_RC(weft_registry_create(&reg), WEFT_OK);
    if (reg == NULL)
        return;
    CHECK_RC(weft_hostfunc_register(reg, (const void *)&host_reenter, "reenter",
                                    "iFii", &ent),
             WEFT_OK);
    g_reenter_reg = reg;
    g_reenter_token = atomic_load(&ent->token);
    parse_ok("iFii", &sig);
    args[0] = val_int(3);
    args[1] = val_int(10);
    CHECK_RC(build_guest_call(sig, args, NULL, 0, &gc), WEFT_OK);
    CHECK_RC(weft_bridge_dispatch_frame(reg, g_reenter_token, &gc.frame, &out,
                                        err, sizeof(err)),
             WEFT_OK);
    /* depth 3..0 with x incrementing: 13 + 3 = 16. */
    CHECK((int)out.regs.rax == 16);
    weft_sig_free(sig);
    g_reenter_reg = NULL;
    g_reenter_token = 0;
    weft_registry_destroy(reg);
}

#define MT_THREADS 8
#define MT_ITERS   400

static long host_mt(long a, int b, double c)
{
    return a + (long)b * 3 + (long)(c * 2.0);
}

typedef struct mt_arg {
    weft_registry *reg;
    uint32_t token;
    weft_sig_parsed *sig;
    int tid;
    int errors;
} mt_arg;

static void *mt_worker(void *p)
{
    mt_arg *a = (mt_arg *)p;
    int i;
    for (i = 0; i < MT_ITERS; i++) {
        weft_abi_value args[3];
        test_guest_call gc;
        weft_bridge_frame out;
        char err[256];
        long av = (long)a->tid * 1000 + i;
        int bv = i;
        double cv = 5.0;
        long expected = av + (long)bv * 3 + 10;
        args[0] = val_int((uint64_t)av);
        args[1] = val_int((uint64_t)(uint32_t)bv);
        args[2] = val_f64(cv);
        if (build_guest_call(a->sig, args, NULL, 0, &gc) != WEFT_OK) {
            a->errors++;
            continue;
        }
        memset(&out, 0, sizeof(out));
        err[0] = '\0';
        if (weft_bridge_dispatch_frame(a->reg, a->token, &gc.frame, &out,
                                       err, sizeof(err)) != WEFT_OK ||
            (long)out.regs.rax != expected) {
            a->errors++;
        }
    }
    return NULL;
}

static void test_multithread(void)
{
    weft_registry *reg = NULL;
    const weft_reg_entry *ent = NULL;
    pthread_t threads[MT_THREADS];
    mt_arg args[MT_THREADS];
    weft_sig_parsed *sig = NULL;
    uint32_t token;
    int i;
    int total_errors = 0;

    CHECK_RC(weft_registry_create(&reg), WEFT_OK);
    if (reg == NULL)
        return;
    CHECK_RC(weft_hostfunc_register(reg, (const void *)&host_mt, "host_mt",
                                    "lFlid", &ent),
             WEFT_OK);
    token = atomic_load(&ent->token);
    parse_ok("lFlid", &sig);

    for (i = 0; i < MT_THREADS; i++) {
        args[i].reg = reg;
        args[i].token = token;
        args[i].sig = sig;
        args[i].tid = i;
        args[i].errors = 0;
        pthread_create(&threads[i], NULL, mt_worker, &args[i]);
    }
    for (i = 0; i < MT_THREADS; i++) {
        pthread_join(threads[i], NULL);
        total_errors += args[i].errors;
    }
    CHECK(total_errors == 0);
    weft_sig_free(sig);
    weft_registry_destroy(reg);
}

/* ---- 9. registry lifecycle interaction ---- */

static void test_lifecycle_reuse(void)
{
    weft_registry *reg = NULL;
    const weft_reg_entry *ent = NULL;
    weft_sig_parsed *sig = NULL;
    test_guest_call gc;
    weft_bridge_frame out;
    weft_abi_value args[3];
    char err[256];
    uint32_t token;

    CHECK_RC(weft_registry_create(&reg), WEFT_OK);
    if (reg == NULL)
        return;
    CHECK_RC(weft_hostfunc_register(reg, (const void *)&host_add3, "add",
                                    "iFiii", &ent),
             WEFT_OK);
    token = atomic_load(&ent->token);
    parse_ok("iFiii", &sig);
    args[0] = val_int(1);
    args[1] = val_int(2);
    args[2] = val_int(3);
    CHECK_RC(build_guest_call(sig, args, NULL, 0, &gc), WEFT_OK);
    CHECK_RC(weft_bridge_dispatch(reg, token, &gc.frame.regs, &out.regs, err,
                                  sizeof(err)),
             WEFT_OK);
    CHECK((int)out.regs.rax == 321);

    /* Clear invalidates everything; registry is reusable with new token. */
    CHECK_RC(weft_registry_clear(reg), WEFT_OK);
    CHECK_RC(weft_bridge_dispatch_frame(reg, token, &gc.frame, &out, err,
                                        sizeof(err)),
             WEFT_ERR_NOT_FOUND);
    CHECK_RC(weft_hostfunc_register(reg, (const void *)&host_add3, "add",
                                    "iFiii", &ent),
             WEFT_OK);
    token = atomic_load(&ent->token);
    CHECK_RC(weft_bridge_dispatch_frame(reg, token, &gc.frame, &out, err,
                                        sizeof(err)),
             WEFT_OK);
    CHECK((int)out.regs.rax == 321);
    weft_sig_free(sig);

    weft_registry_destroy(reg);
}


/* ---- Task 3.2 red contract (ABI-08): runtime callback tail 'V' rejected --- */

static int g_tail_v_host_calls;
static int g_tail_v_sig_calls;

static int host_tail_v(int a, int b, int c, int d, int e)
{
    g_tail_v_host_calls++;
    return a + b + c + d + e;
}

static void cb_tail_v_sig(void *ctx, char *out_sig)
{
    (void)ctx;
    g_tail_v_sig_calls++;
    strcpy(out_sig, "iFiiV");
}

static void test_runtime_signature_tail_v_rejected_direct(void)
{
    weft_registry *reg = NULL;
    const weft_reg_entry *ent = NULL;
    weft_sig_parsed *fixed = NULL;
    unsigned char stack_mem[8192] __attribute__((aligned(16)));
    weft_x64_call_frame packed;
    weft_bridge_frame out;
    weft_abi_value fixed_args[2];
    weft_sig_type var_types[2];
    weft_abi_value var_vals[2];
    char err[256];
    int rc;
    int i;

    CHECK_RC(weft_registry_create(&reg), WEFT_OK);
    if (reg == NULL)
        return;
    CHECK_RC(weft_hostfunc_register_with_callback(
                 reg, (const void *)&host_tail_v, "tail_v_hook", "iFiiV",
                 (const void *)&cb_tail_v_sig, "vFpp", &ent),
             WEFT_OK);
    if (ent == NULL)
        return;
    parse_ok("iFiiV", &fixed);
    memset(&packed, 0, sizeof(packed));
    packed.stack = stack_mem + 16;
    packed.stack_size = sizeof(stack_mem) - 16;
    fixed_args[0] = val_int(1);
    fixed_args[1] = val_int(2);
    memset(var_types, 0, sizeof(var_types));
    var_types[0].kind = WEFT_SIG_I32;
    var_types[0].array_count = 1;
    var_types[1].kind = WEFT_SIG_I32;
    var_types[1].array_count = 1;
    var_vals[0] = val_int(3);
    var_vals[1] = val_int(4);
    err[0] = '\0';
    rc = weft_va_build_call_frame(fixed, fixed_args, var_types, var_vals, 2,
                                  NULL, 0, &packed, err, sizeof(err));
    CHECK_RC(rc, WEFT_OK);
    memset(&out, 0, sizeof(out));
    out.regs.rdi = packed.iregs[0];
    out.regs.rsi = packed.iregs[1];
    out.regs.rdx = packed.iregs[2];
    out.regs.rcx = packed.iregs[3];
    out.regs.r8 = packed.iregs[4];
    out.regs.r9 = packed.iregs[5];
    for (i = 0; i < 8; i++) {
        out.regs.xmm[i][0] = packed.xmm[i][0];
        out.regs.xmm[i][1] = packed.xmm[i][1];
    }
    out.regs.rsp = (uint64_t)(uintptr_t)(stack_mem + 8);
    {
        weft_bridge_frame in = out;
        memset(&out, 0, sizeof(out));
        g_tail_v_host_calls = 0;
        g_tail_v_sig_calls = 0;
        rc = weft_bridge_call_direct((const void *)&host_tail_v,
                                     ent->parsed, ent, &in, &out, err,
                                     sizeof(err));
        CHECK(rc != WEFT_OK);
        if (rc == WEFT_OK)
            fprintf(stderr,
                    "RED 3.2 ABI-08: direct bridge accepted runtime signature "
                    "\"iFiiV\" with trailing V (host calls=%d)\n",
                    g_tail_v_host_calls);
        CHECK(g_tail_v_host_calls == 0);
    }
    weft_sig_free(fixed);
    weft_registry_destroy(reg);
}

/* ======================================================================
 * 10. Real libweft-engine integration (task 4.5, production callback bridge)
 *
 * The unit test executable links weft_core only and never libweft-engine.so
 * directly. The integration section dlopen()s the real engine (SKIP with a
 * clear reason if it is not built), compiles a tiny x86_64 guest fixture with
 * zig in /tmp, and exercises the production engine bridge path under both
 * interpreter and dynarec:
 *   - scalar fallback without a dispatcher (iFi/iFii/dFd/dFdd),
 *   - cache reuse/conflict/unsupported signature/token conflict/dlerror,
 *   - injected dispatcher hook driven by Weft 4.2/4.4 dispatchers:
 *     struct arg/return, double + inout pointer, variadic metadata,
 *   - tombstone/old-pointer safe failure and same-entry reactivation,
 *   - reentrant host->guest->host call and multithreaded calls,
 *   - cleanup/re-init with no leaked bridge cache.
 * ====================================================================== */

typedef int (*test_engine_init_fn)(const weft_engine_config *,
                                   weft_engine **);
typedef void (*test_engine_cleanup_fn)(weft_engine *);
typedef void *(*test_engine_dlopen_fn)(weft_engine *, const char *, int);
typedef void *(*test_engine_dlsym_fn)(weft_engine *, void *, const char *);
typedef int (*test_engine_dlclose_fn)(weft_engine *, void *);
typedef const char *(*test_engine_dlerror_fn)(weft_engine *);
typedef int (*test_engine_call_fn)(weft_engine *, void *, weft_guest_regs *);
typedef void *(*test_engine_make_bridge_fn)(weft_engine *, const void *,
                                            const char *, uint32_t);
typedef int (*test_engine_set_dispatcher_fn)(
    weft_engine *, int (*)(void *, const void *, const char *, uint32_t,
                           const weft_guest_regs *, weft_guest_regs *,
                           unsigned char[16], uint32_t *, char *, size_t),
    void *);
typedef int (*test_engine_invalidate_bridge_fn)(weft_engine *, const void *,
                                                const char *);

typedef int (*test_engine_dispatch_fn)(
    void *user, const void *host_entry, const char *signature, uint32_t token,
    const weft_guest_regs *in_regs, weft_guest_regs *out_regs,
    unsigned char x87_ret[16], uint32_t *out_flags, char *errbuf,
    size_t errlen);

typedef struct test_engine_api {
    void *lib;
    test_engine_init_fn init;
    test_engine_cleanup_fn cleanup;
    test_engine_dlopen_fn dlopen;
    test_engine_dlsym_fn dlsym;
    test_engine_dlclose_fn dlclose;
    test_engine_dlerror_fn dlerror;
    test_engine_call_fn call;
    test_engine_make_bridge_fn make_bridge;
    test_engine_set_dispatcher_fn set_dispatcher;
    test_engine_invalidate_bridge_fn invalidate_bridge;
} test_engine_api;

static weft_engine *g_eng_global = NULL;
static void *g_eng_guest_add = NULL;
static void *g_eng_guest_corrupt_bases = NULL;
static test_engine_call_fn g_eng_call = NULL;

static void eng_dummy_ld1(void) {}
static void eng_dummy_uld(void) {}
static void eng_dummy_ldn(void) {}
static void eng_dummy_ldi(void) {}
static void eng_dummy_ld2(void) {}

static int eng_host_scale(int x)
{
    return x * 10 + 7;
}

/* Task 3.2 LIF-14 probe: blocking host callback used while engine cleanup
 * races with an in-flight bridge invocation. */
static atomic_int g_cleanup_host_entered;
static atomic_int g_cleanup_host_release;

static uint64_t callback_mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static int eng_host_cleanup_block(int x)
{
    uint64_t deadline = callback_mono_ms() + 5000;

    atomic_store_explicit(&g_cleanup_host_entered, 1, memory_order_release);
    while (!atomic_load_explicit(&g_cleanup_host_release,
                                 memory_order_acquire)) {
        if (callback_mono_ms() >= deadline)
            return -1;
        usleep(1000);
    }
    return x + 1;
}

static int eng_host_combine(int a, int b)
{
    return a * 100 + b;
}

static double eng_host_dscale(double x)
{
    return x * 2.5 + 1.0;
}

static double eng_host_dcombine(double a, double b)
{
    return a * 3.0 - b * 0.5;
}

struct EngPair {
    int a;
    int b;
};

static int g_eng_pair_calls = 0;
static int g_eng_scale2_calls = 0;
static int g_eng_mix_calls = 0;
static int g_eng_va_calls = 0;

static int eng_host_scale2(int x)
{
    g_eng_scale2_calls++;
    return x * 5 + 1;
}

static int eng_host_pair(struct EngPair p)
{
    g_eng_pair_calls++;
    return p.a * 10 + p.b;
}

static struct EngPair eng_host_pair_swap(struct EngPair p)
{
    struct EngPair r = { p.b, p.a };
    return r;
}

static double eng_host_mix(int x, double d, int *p)
{
    g_eng_mix_calls++;
    if (p != NULL)
        *p += x;
    return d + (double)x;
}

static int eng_host_va(int tag, ...)
{
    va_list ap;
    int a, b, c;
    g_eng_va_calls++;
    va_start(ap, tag);
    a = va_arg(ap, int);
    b = va_arg(ap, int);
    c = va_arg(ap, int);
    va_end(ap);
    return tag * 1000 + a * 100 + b * 10 + c;
}

static int g_eng_ld_calls = 0;

static long double eng_host_ld_inc(long double x)
{
    g_eng_ld_calls++;
    return x + 3.0L;
}

static int g_eng_ld2_calls = 0;

static long double eng_host_ld_inc2(long double x)
{
    g_eng_ld2_calls++;
    return x + 3.0L;
}

static void eng_va_sig_cb(void *ctx, char *out_sig)
{
    if ((int)(intptr_t)ctx == 17)
        strcpy(out_sig, "iFiiii");
    else
        out_sig[0] = '\0';
}

static int eng_host_reenter(int a, int b)
{
    if (!g_eng_global || !g_eng_guest_add)
        return -1;
    weft_guest_regs regs;
    memset(&regs, 0, sizeof(regs));
    regs.rdi = (uint64_t)(int64_t)a;
    regs.rsi = (uint64_t)(int64_t)b;
    regs.rflags = 0x202;
    if (g_eng_call == NULL ||
        g_eng_call(g_eng_global, g_eng_guest_add, &regs) != WEFT_OK)
        return -2;
    return (int)regs.rax * 2;
}

/* Task 4.9/4.10 reentrant state-save contract and gap inventory:
 *
 * Direct black-box coverage in this test:
 *   - emu->segs_offs[_FS] and emu->segs_offs[_GS]: inner guest executes
 *     ARCH_SET_FS/ARCH_SET_GS via raw syscall; outer checks ARCH_GET_FS/GET_GS
 *     after nested weft_engine_call returns and restores its original bases.
 *     This is the current red probe (inner modification leaks to outer).
 *   - Cross-checking the callback path also exercises saved GPR/RIP/EFLAGS/
 *     x87/MMX/XMM state via existing integration assertions.
 *
 * Not directly triggered here (black-box unstable or host-environment
 * dependent) and therefore explicit 4.10 requirements:
 *   - emu->tlsdata pointer/TLS resize: a guest __tls_get_addr resize can replace
 *     and free the old tlsdata block. 4.10 must NOT blindly restore a stale
 *     freed pointer; it needs an explicit policy (retain/migrate the new block,
 *     move FS/GS base consistently, or reject resize during nested calls) and
 *     tests for that policy.
 *   - emu->segs[6] selectors and segldt[16]/seggdt[16]: 64-bit arch_prctl only
 *     changes segs_offs; selector/GDT-modifying paths need 32-bit compat or
 *     loader-specific setup and are not stably controllable from this fixture.
 *   - emu->critical_section, deferred_signal_processing, deferred_signal_count,
 *     deferred_signal_pending[], deferred_siginfo[]: holding a critical section
 *     across an arbitrary guest->host->guest callback depends on wrapped-libc
 *     timing and host signals. 4.10 must save/restore or define a clear policy
 *     so an inner call cannot leave processing=1, stale pending bits/counts or
 *     overwrite outer deferred siginfo; acceptance needs a controlled internal
 *     or signal-injection test.
 *   - Compile-time conditionals: xSPSave/old_savedsp (RV64/PPC64LE),
 *     old_xmm/old_ymm/oldregs/prev2_ip (HAVE_TRACE), win64_teb (_WIN32), and
 *     BOX64EC suspend/callret/jit/mxcsr/fpcr/fpsr fields. 4.10 must either
 *     save/restore them under their #ifdef branches or document the supported
 *     platform policy and add build-specific coverage where enabled.
 *
 * Acceptance for 4.10: this FS/GS red probe must turn green (outer rc==0) and
 * the policy/contract above must be reflected in implementation/tests without
 * weakening the no-host-stack/segment-restoration guarantees.
 */
typedef struct reentrant_probe_result {
    int rc;
    int ival;
} reentrant_probe_result;

static int eng_host_reenter_corrupt_bases(void)
{
    weft_guest_regs regs;
    int rc;
    if (!g_eng_global || !g_eng_guest_corrupt_bases || !g_eng_call)
        return -1;
    memset(&regs, 0, sizeof(regs));
    regs.rflags = 0x202;
    rc = g_eng_call(g_eng_global, g_eng_guest_corrupt_bases, &regs);
    if (rc != WEFT_OK)
        return -2;
    return (int)regs.rax;
}

typedef struct eng_dispatch_ctx {
    weft_registry *reg;
    int dispatches;
    int last_rc;
    int last_token;
    char last_err[256];
} eng_dispatch_ctx;

static int eng_test_dispatch(void *user, const void *host_entry,
                             const char *signature, uint32_t token,
                             const weft_guest_regs *in_regs,
                             weft_guest_regs *out_regs,
                             unsigned char x87_ret[16], uint32_t *out_flags,
                             char *errbuf, size_t errlen)
{
    eng_dispatch_ctx *ctx = (eng_dispatch_ctx *)user;
    weft_bridge_frame in, out;
    int rc;
    (void)host_entry;
    if (ctx == NULL || ctx->reg == NULL || in_regs == NULL ||
        out_regs == NULL)
        return WEFT_ERR_INVALID;
    ctx->dispatches++;
    ctx->last_token = (int)token;
    memset(&in, 0, sizeof(in));
    memset(&out, 0, sizeof(out));
    in.regs = *in_regs;
    out.regs = *in_regs;
    rc = weft_bridge_vaargs_dispatch_frame(ctx->reg, token, &in, &out, errbuf,
                                           errlen);
    ctx->last_rc = rc;
    if (errbuf != NULL && errlen > 0) {
        snprintf(ctx->last_err, sizeof(ctx->last_err), "%s", errbuf);
    } else {
        ctx->last_err[0] = '\0';
    }
    if (rc == WEFT_OK) {
        *out_regs = out.regs;
        if (x87_ret != NULL)
            memcpy(x87_ret, out.x87_ret, 16);
        if (out_flags != NULL) {
            /* Mark x87/x87-class returns ('D' or H{x87}) for the engine. */
            if (signature != NULL && signature[0] == 'D' && out_flags != NULL)
                *out_flags = 1u; /* WEFT_ENGINE_CALLBACK_X87_RETURN */
        }
    }
    return rc;
}

static const char *const g_eng_guest_src =
    "#include <stdint.h>\n"
    "static long raw_arch_prctl(long code, unsigned long addr) {\n"
    "    long ret;\n"
    "    __asm__ volatile(\"syscall\" : \"=a\"(ret) : \"a\"(158L), \"D\"(code), \"S\"(addr) : \"rcx\", \"r11\", \"memory\");\n"
    "    return ret;\n"
    "}\n"
    "static unsigned char guest_fs_alt[4096] __attribute__((aligned(16)));\n"
    "static unsigned char guest_gs_alt[4096] __attribute__((aligned(16)));\n"
    "int guest_reenter_corrupt_bases(void) {\n"
    "    unsigned long fs_alt = (unsigned long)(uintptr_t)(guest_fs_alt + 1024);\n"
    "    unsigned long gs_alt = (unsigned long)(uintptr_t)(guest_gs_alt + 1024);\n"
    "    if (raw_arch_prctl(0x1002, fs_alt) != 0) return -1;\n"
    "    if (raw_arch_prctl(0x1001, gs_alt) != 0) return -2;\n"
    "    *(volatile unsigned long *)(uintptr_t)fs_alt = 0x5a5a;\n"
    "    return 0;\n"
    "}\n"
    "int guest_reenter_outer_bases(int (*cb)(void)) {\n"
    "    unsigned long before_fs = 0, before_gs = 0;\n"
    "    unsigned long after_fs = 0, after_gs = 0;\n"
    "    int cb_rc;\n"
    "    if (raw_arch_prctl(0x1003, (unsigned long)(uintptr_t)&before_fs) != 0) return -10;\n"
    "    if (raw_arch_prctl(0x1004, (unsigned long)(uintptr_t)&before_gs) != 0) return -11;\n"
    "    cb_rc = cb();\n"
    "    if (cb_rc != 0) {\n"
    "        raw_arch_prctl(0x1002, before_fs);\n"
    "        raw_arch_prctl(0x1001, before_gs);\n"
    "        return -20 + cb_rc;\n"
    "    }\n"
    "    if (raw_arch_prctl(0x1003, (unsigned long)(uintptr_t)&after_fs) != 0) return -12;\n"
    "    if (raw_arch_prctl(0x1004, (unsigned long)(uintptr_t)&after_gs) != 0) return -13;\n"
    "    raw_arch_prctl(0x1002, before_fs);\n"
    "    raw_arch_prctl(0x1001, before_gs);\n"
    "    if (after_fs != before_fs || after_gs != before_gs) return 1;\n"
    "    return 0;\n"
    "}\n"
    "struct Pair { int a; int b; };\n"
    "int add(int a, int b) { return a + b; }\n"
    "int call_host_scale(int (*fn)(int), int x) {\n"
    "    int (*volatile f)(int) = fn; return f(x);\n"
    "}\n"
    "int call_host_combine(int (*fn)(int, int), int a, int b) {\n"
    "    int (*volatile f)(int, int) = fn; return f(a, b);\n"
    "}\n"
    "double call_host_dscale(double (*fn)(double), double x) {\n"
    "    double (*volatile f)(double) = fn; return f(x);\n"
    "}\n"
    "double call_host_dcombine(double (*fn)(double, double), double a, double b) {\n"
    "    double (*volatile f)(double, double) = fn; return f(a, b);\n"
    "}\n"
    "int call_host_pair(int (*fn)(struct Pair), int a, int b) {\n"
    "    int (*volatile f)(struct Pair) = fn; struct Pair p = { a, b }; return f(p);\n"
    "}\n"
    "int call_host_pair_swap(struct Pair (*fn)(struct Pair), int a, int b) {\n"
    "    struct Pair (*volatile f)(struct Pair) = fn; struct Pair p = { a, b };\n"
    "    struct Pair r = f(p); return r.a * 100 + r.b;\n"
    "}\n"
    "double call_host_mix(double (*fn)(int, double, int *), int x, double d, int *out) {\n"
    "    double (*volatile f)(int, double, int *) = fn; int local = 5;\n"
    "    double r = f(x, d, &local); *out = local; return r;\n"
    "}\n"
    "int call_host_va(int (*fn)(int, ...), int tag, int a, int b, int c) {\n"
    "    int (*volatile f)(int, ...) = fn; return f(tag, a, b, c);\n"
    "}\n"
    "double call_host_ld_inc(long double (*fn)(long double)) {\n"
    "    long double (*volatile f)(long double) = fn;\n"
    "    long double r = f(2.5L); return (double)r;\n"
    "}\n"
    "double call_host_ld_stale(long double (*fn)(long double)) {\n"
    "    long double (*volatile f)(long double) = fn;\n"
    "    long double r;\n"
    "    __asm__ volatile(\"fld1\" ::: \"st\");\n"
    "    r = f(2.5L);\n"
    "    return (double)r;\n"
    "}\n"
    "double call_host_ld_stale_then_live(long double (*fn)(long double), long double (*ok)(long double)) {\n"
    "    long double (*volatile f)(long double) = fn;\n"
    "    long double (*volatile g)(long double) = ok;\n"
    "    long double a, b;\n"
    "    __asm__ volatile(\"fld1\" ::: \"st\");\n"
    "    a = f(2.5L);\n"
    "    b = g(2.5L);\n"
    "    return (double)a * 100.0 + (double)b;\n"
    "}\n"
    "long double guest_return_ld(void) { return 1.5L + 0.25L; }\n"
    "int guest_no_x87(void) { return 7; }\n"
    "struct LD1 { long double d; };\n"
    "union ULD { long double d; };\n"
    "struct LDN { struct LD1 x; };\n"
    "struct LDI { long double d; int i; };\n"
    "struct LD2 { long double a; long double b; };\n"
    "double call_ld1_stale(struct LD1 (*fn)(struct LD1)) {\n"
    "    struct LD1 v; struct LD1 r; v.d = 2.5L; r = fn(v); return (double)r.d;\n"
    "}\n"
    "double call_uld_stale(union ULD (*fn)(union ULD)) {\n"
    "    union ULD v; union ULD r; v.d = 2.5L; r = fn(v); return (double)r.d;\n"
    "}\n"
    "double call_ldn_stale(struct LDN (*fn)(struct LDN)) {\n"
    "    struct LDN v; struct LDN r; v.x.d = 2.5L; r = fn(v); return (double)r.x.d;\n"
    "}\n"
    "int call_ldi_stale(struct LDI (*fn)(struct LDI)) {\n"
    "    struct LDI v; struct LDI r; double top = 0.0;\n"
    "    v.d = 2.5L; v.i = 1;\n"
    "    __asm__ volatile(\"fld1\" ::: \"st\");\n"
    "    r = fn(v); (void)r;\n"
    "    __asm__ volatile(\"fstpl %0\" : \"=m\"(top));\n"
    "    return top == 1.0 ? 42 : 0;\n"
    "}\n"
    "int call_ld2_stale(struct LD2 (*fn)(struct LD2)) {\n"
    "    struct LD2 v; struct LD2 r; double top = 0.0;\n"
    "    v.a = 2.5L; v.b = 1.5L;\n"
    "    __asm__ volatile(\"fld1\" ::: \"st\");\n"
    "    r = fn(v); (void)r;\n"
    "    __asm__ volatile(\"fstpl %0\" : \"=m\"(top));\n"
    "    return top == 1.0 ? 42 : 0;\n"
    "}\n";

static char g_bridge_tmpdir[PATH_MAX];
static char g_bridge_src_path[PATH_MAX];
static char g_bridge_so_path[PATH_MAX];
static int g_bridge_cleanup_registered = 0;

static void bridge_cleanup_temp(void)
{
    if (g_bridge_src_path[0] != '\0') {
        unlink(g_bridge_src_path);
        g_bridge_src_path[0] = '\0';
    }
    if (g_bridge_so_path[0] != '\0') {
        unlink(g_bridge_so_path);
        g_bridge_so_path[0] = '\0';
    }
    if (g_bridge_tmpdir[0] != '\0') {
        rmdir(g_bridge_tmpdir);
        g_bridge_tmpdir[0] = '\0';
    }
}

static void bridge_cleanup_signal(int sig)
{
    bridge_cleanup_temp();
    signal(sig, SIG_DFL);
    raise(sig);
}

static void bridge_register_cleanup(void)
{
    if (g_bridge_cleanup_registered)
        return;
    atexit(bridge_cleanup_temp);
    signal(SIGINT, bridge_cleanup_signal);
    signal(SIGTERM, bridge_cleanup_signal);
    signal(SIGABRT, bridge_cleanup_signal);
    signal(SIGSEGV, bridge_cleanup_signal);
    signal(SIGBUS, bridge_cleanup_signal);
    signal(SIGFPE, bridge_cleanup_signal);
    g_bridge_cleanup_registered = 1;
}

static int build_engine_guest(char *src_path, size_t src_cap, char *so_path,
                              size_t so_cap)
{
    FILE *fp;
    char cmd[PATH_MAX * 4];
    const char *base;
    char tmpl[PATH_MAX];
    if (system("command -v zig >/dev/null 2>&1") != 0) {
        printf("[SKIP] bridge.engine: zig not found; guest fixture not built\n");
        return 0;
    }
    if (g_bridge_tmpdir[0] == '\0') {
        base = getenv("TMPDIR");
        if (base == NULL || base[0] == '\0')
            base = "/tmp";
        if (snprintf(tmpl, sizeof(tmpl), "%s/weft-bridge-XXXXXX", base) >=
                (int)sizeof(tmpl) ||
            mkdtemp(tmpl) == NULL) {
            fprintf(stderr, "FAIL bridge.engine: mkdtemp under TMPDIR failed: %s\n",
                    strerror(errno));
            return -1;
        }
        snprintf(g_bridge_tmpdir, sizeof(g_bridge_tmpdir), "%s", tmpl);
        snprintf(g_bridge_src_path, sizeof(g_bridge_src_path), "%s/guest.c",
                 g_bridge_tmpdir);
        snprintf(g_bridge_so_path, sizeof(g_bridge_so_path), "%s/guest.so",
                 g_bridge_tmpdir);
        bridge_register_cleanup();
    }
    snprintf(src_path, src_cap, "%s", g_bridge_src_path);
    snprintf(so_path, so_cap, "%s", g_bridge_so_path);
    fp = fopen(src_path, "w");
    if (fp == NULL) {
        fprintf(stderr, "FAIL bridge.engine: cannot create %s (%s)\n",
                src_path, strerror(errno));
        bridge_cleanup_temp();
        return -1;
    }
    fputs(g_eng_guest_src, fp);
    fclose(fp);
    snprintf(cmd, sizeof(cmd),
             "zig cc -target x86_64-linux-gnu -shared -fPIC -O2 -o '%s' '%s'",
             so_path, src_path);
    if (system(cmd) != 0) {
        fprintf(stderr, "FAIL bridge.engine: zig guest compile failed\n");
        bridge_cleanup_temp();
        return -1;
    }
    return 1;
}

static void *open_real_engine(void)
{
    const char *envp = getenv("WEFT_ENGINE_PATH");
    const char *cands[5];
    int n = 0;
    void *lib = NULL;
    if (envp != NULL && envp[0] != '\0')
        cands[n++] = envp;
    cands[n++] = "./libweft-engine.so";
    cands[n++] = "build/libweft-engine.so";
    cands[n++] = "libweft-engine.so";
    cands[n] = NULL;
    for (int i = 0; cands[i] != NULL; ++i) {
        lib = dlopen(cands[i], RTLD_NOW | RTLD_LOCAL);
        if (lib != NULL)
            break;
    }
    return lib;
}

static int load_engine_api(void *lib, test_engine_api *api)
{
    memset(api, 0, sizeof(*api));
    api->lib = lib;
    api->init = (test_engine_init_fn)dlsym(lib, "weft_engine_init");
    api->cleanup = (test_engine_cleanup_fn)dlsym(lib, "weft_engine_cleanup");
    api->dlopen = (test_engine_dlopen_fn)dlsym(lib, "weft_engine_dlopen");
    api->dlsym = (test_engine_dlsym_fn)dlsym(lib, "weft_engine_dlsym");
    api->dlclose = (test_engine_dlclose_fn)dlsym(lib, "weft_engine_dlclose");
    api->dlerror = (test_engine_dlerror_fn)dlsym(lib, "weft_engine_dlerror");
    api->call = (test_engine_call_fn)dlsym(lib, "weft_engine_call");
    api->make_bridge =
        (test_engine_make_bridge_fn)dlsym(lib,
                                          "weft_engine_make_callback_bridge");
    api->set_dispatcher = (test_engine_set_dispatcher_fn)dlsym(
        lib, "weft_engine_set_callback_dispatcher");
    api->invalidate_bridge = (test_engine_invalidate_bridge_fn)dlsym(
        lib, "weft_engine_invalidate_callback_bridge");
    return api->init != NULL && api->cleanup != NULL && api->dlopen != NULL &&
           api->dlsym != NULL && api->dlclose != NULL && api->dlerror != NULL &&
           api->call != NULL && api->make_bridge != NULL &&
           api->set_dispatcher != NULL && api->invalidate_bridge != NULL;
}

static int eng_call_i_pi(const test_engine_api *api, weft_engine *e,
                         void *fn, void *host_fn, int x, int *out)
{
    weft_guest_regs r;
    memset(&r, 0, sizeof(r));
    r.rdi = (uint64_t)(uintptr_t)host_fn;
    r.rsi = (uint64_t)(int64_t)x;
    r.rflags = 0x202;
    int rc = api->call(e, fn, &r);
    if (rc != WEFT_OK)
        return rc;
    *out = (int)r.rax;
    return WEFT_OK;
}

static int eng_call_i_pii(const test_engine_api *api, weft_engine *e,
                          void *fn, void *host_fn, int a, int b, int *out)
{
    weft_guest_regs r;
    memset(&r, 0, sizeof(r));
    r.rdi = (uint64_t)(uintptr_t)host_fn;
    r.rsi = (uint64_t)(int64_t)a;
    r.rdx = (uint64_t)(int64_t)b;
    r.rflags = 0x202;
    int rc = api->call(e, fn, &r);
    if (rc != WEFT_OK)
        return rc;
    *out = (int)r.rax;
    return WEFT_OK;
}

static int eng_call_d_pd(const test_engine_api *api, weft_engine *e,
                         void *fn, void *host_fn, double x, double *out)
{
    weft_guest_regs r;
    memset(&r, 0, sizeof(r));
    r.rdi = (uint64_t)(uintptr_t)host_fn;
    r.xmm[0][0] = f64_bits(x);
    r.rflags = 0x202;
    int rc = api->call(e, fn, &r);
    if (rc != WEFT_OK)
        return rc;
    *out = bits_f64(r.xmm[0][0]);
    return WEFT_OK;
}

static int eng_call_d_pdd(const test_engine_api *api, weft_engine *e,
                          void *fn, void *host_fn, double a, double b,
                          double *out)
{
    weft_guest_regs r;
    memset(&r, 0, sizeof(r));
    r.rdi = (uint64_t)(uintptr_t)host_fn;
    r.xmm[0][0] = f64_bits(a);
    r.xmm[1][0] = f64_bits(b);
    r.rflags = 0x202;
    int rc = api->call(e, fn, &r);
    if (rc != WEFT_OK)
        return rc;
    *out = bits_f64(r.xmm[0][0]);
    return WEFT_OK;
}

static int eng_call_mix(const test_engine_api *api, weft_engine *e,
                        void *fn, void *host_fn, int x, double d, int *io,
                        double *out)
{
    weft_guest_regs r;
    memset(&r, 0, sizeof(r));
    r.rdi = (uint64_t)(uintptr_t)host_fn;
    r.rsi = (uint64_t)(int64_t)x;
    r.xmm[0][0] = f64_bits(d);
    r.rdx = (uint64_t)(uintptr_t)io;
    r.rflags = 0x202;
    int rc = api->call(e, fn, &r);
    if (rc != WEFT_OK)
        return rc;
    *out = bits_f64(r.xmm[0][0]);
    return WEFT_OK;
}

static int eng_call_va(const test_engine_api *api, weft_engine *e, void *fn,
                       void *host_fn, int tag, int a, int b, int c, int *out)
{
    weft_guest_regs r;
    memset(&r, 0, sizeof(r));
    r.rdi = (uint64_t)(uintptr_t)host_fn;
    r.rsi = (uint64_t)(int64_t)tag;
    r.rdx = (uint64_t)(int64_t)a;
    r.rcx = (uint64_t)(int64_t)b;
    r.r8 = (uint64_t)(int64_t)c;
    r.rax = 0; /* AL = 0 XMM args for printf-style varargs */
    r.rflags = 0x202;
    int rc = api->call(e, fn, &r);
    if (rc != WEFT_OK)
        return rc;
    *out = (int)r.rax;
    return WEFT_OK;
}

static int eng_call_ld_inc(const test_engine_api *api, weft_engine *e,
                           void *fn, void *host_fn, double *out)
{
    weft_guest_regs r;
    memset(&r, 0, sizeof(r));
    r.rdi = (uint64_t)(uintptr_t)host_fn;
    r.rflags = 0x202;
    int rc = api->call(e, fn, &r);
    if (rc != WEFT_OK)
        return rc;
    *out = bits_f64(r.xmm[0][0]);
    return WEFT_OK;
}

static int eng_call_ld_stale(const test_engine_api *api, weft_engine *e,
                             void *fn, void *host_fn, double *out)
{
    return eng_call_ld_inc(api, e, fn, host_fn, out);
}

static int eng_call_ld_stale_then_live(const test_engine_api *api,
                                       weft_engine *e, void *fn,
                                       void *stale_host, void *live_host,
                                       double *out)
{
    weft_guest_regs r;
    memset(&r, 0, sizeof(r));
    r.rdi = (uint64_t)(uintptr_t)stale_host;
    r.rsi = (uint64_t)(uintptr_t)live_host;
    r.rflags = 0x202;
    int rc = api->call(e, fn, &r);
    if (rc != WEFT_OK)
        return rc;
    *out = bits_f64(r.xmm[0][0]);
    return WEFT_OK;
}

static int eng_call_direct_x87(const test_engine_api *api, weft_engine *e,
                               void *fn, unsigned char x87[16], int *rax_out)
{
    weft_guest_regs r;
    memset(&r, 0, sizeof(r));
    r.x87_ret = x87;
    r.rflags = 0x202;
    int rc = api->call(e, fn, &r);
    if (rax_out != NULL)
        *rax_out = (int)r.rax;
    return rc;
}

static int eng_call_ptr_d(const test_engine_api *api, weft_engine *e,
                          void *fn, void *ptr, double *out)
{
    weft_guest_regs r;
    memset(&r, 0, sizeof(r));
    r.rdi = (uint64_t)(uintptr_t)ptr;
    r.rflags = 0x202;
    int rc = api->call(e, fn, &r);
    if (rc != WEFT_OK)
        return rc;
    *out = bits_f64(r.xmm[0][0]);
    return WEFT_OK;
}

static int eng_call_ptr_i(const test_engine_api *api, weft_engine *e,
                          void *fn, void *ptr, int *out)
{
    weft_guest_regs r;
    memset(&r, 0, sizeof(r));
    r.rdi = (uint64_t)(uintptr_t)ptr;
    r.rflags = 0x202;
    int rc = api->call(e, fn, &r);
    if (rc != WEFT_OK)
        return rc;
    *out = (int)r.rax;
    return WEFT_OK;
}



typedef struct eng_mt_arg {
    const test_engine_api *api;
    weft_engine *e;
    void *guest_call_scale;
    int tid;
    int errors;
} eng_mt_arg;

static void *eng_mt_worker(void *p)
{
    eng_mt_arg *a = (eng_mt_arg *)p;
    for (int i = 0; i < 10; ++i) {
        int x = a->tid * 100 + i;
        int ret = 0;
        if (eng_call_i_pi(a->api, a->e, a->guest_call_scale,
                          (void *)&eng_host_scale, x, &ret) != WEFT_OK ||
            ret != x * 10 + 7) {
            a->errors++;
            break;
        }
    }
    return NULL;
}

static int run_engine_integration_mode(const test_engine_api *api,
                                       const char *guest_so, int dynarec)
{
    weft_engine_config cfg;
    weft_engine *e = NULL;
    void *h = NULL;
    void *call_scale = NULL, *call_combine = NULL, *call_dscale = NULL;
    void *call_dcombine = NULL, *call_pair = NULL, *call_pair_swap = NULL;
    void *call_mix = NULL, *call_va = NULL, *call_ld_inc = NULL;
    void *call_ld_stale = NULL;
    void *call_ld_stale_live = NULL;
    void *guest_add = NULL;
    void *guest_return_ld = NULL;
    void *guest_no_x87 = NULL;
    void *call_ld1_stale = NULL;
    void *call_uld_stale = NULL;
    void *call_ldn_stale = NULL;
    void *call_ldi_stale = NULL;
    void *call_ld2_stale = NULL;
    void *guest_corrupt_bases = NULL;
    void *call_outer_bases = NULL;
    int rc, ival = 0;
    double dval = 0.0;

    memset(&cfg, 0, sizeof(cfg));
    cfg.struct_size = sizeof(cfg);
    cfg.abi_version = WEFT_ABI_VERSION;
    cfg.dynarec = dynarec;
    cfg.exit_policy = WEFT_EXIT_LINUX;
    rc = api->init(&cfg, &e);
    CHECK_RC(rc, WEFT_OK);
    if (rc != WEFT_OK || e == NULL)
        return 0;

    h = api->dlopen(e, guest_so, RTLD_NOW | RTLD_GLOBAL);
    CHECK(h != NULL);
    if (h == NULL) {
        printf("  engine dlerror: %s\n", api->dlerror(e));
        api->cleanup(e);
        return 0;
    }
    call_scale = api->dlsym(e, h, "call_host_scale");
    call_combine = api->dlsym(e, h, "call_host_combine");
    call_dscale = api->dlsym(e, h, "call_host_dscale");
    call_dcombine = api->dlsym(e, h, "call_host_dcombine");
    call_pair = api->dlsym(e, h, "call_host_pair");
    call_pair_swap = api->dlsym(e, h, "call_host_pair_swap");
    call_mix = api->dlsym(e, h, "call_host_mix");
    call_va = api->dlsym(e, h, "call_host_va");
    call_ld_inc = api->dlsym(e, h, "call_host_ld_inc");
    call_ld_stale = api->dlsym(e, h, "call_host_ld_stale");
    call_ld_stale_live = api->dlsym(e, h, "call_host_ld_stale_then_live");
    guest_return_ld = api->dlsym(e, h, "guest_return_ld");
    guest_no_x87 = api->dlsym(e, h, "guest_no_x87");
    call_ld1_stale = api->dlsym(e, h, "call_ld1_stale");
    call_uld_stale = api->dlsym(e, h, "call_uld_stale");
    call_ldn_stale = api->dlsym(e, h, "call_ldn_stale");
    call_ldi_stale = api->dlsym(e, h, "call_ldi_stale");
    call_ld2_stale = api->dlsym(e, h, "call_ld2_stale");
    guest_corrupt_bases = api->dlsym(e, h, "guest_reenter_corrupt_bases");
    call_outer_bases = api->dlsym(e, h, "guest_reenter_outer_bases");
    guest_add = api->dlsym(e, h, "add");
    CHECK(call_scale && call_combine && call_dscale && call_dcombine &&
              call_pair && call_pair_swap && call_mix && call_va &&
              call_ld_inc && call_ld_stale && call_ld_stale_live &&
              guest_return_ld && guest_no_x87 && call_ld1_stale &&
              call_uld_stale && call_ldn_stale && call_ldi_stale &&
              call_ld2_stale && guest_corrupt_bases && call_outer_bases &&
              guest_add);
    if (!call_scale || !call_combine || !call_dscale || !call_dcombine ||
        !call_pair || !call_pair_swap || !call_mix || !call_va ||
        !call_ld_inc || !call_ld_stale || !call_ld_stale_live ||
        !guest_return_ld || !guest_no_x87 || !call_ld1_stale ||
        !call_uld_stale || !call_ldn_stale || !call_ldi_stale ||
        !call_ld2_stale || !guest_corrupt_bases || !call_outer_bases ||
        !guest_add) {
        api->dlclose(e, h);
        api->cleanup(e);
        return 0;
    }

    /* ---- A. no dispatcher: explicit safe scalar whitelist only ---- */
    {
        /* Task 3.5: the old NBL->box64 primitive wrapper lookup fallback is
         * gone. Without a dispatcher only the tiny explicit safe scalar
         * whitelist (iFi/iFii/dFd/dFdd) is accepted; iFS/iFb/iFI and complex
         * signatures fail without reaching io_convert/XCB wrappers. */
        void *bad = api->make_bridge(e, (const void *)&eng_host_scale,
                                     "iFH{ii}", 900);
        CHECK(bad == NULL && api->dlerror(e)[0] != '\0');
        CHECK(api->make_bridge(e, (const void *)&eng_host_scale, "iFS", 901) ==
                  NULL &&
              api->dlerror(e)[0] != '\0');
        CHECK(api->make_bridge(e, (const void *)&eng_host_scale, "iFb", 902) ==
                  NULL &&
              api->dlerror(e)[0] != '\0');
        CHECK(api->make_bridge(e, (const void *)&eng_host_scale, "iFI", 903) ==
                  NULL &&
              api->dlerror(e)[0] != '\0');
        void *b1 = api->make_bridge(e, (const void *)&eng_host_scale, "iFi",
                                    101);
        CHECK(b1 != NULL && b1 != (void *)&eng_host_scale);
        void *b1b = api->make_bridge(e, (const void *)&eng_host_scale, "iFi",
                                     101);
        CHECK(b1b == b1);
        void *conf = api->make_bridge(e, (const void *)&eng_host_scale,
                                      "iFii", 102);
        CHECK(conf == NULL && api->dlerror(e)[0] != '\0');
        void *duptok = api->make_bridge(e, (const void *)&eng_host_combine,
                                        "iFii", 101);
        CHECK(duptok == NULL && api->dlerror(e)[0] != '\0');
        CHECK(api->make_bridge(e, (const void *)&eng_host_combine, "iFii",
                               102) != NULL);
        CHECK(api->make_bridge(e, (const void *)&eng_host_dscale, "dFd",
                               103) != NULL);
        CHECK(api->make_bridge(e, (const void *)&eng_host_dcombine, "dFdd",
                               104) != NULL);
        CHECK(api->make_bridge(e, (const void *)&eng_host_reenter, "iFii",
                               105) != NULL);
    }

    rc = eng_call_i_pi(api, e, call_scale, (void *)&eng_host_scale, 5, &ival);
    CHECK(rc == WEFT_OK && ival == 57);
    rc = eng_call_i_pii(api, e, call_combine, (void *)&eng_host_combine, 3, 4,
                        &ival);
    CHECK(rc == WEFT_OK && ival == 304);
    rc = eng_call_d_pd(api, e, call_dscale, (void *)&eng_host_dscale, 2.0,
                       &dval);
    CHECK(rc == WEFT_OK && dval == 6.0);
    rc = eng_call_d_pdd(api, e, call_dcombine, (void *)&eng_host_dcombine, 4.0,
                        3.0, &dval);
    CHECK(rc == WEFT_OK && dval == 10.5);

    /* Task 4.8: engine exports x87 result directly into regs.x87_ret with
     * zeroed padding; empty x87 stack and early entry==NULL failure clear all
     * 16 bytes. */
    {
        unsigned char x87[16];
        unsigned char bin[16];
        unsigned char expect[16];
        long double want = 1.75L;
        int i;
        memset(x87, 0xA5, sizeof(x87));
        rc = eng_call_direct_x87(api, e, guest_return_ld, x87, &ival);
        CHECK(rc == WEFT_OK);
        memcpy(bin, &want, sizeof(bin));
        memset(expect, 0, sizeof(expect));
        CHECK(weft_long_double_binary128_to_x87(bin, expect, NULL, 0) ==
              WEFT_OK);
        CHECK(memcmp(x87, expect, 10) == 0);
        for (i = 10; i < 16; ++i)
            CHECK(x87[i] == 0);

        memset(x87, 0xA5, sizeof(x87));
        rc = eng_call_direct_x87(api, e, guest_no_x87, x87, &ival);
        CHECK(rc == WEFT_OK && ival == 7);
        for (i = 0; i < 16; ++i)
            CHECK(x87[i] == 0);

        {
            weft_guest_regs badr;
            memset(&badr, 0, sizeof(badr));
            memset(x87, 0xA5, sizeof(x87));
            badr.x87_ret = x87;
            badr.rflags = 0x202;
            rc = api->call(e, NULL, &badr);
            CHECK(rc == WEFT_ERR_INVALID);
            for (i = 0; i < 16; ++i)
                CHECK(x87[i] == 0);
        }
    }

    /* reentrant host -> guest -> host via fallback wrapper */
    g_eng_global = e;
    g_eng_guest_add = guest_add;
    g_eng_call = api->call;
    rc = eng_call_i_pii(api, e, call_combine, (void *)&eng_host_reenter, 3, 4,
                        &ival);
    CHECK(rc == WEFT_OK && ival == 14);

    /* multithreaded guest calls through the same bridge */
    {
        pthread_t tids[4];
        eng_mt_arg args[4];
        int errors = 0;
        for (int i = 0; i < 4; ++i) {
            memset(&args[i], 0, sizeof(args[i]));
            args[i].api = api;
            args[i].e = e;
            args[i].guest_call_scale = call_scale;
            args[i].tid = i + 1;
            pthread_create(&tids[i], NULL, eng_mt_worker, &args[i]);
        }
        for (int i = 0; i < 4; ++i) {
            pthread_join(tids[i], NULL);
            errors += args[i].errors;
        }
        CHECK(errors == 0);
    }

    /* ---- B. dispatcher hook -> Weft 4.2/4.4 registry dispatch ---- */
    {
        weft_registry *reg = NULL;
        const weft_reg_entry *ent = NULL;
        eng_dispatch_ctx dctx;
        void *br_pair, *br_swap, *br_mix, *br_scale2, *br_va;
        int pair_before = g_eng_pair_calls;
        int scale2_before = g_eng_scale2_calls;
        int mix_before = g_eng_mix_calls;
        int va_before = g_eng_va_calls;
        int out_local = 5;
        int va_out = 0;

        memset(&dctx, 0, sizeof(dctx));
        CHECK_RC(weft_registry_create(&reg), WEFT_OK);
        dctx.reg = reg;
        CHECK_RC(api->set_dispatcher(e, eng_test_dispatch, &dctx), WEFT_OK);

        /* Task 4.8: x87 aggregate return classification and failure zeroing.
         * D/H{D}/U{D}/H{H{D}} are x87-class and must push zero ST0; H{Di} and
         * H{DD} are MEMORY/sret aggregates and must not touch ST0. */
        {
            void *b1 = api->make_bridge(e, (const void *)&eng_dummy_ld1,
                                        "H{D}FH{D}", 211);
            void *bu = api->make_bridge(e, (const void *)&eng_dummy_uld,
                                        "U{D}FU{D}", 212);
            void *bn = api->make_bridge(e, (const void *)&eng_dummy_ldn,
                                        "H{H{D}}FH{H{D}}", 213);
            void *bi = api->make_bridge(e, (const void *)&eng_dummy_ldi,
                                        "H{Di}FH{Di}", 214);
            void *b2 = api->make_bridge(e, (const void *)&eng_dummy_ld2,
                                        "H{DD}FH{DD}", 215);
            CHECK(b1 && bu && bn && bi && b2);
            CHECK_RC(api->invalidate_bridge(e, (const void *)&eng_dummy_ld1,
                                            "H{D}FH{D}"),
                     WEFT_OK);
            CHECK_RC(api->invalidate_bridge(e, (const void *)&eng_dummy_uld,
                                            "U{D}FU{D}"),
                     WEFT_OK);
            CHECK_RC(api->invalidate_bridge(e, (const void *)&eng_dummy_ldn,
                                            "H{H{D}}FH{H{D}}"),
                     WEFT_OK);
            CHECK_RC(api->invalidate_bridge(e, (const void *)&eng_dummy_ldi,
                                            "H{Di}FH{Di}"),
                     WEFT_OK);
            CHECK_RC(api->invalidate_bridge(e, (const void *)&eng_dummy_ld2,
                                            "H{DD}FH{DD}"),
                     WEFT_OK);
            dval = -1.0;
            rc = eng_call_ptr_d(api, e, call_ld1_stale,
                                (void *)&eng_dummy_ld1, &dval);
            CHECK(rc == WEFT_OK && fabs(dval) <= 1e-9);
            dval = -1.0;
            rc = eng_call_ptr_d(api, e, call_uld_stale,
                                (void *)&eng_dummy_uld, &dval);
            CHECK(rc == WEFT_OK && fabs(dval) <= 1e-9);
            dval = -1.0;
            rc = eng_call_ptr_d(api, e, call_ldn_stale,
                                (void *)&eng_dummy_ldn, &dval);
            CHECK(rc == WEFT_OK && fabs(dval) <= 1e-9);
            ival = 0;
            rc = eng_call_ptr_i(api, e, call_ldi_stale,
                                (void *)&eng_dummy_ldi, &ival);
            CHECK(rc == WEFT_OK && ival == 42);
            ival = 0;
            rc = eng_call_ptr_i(api, e, call_ld2_stale,
                                (void *)&eng_dummy_ld2, &ival);
            CHECK(rc == WEFT_OK && ival == 42);
        }

        br_pair = api->make_bridge(e, (const void *)&eng_host_pair,
                                   "iFH{ii}", 201);
        CHECK(br_pair != NULL);
        CHECK_RC(weft_hostfunc_register_bridge(reg, (const void *)&eng_host_pair,
                                               "eng_pair", "iFH{ii}", br_pair,
                                               201, &ent),
                 WEFT_OK);
        rc = eng_call_i_pii(api, e, call_pair, (void *)&eng_host_pair, 3, 4,
                            &ival);
        CHECK(rc == WEFT_OK && ival == 34 &&
              g_eng_pair_calls == pair_before + 1 &&
              dctx.dispatches >= 1 && dctx.last_rc == WEFT_OK);

        br_swap = api->make_bridge(e, (const void *)&eng_host_pair_swap,
                                   "H{ii}FH{ii}", 202);
        CHECK(br_swap != NULL);
        CHECK_RC(weft_hostfunc_register_bridge(
                     reg, (const void *)&eng_host_pair_swap, "eng_pair_swap",
                     "H{ii}FH{ii}", br_swap, 202, &ent),
                 WEFT_OK);
        rc = eng_call_i_pii(api, e, call_pair_swap,
                            (void *)&eng_host_pair_swap, 5, 6, &ival);
        CHECK(rc == WEFT_OK && ival == 605);

        br_mix = api->make_bridge(e, (const void *)&eng_host_mix, "dFidp",
                                  203);
        CHECK(br_mix != NULL);
        CHECK_RC(weft_hostfunc_register_bridge(reg, (const void *)&eng_host_mix,
                                               "eng_mix", "dFidp", br_mix, 203,
                                               &ent),
                 WEFT_OK);
        rc = eng_call_mix(api, e, call_mix, (void *)&eng_host_mix, 7, 2.5,
                          &out_local, &dval);
        CHECK(rc == WEFT_OK && dval == 9.5 && out_local == 12 &&
              g_eng_mix_calls == mix_before + 1);

        /* scalar bridge created after dispatcher injection routes through it */
        br_scale2 = api->make_bridge(e, (const void *)&eng_host_scale2, "iFi",
                                     204);
        CHECK(br_scale2 != NULL);
        CHECK_RC(weft_hostfunc_register_bridge(
                     reg, (const void *)&eng_host_scale2, "eng_scale2", "iFi",
                     br_scale2, 204, &ent),
                 WEFT_OK);
        {
            int before_dispatch = dctx.dispatches;
            rc = eng_call_i_pi(api, e, call_scale, (void *)&eng_host_scale2, 5,
                               &ival);
            CHECK(rc == WEFT_OK && ival == 26 &&
                  g_eng_scale2_calls == scale2_before + 1 &&
                  dctx.dispatches == before_dispatch + 1);
        }

        /* variadic metadata + runtime signature callback through 4.4 */
        br_va = api->make_bridge(e, (const void *)&eng_host_va, "iFiV", 205);
        CHECK(br_va != NULL);
        CHECK_RC(weft_registry_register_func_with_callback(
                     reg, (const void *)&eng_host_va, "eng_va", "iFiV",
                     (const void *)&eng_va_sig_cb, "vFpp", NULL),
                 WEFT_OK);
        CHECK_RC(weft_registry_find_by_name(reg, "eng_va", WEFT_REG_KIND_FUNC,
                                            &ent),
                 WEFT_OK);
        weft_registry_entry_release(ent);
        ent = NULL;
        CHECK_RC(weft_registry_set_bridge(reg, (const void *)&eng_host_va,
                                          "eng_va", br_va, 205),
                 WEFT_OK);
        rc = eng_call_va(api, e, call_va, (void *)&eng_host_va, 17, 2, 3, 4,
                         &va_out);
        CHECK(rc == WEFT_OK && va_out == 17234 &&
              g_eng_va_calls == va_before + 1);

        /* long double return through dispatcher -> x87 stack -> guest */
        {
            void *br_ld = api->make_bridge(e, (const void *)&eng_host_ld_inc,
                                           "DFD", 206);
            void *br_ld2 = api->make_bridge(e, (const void *)&eng_host_ld_inc2,
                                            "DFD", 207);
            int ld_before = g_eng_ld_calls;
            int ld2_before = g_eng_ld2_calls;
            CHECK(br_ld != NULL && br_ld2 != NULL);
            CHECK_RC(weft_hostfunc_register_bridge(
                         reg, (const void *)&eng_host_ld_inc, "eng_ld", "DFD",
                         br_ld, 206, &ent),
                     WEFT_OK);
            CHECK_RC(weft_hostfunc_register_bridge(
                         reg, (const void *)&eng_host_ld_inc2, "eng_ld2", "DFD",
                         br_ld2, 207, &ent),
                     WEFT_OK);
            rc = eng_call_ld_inc(api, e, call_ld_inc,
                                 (void *)&eng_host_ld_inc, &dval);
            CHECK(rc == WEFT_OK && dval == 5.5 &&
                  g_eng_ld_calls == ld_before + 1);

            /* Task 3.2 red contract (LIF-19): a tombstoned/failed x87 ('D')
             * callback zero-return path must clear the guest x87 return
             * state. Pre-3.5 zero_return only clears rax/rdx/xmm, so the
             * guest's preloaded st(0)=1.0 survives. */
            CHECK_RC(api->invalidate_bridge(e, (const void *)&eng_host_ld_inc,
                                            "DFD"),
                     WEFT_OK);
            dval = -1.0;
            rc = eng_call_ld_stale(api, e, call_ld_stale,
                                   (void *)&eng_host_ld_inc, &dval);
            CHECK(rc == WEFT_OK);
            if (rc == WEFT_OK && fabs(dval) > 1e-9)
                fprintf(stderr,
                        "RED 3.2 LIF-19: stale x87 callback returned %g "
                        "(expected 0; zero_return does not clear x87)\n",
                        dval);
            CHECK(fabs(dval) <= 1e-9);
            CHECK(g_eng_ld_calls == ld_before + 1);

            /* Task 4.7 regression: after the failed/tombstoned D callback
             * pushed its zero result and the guest popped it, a subsequent
             * live D callback must return normally on the same x87 stack. */
            dval = -1.0;
            rc = eng_call_ld_stale_then_live(
                api, e, call_ld_stale_live, (void *)&eng_host_ld_inc,
                (void *)&eng_host_ld_inc2, &dval);
            CHECK(rc == WEFT_OK);
            if (rc == WEFT_OK && fabs(dval - 5.5) > 1e-9)
                fprintf(stderr,
                        "RED 4.7 x87 stack: stale D callback followed by live "
                        "D callback returned %g, expected 5.5\n",
                        dval);
            CHECK(fabs(dval - 5.5) <= 1e-9);
            CHECK(g_eng_ld2_calls == ld2_before + 1);
        }

        /* registry tombstone: old pointer must fail safely, host not called */
        pair_before = g_eng_pair_calls;
        CHECK_RC(weft_hostfunc_unregister(reg, (const void *)&eng_host_pair,
                                          "eng_pair"),
                 WEFT_OK);
        rc = eng_call_i_pii(api, e, call_pair, (void *)&eng_host_pair, 3, 4,
                            &ival);
        CHECK(rc == WEFT_OK && ival == 0 &&
              g_eng_pair_calls == pair_before &&
              api->dlerror(e)[0] != '\0');
        CHECK(strstr(api->dlerror(e), "tombston") != NULL ||
              strstr(api->dlerror(e), "dispatch failed") != NULL);

        /* engine invalidate + re-register same entry/signature reactivates */
        CHECK_RC(api->invalidate_bridge(e, (const void *)&eng_host_pair,
                                        "iFH{ii}"),
                 WEFT_OK);
        CHECK_RC(api->invalidate_bridge(e, (const void *)&eng_host_pair,
                                        "wrongSig"),
                 WEFT_ERR_NOT_FOUND);
        br_pair = api->make_bridge(e, (const void *)&eng_host_pair,
                                   "iFH{ii}", 300);
        CHECK(br_pair != NULL);
        CHECK_RC(weft_hostfunc_register_bridge(reg, (const void *)&eng_host_pair,
                                               "eng_pair", "iFH{ii}", br_pair,
                                               300, &ent),
                 WEFT_OK);
        rc = eng_call_i_pii(api, e, call_pair, (void *)&eng_host_pair, 8, 9,
                            &ival);
        CHECK(rc == WEFT_OK && ival == 89 &&
              g_eng_pair_calls == pair_before + 1);

        /* different signature after tombstone is an explicit conflict */
        CHECK_RC(api->invalidate_bridge(e, (const void *)&eng_host_mix,
                                        "dFidp"),
                 WEFT_OK);
        CHECK(api->make_bridge(e, (const void *)&eng_host_mix, "iFidp", 301) ==
                  NULL &&
              api->dlerror(e)[0] != '\0');

        /* Task 4.9 red probe: nested guest->host->guest FS/GS base save and
         * restore across weft_engine_call. Run in a forked child with alarm
         * timeout so a segment-state bug during 4.10 development cannot kill
         * the whole test process. */
        {
            void *br_tls = api->make_bridge(
                e, (const void *)&eng_host_reenter_corrupt_bases, "iFv", 310);
            int fds[2];
            pid_t pid;
            reentrant_probe_result probe;
            ssize_t rd;
            int status = 0;
            CHECK(br_tls != NULL);
            CHECK_RC(weft_hostfunc_register_bridge(
                         reg,
                         (const void *)&eng_host_reenter_corrupt_bases,
                         "eng_tls_reenter", "iFv", br_tls, 310, &ent),
                     WEFT_OK);
            g_eng_guest_corrupt_bases = guest_corrupt_bases;
            memset(&probe, 0, sizeof(probe));
            probe.rc = WEFT_ERR_INVALID;
            probe.ival = -1;
            if (pipe(fds) != 0) {
                CHECK(0);
            } else {
                pid = fork();
                CHECK(pid >= 0);
                if (pid == 0) {
                    ssize_t wr;
                    close(fds[0]);
                    alarm(10);
                    probe.ival = -1;
                    probe.rc = eng_call_ptr_i(
                        api, e, call_outer_bases,
                        (void *)&eng_host_reenter_corrupt_bases, &probe.ival);
                    wr = write(fds[1], &probe, sizeof(probe));
                    (void)wr;
                    close(fds[1]);
                    _exit(0);
                }
                close(fds[1]);
                rd = read(fds[0], &probe, sizeof(probe));
                close(fds[0]);
                while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
                    ;
                if (WIFSIGNALED(status)) {
                    fprintf(stderr,
                            "RED 4.9 reentrant: FS/GS segment probe child "
                            "killed by signal %d\n",
                            WTERMSIG(status));
                    CHECK(0);
                } else if (!WIFEXITED(status) || WEXITSTATUS(status) != 0 ||
                           rd != (ssize_t)sizeof(probe)) {
                    fprintf(stderr,
                            "FAIL 4.9 reentrant probe child exit=0x%x rd=%zd\n",
                            status, (long)rd);
                    CHECK(0);
                } else {
                    rc = probe.rc;
                    ival = probe.ival;
                    CHECK(rc == WEFT_OK);
                    if (rc == WEFT_OK && ival != 0)
                        fprintf(stderr,
                                "RED 4.9 reentrant: inner guest FS/GS "
                                "base/segment modification leaked to outer "
                                "call (outer rc=%d)\n",
                                ival);
                    CHECK(rc == WEFT_OK && ival == 0);
                }
            }
            g_eng_guest_corrupt_bases = NULL;
        }

        /* Clearing the dispatcher blocks new bridge creation and stale bridge
         * calls still fail safely via the tombstone path. */
        CHECK_RC(api->set_dispatcher(e, NULL, NULL), WEFT_OK);
        CHECK(api->make_bridge(e, (const void *)&eng_host_cleanup_block,
                               "iFS", 302) == NULL &&
              api->dlerror(e)[0] != '\0');
        CHECK_RC(api->invalidate_bridge(e, (const void *)&eng_host_scale2,
                                        "iFi"),
                 WEFT_OK);
        scale2_before = g_eng_scale2_calls;
        rc = eng_call_i_pi(api, e, call_scale, (void *)&eng_host_scale2, 5,
                           &ival);
        CHECK(rc == WEFT_OK && ival == 0 &&
              g_eng_scale2_calls == scale2_before &&
              api->dlerror(e)[0] != '\0');

        weft_registry_destroy(reg);
    }

    g_eng_global = NULL;
    g_eng_guest_add = NULL;
    CHECK_RC(api->dlclose(e, h), WEFT_OK);
    api->cleanup(e);
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Task 3.2 LIF-14 red probe: engine cleanup releases callback entries while */
/* a bridge invocation / old bridge pointer is still reachable.              */
/* ------------------------------------------------------------------------- */

typedef struct cleanup_call_arg {
    const test_engine_api *api;
    weft_engine *e;
    void *guest_fn;
    int rc;
    int value;
} cleanup_call_arg;

static void *cleanup_guest_call_thread(void *opaque)
{
    cleanup_call_arg *a = (cleanup_call_arg *)opaque;

    a->rc = eng_call_i_pi(a->api, a->e, a->guest_fn,
                          (void *)&eng_host_cleanup_block, 5, &a->value);
    return NULL;
}

typedef struct cleanup_engine_arg {
    const test_engine_api *api;
    weft_engine *e;
    atomic_int done;
} cleanup_engine_arg;

static void *cleanup_engine_thread(void *opaque)
{
    cleanup_engine_arg *a = (cleanup_engine_arg *)opaque;

    a->api->cleanup(a->e);
    atomic_store_explicit(&a->done, 1, memory_order_release);
    return NULL;
}

static int engine_cleanup_inflight_child(const test_engine_api *api,
                                         const char *guest_so)
{
    weft_engine_config cfg;
    weft_engine *e = NULL;
    void *h = NULL;
    void *call_scale = NULL;
    cleanup_call_arg ca;
    cleanup_engine_arg ea;
    pthread_t call_th, cleanup_th;
    uint64_t deadline;

    memset(&cfg, 0, sizeof(cfg));
    cfg.struct_size = sizeof(cfg);
    cfg.abi_version = WEFT_ABI_VERSION;
    cfg.dynarec = 0;
    cfg.exit_policy = WEFT_EXIT_LINUX;
    atomic_store(&g_cleanup_host_entered, 0);
    atomic_store(&g_cleanup_host_release, 0);
    if (api->init(&cfg, &e) != WEFT_OK || e == NULL)
        return 1;
    h = api->dlopen(e, guest_so, RTLD_NOW);
    if (h == NULL) {
        api->cleanup(e);
        return 2;
    }
    call_scale = api->dlsym(e, h, "call_host_scale");
    if (call_scale == NULL || api->make_bridge(
                                  e, (const void *)&eng_host_cleanup_block,
                                  "iFi", 991) == NULL) {
        api->dlclose(e, h);
        api->cleanup(e);
        return 3;
    }
    ca.api = api;
    ca.e = e;
    ca.guest_fn = call_scale;
    ca.rc = -999;
    ca.value = 0;
    if (pthread_create(&call_th, NULL, cleanup_guest_call_thread, &ca) != 0) {
        api->dlclose(e, h);
        api->cleanup(e);
        return 4;
    }
    deadline = callback_mono_ms() + 3000;
    while (!atomic_load_explicit(&g_cleanup_host_entered,
                                 memory_order_acquire)) {
        if (callback_mono_ms() >= deadline) {
            atomic_store(&g_cleanup_host_release, 1);
            pthread_join(call_th, NULL);
            api->dlclose(e, h);
            api->cleanup(e);
            return 5;
        }
        usleep(1000);
    }

    /* Run engine cleanup while the host callback (and therefore the callback
     * bridge entry record) is still in flight. Cleanup must not free the
     * bridge record/context out from under the active call; release the host
     * after a bounded wait if cleanup legitimately blocks waiting for it. */
    ea.api = api;
    ea.e = e;
    atomic_store(&ea.done, 0);
    if (pthread_create(&cleanup_th, NULL, cleanup_engine_thread, &ea) != 0) {
        atomic_store(&g_cleanup_host_release, 1);
        pthread_join(call_th, NULL);
        api->dlclose(e, h);
        api->cleanup(e);
        return 6;
    }
    deadline = callback_mono_ms() + 300;
    while (!atomic_load_explicit(&ea.done, memory_order_acquire) &&
           callback_mono_ms() < deadline)
        usleep(1000);
    atomic_store_explicit(&g_cleanup_host_release, 1,
                          memory_order_release);
    pthread_join(call_th, NULL);
    pthread_join(cleanup_th, NULL);
    return 0;
}

static int run_engine_cleanup_probe_fork(const test_engine_api *api,
                                         const char *guest_so)
{
    pid_t pid = fork();
    int status = 0;
    uint64_t deadline;
    int timed_out = 0;

    if (pid < 0) {
        fprintf(stderr, "FAIL bridge.engine LIF-14: fork failed\n");
        return 0;
    }
    if (pid == 0) {
        int rc;
        (void)setpgid(0, 0);
        alarm(15);
        rc = engine_cleanup_inflight_child(api, guest_so);
        _exit(rc);
    }
    (void)setpgid(pid, pid);
    deadline = callback_mono_ms() + 10000;
    for (;;) {
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid)
            break;
        if (r < 0) {
            fprintf(stderr, "FAIL bridge.engine LIF-14: waitpid failed\n");
            return 0;
        }
        if (callback_mono_ms() >= deadline) {
            timed_out = 1;
            (void)kill(-pid, SIGKILL);
            (void)kill(pid, SIGKILL);
            (void)waitpid(pid, &status, 0);
            break;
        }
        usleep(1000);
    }
    (void)kill(-pid, SIGKILL);
    if (timed_out) {
        fprintf(stderr,
                "RED 3.2 LIF-14: engine cleanup with in-flight bridge "
                "invocation timed out (deadlock/hang)\n");
        return 0;
    }
    if (WIFEXITED(status)) {
        if (WEXITSTATUS(status) != 0) {
            fprintf(stderr,
                    "RED 3.2 LIF-14: engine cleanup with in-flight bridge "
                    "failed exit=%d\n",
                    WEXITSTATUS(status));
            return 0;
        }
        return 1;
    }
    if (WIFSIGNALED(status)) {
        fprintf(stderr,
                "RED 3.2 LIF-14: engine cleanup with in-flight bridge crashed "
                "(signal=%d)\n",
                WTERMSIG(status));
        return 0;
    }
    return 0;
}

static void test_real_engine_integration(void)
{
    void *lib = NULL;
    test_engine_api api;
    char src_path[PATH_MAX], so_path[PATH_MAX];
    int built;

    if (test_force_no_engine()) {
        printf("[SKIP] bridge.engine: WEFT_FORCE_NO_ENGINE is set; engine "
               "integration not run\n");
        g_skipped++;
        return;
    }
    lib = open_real_engine();
    if (lib == NULL) {
        printf("[SKIP] bridge.engine: libweft-engine.so not available (%s)\n",
               dlerror());
        g_skipped++;
        return;
    }
    if (!load_engine_api(lib, &api)) {
        fprintf(stderr,
                "FAIL bridge.engine: libweft-engine.so missing callback "
                "bridge production hooks\n");
        g_fail++;
        dlclose(lib);
        return;
    }
    if (!test_zig_available()) {
        printf("[SKIP] bridge.engine: zig not available (set "
               "WEFT_FORCE_NO_ZIG to force)\n");
        g_skipped++;
        dlclose(lib);
        return;
    }
    built = build_engine_guest(src_path, sizeof(src_path), so_path,
                               sizeof(so_path));
    if (built <= 0) {
        if (built == 0)
            g_skipped++; /* explicit SKIP recorded above */
        else
            g_fail++;
        dlclose(lib);
        return;
    }

    run_engine_integration_mode(&api, so_path, 0);
    run_engine_integration_mode(&api, so_path, 1);
    CHECK(run_engine_cleanup_probe_fork(&api, so_path));

    bridge_cleanup_temp();
    dlclose(lib);
}

/* ------------------------------------------------------------------------- */
/* Task 2.1 red contract (design D2): callback module engine bridge          */
/* ------------------------------------------------------------------------- */

typedef weft_ctx *(*d2cb_load_fn)(const weft_config *);
typedef int (*d2cb_unload_fn)(weft_ctx *);
typedef int (*d2cb_register_fn)(weft_ctx *, const void *, const char *,
                                const char *);
typedef const char *(*d2cb_dlerror_fn)(weft_ctx *);
typedef int (*mock_counter_fn)(void);

static int d2cb_dummy_host_a(int x)
{
    return x + 1;
}

static int d2cb_dummy_host_b(int x)
{
    return x + 2;
}

/* Task 2.3 D1 red contract: singleton context + shared callback namespace.
 * With the old multi-ctx model two weft_load() calls return distinct handles
 * with independent registries, so the same hostfunc name can be registered
 * against two different entries on "different contexts". The singleton
 * contract requires the same pointer/refcount and a name conflict. */
static int d3_child_cross_ctx_conflict(const char *dir)
{
    char libpath[1200];
    void *lh;
    d2cb_load_fn load_fn;
    d2cb_unload_fn unload_fn;
    d2cb_register_fn register_fn;
    d2cb_dlerror_fn dlerror_fn;
    weft_ctx *w1;
    weft_ctx *w2;
    const void *entry_a = (const void *)(uintptr_t)&d2cb_dummy_host_a;
    const void *entry_b = (const void *)(uintptr_t)&d2cb_dummy_host_b;
    int rc1;
    int rc2;
    int bad = 0;

    alarm(25);
    snprintf(libpath, sizeof(libpath), "%s/libweft.so", dir);
    lh = dlopen(libpath, RTLD_NOW | RTLD_LOCAL);
    if (lh == NULL) {
        fprintf(stderr, "callback D1 child: dlopen %s failed: %s\n",
                libpath, dlerror());
        return 1;
    }
    load_fn = (d2cb_load_fn)dlsym(lh, "weft_load");
    unload_fn = (d2cb_unload_fn)dlsym(lh, "weft_unload");
    register_fn = (d2cb_register_fn)dlsym(lh, "weft_register_hostfunc");
    dlerror_fn = (d2cb_dlerror_fn)dlsym(lh, "weft_dlerror");
    if (!load_fn || !unload_fn || !register_fn || !dlerror_fn) {
        fprintf(stderr, "callback D1 child: missing libweft API symbols\n");
        dlclose(lh);
        return 2;
    }
    w1 = load_fn(NULL);
    if (w1 == NULL) {
        fprintf(stderr, "callback D1 child: first weft_load failed: %s\n",
                dlerror_fn(NULL) ? dlerror_fn(NULL) : "(no error)");
        dlclose(lh);
        return 3;
    }
    w2 = load_fn(NULL);
    if (w2 == NULL) {
        fprintf(stderr, "callback D1 child: second weft_load failed: %s\n",
                dlerror_fn(NULL) ? dlerror_fn(NULL) : "(no error)");
        unload_fn(w1);
        dlclose(lh);
        return 4;
    }
    if (w2 != w1) {
        fprintf(stderr,
                "bridge_callback D1 RED: repeated weft_load returned distinct "
                "ctx pointers (%p != %p) instead of one singleton handle\n",
                (void *)w1, (void *)w2);
        bad = 1;
    }
    rc1 = register_fn(w1, entry_a, "d1_same_name", "iFi");
    if (rc1 != WEFT_OK) {
        fprintf(stderr,
                "callback D1 child: first hostfunc registration failed "
                "(rc=%d): %s\n",
                rc1, dlerror_fn(w1) ? dlerror_fn(w1) : "(no error)");
        bad = 1;
    }
    rc2 = register_fn(w2, entry_b, "d1_same_name", "iFi");
    if (w2 == w1) {
        if (rc2 == WEFT_OK) {
            fprintf(stderr,
                    "bridge_callback D1 RED: singleton context accepted the "
                    "same hostfunc name for a different entry (cross-ctx "
                    "namespace/search still present)\n");
            bad = 1;
        }
    } else {
        fprintf(stderr,
                "bridge_callback D1 RED: cross-ctx callback registration was "
                "allowed on separate handles (second rc=%d)\n", rc2);
        if (rc2 == WEFT_OK)
            bad = 1;
    }
    (void)unload_fn(w1);
    if (w2 != w1)
        (void)unload_fn(w2);
    else
        (void)unload_fn(w2);
    dlclose(lh);
    return bad ? 20 : 0;
}

/*
 * Scenario A:
 *   1. weft_load fails without engine; after full 13-symbol mock engine is
 *      installed, retrying weft_load succeeds (load-time retry).
 *   2. Unlink the engine file. First hostfunc registration must reuse the full
 *      table resolved by the unified bridge at load time and succeed; current
 *      callback_api.c instead performs its own $ORIGIN dlopen, fails and
 *      permanently caches g_engine_resolved=1 (red evidence).
 *   3. Restore the file and register a second hostfunc; must succeed too.
 */
static int d2cb_child_callback_bridge_contract(const char *dir,
                                               const char *engine_backup,
                                               const char *flag_file)
{
    char libpath[1200];
    char engine_dest[1200];
    void *lh;
    d2cb_load_fn load_fn;
    d2cb_unload_fn unload_fn;
    d2cb_register_fn register_fn;
    d2cb_dlerror_fn dlerror_fn;
    weft_ctx *w;
    const void *entry_a = (const void *)(uintptr_t)&d2cb_dummy_host_a;
    const void *entry_b = (const void *)(uintptr_t)&d2cb_dummy_host_b;
    int rc;
    const char *err;

    alarm(25);
    snprintf(libpath, sizeof(libpath), "%s/libweft.so", dir);
    snprintf(engine_dest, sizeof(engine_dest), "%s/libweft-engine.so", dir);
    lh = dlopen(libpath, RTLD_NOW | RTLD_LOCAL);
    if (lh == NULL) {
        fprintf(stderr, "callback D2 child: dlopen %s failed: %s\n", libpath,
                dlerror());
        return 1;
    }
    load_fn = (d2cb_load_fn)dlsym(lh, "weft_load");
    unload_fn = (d2cb_unload_fn)dlsym(lh, "weft_unload");
    register_fn = (d2cb_register_fn)dlsym(lh, "weft_register_hostfunc");
    dlerror_fn = (d2cb_dlerror_fn)dlsym(lh, "weft_dlerror");
    if (!load_fn || !unload_fn || !register_fn || !dlerror_fn) {
        fprintf(stderr,
                "callback D2 child: missing libweft API symbols\n");
        return 2;
    }

    w = load_fn(NULL);
    if (w != NULL) {
        fprintf(stderr,
                "callback D2 child: weft_load unexpectedly succeeded without "
                "any engine library\n");
        unload_fn(w);
        return 3;
    }
    if (mock_copy_file(engine_backup, engine_dest) != 0) {
        fprintf(stderr,
                "callback D2 child: cannot install full mock engine\n");
        return 4;
    }
    w = load_fn(NULL);
    if (w == NULL) {
        fprintf(stderr,
                "bridge_callback D2 RED: weft_load did not retry after engine "
                "library appeared: %s\n",
                dlerror_fn(NULL) ? dlerror_fn(NULL) : "(no dlerror)");
        return 10;
    }

    if (unlink(engine_dest) != 0) {
        fprintf(stderr, "callback D2 child: cannot unlink engine: %s\n",
                strerror(errno));
        return 5;
    }

    /* Under the unified bridge the registration uses the full table already
     * resolved at load and never reopens libweft-engine.so. The preloaded
     * interposer fails any late per-module dlopen while the flag exists, so
     * current callback_api.c latches its empty g_engine_resolved=1 state. */
    if (mock_touch_file(flag_file) != 0) {
        fprintf(stderr, "callback D2 child: cannot create dlopen flag file\n");
        return 8;
    }
    rc = register_fn(w, entry_a, "d2_host_a", "iFi");
    unlink(flag_file);
    if (rc != WEFT_OK) {
        err = dlerror_fn(w);
        fprintf(stderr,
                "callback D2 child: first registration with per-module "
                "dlopen failure failed (rc=%d): %s\n",
                rc, err ? err : "(no dlerror)");
    }
    if (mock_copy_file(engine_backup, engine_dest) != 0) {
        fprintf(stderr, "callback D2 child: cannot restore mock engine\n");
        return 6;
    }
    {
        int rc2 = register_fn(w, entry_b, "d2_host_b", "iFi");
        if (rc != WEFT_OK || rc2 != WEFT_OK) {
            const char *e2 = dlerror_fn(w);
            fprintf(stderr,
                    "bridge_callback D2 RED: callback module did not reuse "
                    "the full-table bridge resolved at weft_load and "
                    "permanently cached its own resolution failure "
                    "(first rc=%d, retry rc=%d): %s\n",
                    rc, rc2, e2 ? e2 : "(no dlerror)");
            unload_fn(w);
            return 20;
        }
    }
    if (unload_fn(w) != WEFT_OK) {
        fprintf(stderr, "callback D2 child: weft_unload failed\n");
        return 7;
    }
    dlclose(lh);
    return 0;
}

/* Scenario B: partial engine missing weft_engine_call must be rejected at
 * weft_load by the full-table bridge; its callback hooks must not be called. */
static int d2cb_child_callback_incomplete_engine(const char *dir)
{
    char libpath[1200];
    char engpath[1200];
    void *lh;
    void *eh;
    d2cb_load_fn load_fn;
    d2cb_unload_fn unload_fn;
    d2cb_register_fn register_fn;
    d2cb_dlerror_fn dlerror_fn;
    mock_counter_fn resolver_calls_fn = NULL;
    mock_counter_fn bridge_calls_fn = NULL;
    weft_ctx *w;
    const void *entry_a = (const void *)(uintptr_t)&d2cb_dummy_host_a;
    int rc;
    const char *err;

    alarm(25);
    snprintf(libpath, sizeof(libpath), "%s/libweft.so", dir);
    snprintf(engpath, sizeof(engpath), "%s/libweft-engine.so", dir);
    lh = dlopen(libpath, RTLD_NOW | RTLD_LOCAL);
    if (lh == NULL) {
        fprintf(stderr, "callback incomplete child: dlopen %s failed: %s\n",
                libpath, dlerror());
        return 1;
    }
    load_fn = (d2cb_load_fn)dlsym(lh, "weft_load");
    unload_fn = (d2cb_unload_fn)dlsym(lh, "weft_unload");
    register_fn = (d2cb_register_fn)dlsym(lh, "weft_register_hostfunc");
    dlerror_fn = (d2cb_dlerror_fn)dlsym(lh, "weft_dlerror");
    if (!load_fn || !unload_fn || !register_fn || !dlerror_fn) {
        fprintf(stderr,
                "callback incomplete child: missing libweft API symbols\n");
        return 2;
    }

    w = load_fn(NULL);
    if (w != NULL) {
        rc = register_fn(w, entry_a, "d2_incomplete_host", "iFi");
        fprintf(stderr,
                "bridge_callback D2 RED: incomplete mock engine missing "
                "weft_engine_call was accepted through a partial symbol table "
                "(weft_load=%p register rc=%d)\n", w, rc);
        unload_fn(w);
        return 30;
    }
    err = dlerror_fn(NULL);
    if (err == NULL || err[0] == '\0') {
        fprintf(stderr,
                "callback incomplete child: load failure had no diagnostic\n");
        return 31;
    }
    eh = dlopen(engpath, RTLD_NOW | RTLD_LOCAL);
    if (eh != NULL) {
        resolver_calls_fn =
            (mock_counter_fn)dlsym(eh, "mock_engine_set_resolver_calls");
        bridge_calls_fn =
            (mock_counter_fn)dlsym(eh, "mock_engine_make_bridge_calls");
        if ((resolver_calls_fn != NULL && resolver_calls_fn() != 0) ||
            (bridge_calls_fn != NULL && bridge_calls_fn() != 0)) {
            fprintf(stderr,
                    "bridge_callback D2 RED: callback hooks were invoked for "
                    "an incomplete engine (resolver=%d bridge=%d)\n",
                    resolver_calls_fn ? resolver_calls_fn() : -1,
                    bridge_calls_fn ? bridge_calls_fn() : -1);
            return 32;
        }
        dlclose(eh);
    }
    dlclose(lh);
    return 0;
}

static int d2cb_run_child_mode(void)
{
    const char *mode = getenv("WEFT_D2_MODE");
    const char *dir = getenv("WEFT_D2_DIR");
    const char *backup = getenv("WEFT_D2_ENGINE_BACKUP");
    const char *flag = getenv("WEFT_D2_FAIL_ENGINE_FLAG");

    if (mode == NULL || dir == NULL)
        return 126;
    if (strcmp(mode, "callback_bridge") == 0)
        return d2cb_child_callback_bridge_contract(dir, backup, flag);
    if (strcmp(mode, "callback_incomplete") == 0)
        return d2cb_child_callback_incomplete_engine(dir);
    if (strcmp(mode, "cross_ctx") == 0)
        return d3_child_cross_ctx_conflict(dir);
    return 127;
}

static void test_d2_engine_bridge_retry_contract(void)
{
    char tmpdir[512];
    char cache_dir[1200];
    char incomplete_dir[1200];
    char libweft_src[1024];
    char engine_src[1200];
    char preload_src[1200];
    char engine_backup[1200];
    char incomplete_so[1200];
    char preload_so[1200];
    char flag_file[1200];
    char dest[1200];
    const char *root = mock_repo_root();
    int status;

    if (!mock_make_tmpdir("weft_cb_d2", tmpdir, sizeof(tmpdir))) {
        fprintf(stderr,
                "bridge_callback D2 setup: cannot create temp dir under "
                "TMPDIR=%s\n",
                getenv("TMPDIR") ? getenv("TMPDIR") : "(unset)");
        CHECK(0);
        return;
    }
    snprintf(cache_dir, sizeof(cache_dir), "%s/cache", tmpdir);
    snprintf(incomplete_dir, sizeof(incomplete_dir), "%s/incomplete", tmpdir);
    if (mkdir(cache_dir, 0700) != 0 || mkdir(incomplete_dir, 0700) != 0) {
        fprintf(stderr,
                "bridge_callback D2 setup: mkdir failed under TMPDIR=%s: %s\n",
                getenv("TMPDIR") ? getenv("TMPDIR") : "(unset)",
                strerror(errno));
        CHECK(0);
        mock_remove_tree(tmpdir);
        return;
    }
    if (!mock_find_build_file("libweft.so", libweft_src,
                              sizeof(libweft_src))) {
        fprintf(stderr, "bridge_callback D2 setup: libweft.so not found\n");
        CHECK(0);
        mock_remove_tree(tmpdir);
        return;
    }
    snprintf(engine_src, sizeof(engine_src),
             "%s/tests/fixtures/mock_engine/mock_engine.c", root);
    snprintf(preload_src, sizeof(preload_src),
             "%s/tests/fixtures/mock_engine/mock_dlopen_preload.c", root);
    snprintf(engine_backup, sizeof(engine_backup), "%s/full_engine.so", tmpdir);
    snprintf(incomplete_so, sizeof(incomplete_so), "%s/incomplete_engine.so",
             tmpdir);
    snprintf(preload_so, sizeof(preload_so), "%s/mock_dlopen_preload.so",
             tmpdir);
    snprintf(flag_file, sizeof(flag_file), "%s/fail_engine_dlopen.flag",
             tmpdir);
    if (mock_compile_shared(engine_src, engine_backup, "") != 0 ||
        mock_compile_shared(engine_src, incomplete_so, "-DMOCK_OMIT_CALL") !=
            0 ||
        mock_compile_shared(preload_src, preload_so, "") != 0) {
        fprintf(stderr,
                "bridge_callback D2 setup: failed to compile mock fixtures\n");
        CHECK(0);
        mock_remove_tree(tmpdir);
        return;
    }
    snprintf(dest, sizeof(dest), "%s/libweft.so", cache_dir);
    if (mock_copy_file(libweft_src, dest) != 0) {
        CHECK(0);
        mock_remove_tree(tmpdir);
        return;
    }
    snprintf(dest, sizeof(dest), "%s/libweft.so", incomplete_dir);
    if (mock_copy_file(libweft_src, dest) != 0) {
        CHECK(0);
        mock_remove_tree(tmpdir);
        return;
    }
    snprintf(dest, sizeof(dest), "%s/libweft-engine.so", incomplete_dir);
    if (mock_copy_file(incomplete_so, dest) != 0) {
        CHECK(0);
        mock_remove_tree(tmpdir);
        return;
    }

    fflush(NULL);
    status = mock_run_self_mode("callback_bridge", cache_dir, engine_backup,
                                flag_file, preload_so, 30000);
    if (status == -2)
        fprintf(stderr, "D2 callback bridge: child timed out\n");
    else if (status >= 0 && WIFSIGNALED(status))
        fprintf(stderr, "D2 callback bridge: child died by signal %d\n",
                WTERMSIG(status));
    CHECK(mock_status_ok(status));

    fflush(NULL);
    status = mock_run_self_mode("callback_incomplete", incomplete_dir, NULL,
                                flag_file, preload_so, 30000);
    if (status == -2)
        fprintf(stderr, "D2 callback incomplete: child timed out\n");
    else if (status >= 0 && WIFSIGNALED(status))
        fprintf(stderr, "D2 callback incomplete: child died by signal %d\n",
                WTERMSIG(status));
    CHECK(mock_status_ok(status));

    mock_remove_tree(tmpdir);
}

static void test_d1_cross_ctx_callback_isolation(void)
{
    char tmpdir[512];
    char dir[1200];
    char libweft_src[1024];
    char engine_src[1200];
    char engine_so[1200];
    char dest[1200];
    const char *root = mock_repo_root();
    int status;

    if (!mock_make_tmpdir("weft_cb_d1", tmpdir, sizeof(tmpdir))) {
        fprintf(stderr,
                "bridge_callback D1 setup: cannot create temp dir under "
                "TMPDIR=%s\n",
                getenv("TMPDIR") ? getenv("TMPDIR") : "(unset)");
        CHECK(0);
        return;
    }
    snprintf(dir, sizeof(dir), "%s/dir", tmpdir);
    if (mkdir(dir, 0700) != 0) {
        fprintf(stderr, "bridge_callback D1 setup: mkdir failed: %s\n",
                strerror(errno));
        CHECK(0);
        mock_remove_tree(tmpdir);
        return;
    }
    if (!mock_find_build_file("libweft.so", libweft_src,
                              sizeof(libweft_src))) {
        fprintf(stderr, "bridge_callback D1 setup: libweft.so not found\n");
        CHECK(0);
        mock_remove_tree(tmpdir);
        return;
    }
    snprintf(engine_src, sizeof(engine_src),
             "%s/tests/fixtures/mock_engine/mock_engine.c", root);
    snprintf(engine_so, sizeof(engine_so), "%s/libweft-engine.so", dir);
    if (mock_compile_shared(engine_src, engine_so, "") != 0) {
        fprintf(stderr,
                "bridge_callback D1 setup: failed to compile mock engine\n");
        CHECK(0);
        mock_remove_tree(tmpdir);
        return;
    }
    snprintf(dest, sizeof(dest), "%s/libweft.so", dir);
    if (mock_copy_file(libweft_src, dest) != 0) {
        CHECK(0);
        mock_remove_tree(tmpdir);
        return;
    }

    fflush(NULL);
    status = mock_run_self_mode("cross_ctx", dir, NULL, NULL, NULL, 30000);
    if (status == -2)
        fprintf(stderr, "D1 callback cross-ctx: child timed out\n");
    else if (status >= 0 && WIFSIGNALED(status))
        fprintf(stderr, "D1 callback cross-ctx: child died by signal %d\n",
                WTERMSIG(status));
    CHECK(mock_status_ok(status));
    mock_remove_tree(tmpdir);
}

static void test_cif_cache_cleanup_on_unregister(void)
{
    weft_registry *reg = NULL;
    weft_sig_parsed *p = NULL;
    weft_stub_cif *cif = NULL;
    weft_stub_cif_cache_stats before;
    weft_stub_cif_cache_stats seeded;
    weft_stub_cif_cache_stats after;
    char err[128];

    CHECK_RC(weft_registry_create(&reg), WEFT_OK);
    if (reg == NULL)
        return;
    CHECK_RC(weft_hostfunc_register(reg, (const void *)&host_add3,
                                    "cache_unreg", "iFiii", NULL),
             WEFT_OK);
    weft_stub_cif_cache_clear();
    weft_stub_cif_cache_stats_get(&before);
    CHECK(parse_ok("iFiii", &p) == WEFT_OK);
    err[0] = '\0';
    CHECK(weft_stub_cif_from_sig_cached(p, &cif, err, sizeof(err)) ==
          WEFT_OK);
    CHECK(cif != NULL);
    weft_stub_cif_destroy(cif);
    weft_sig_free(p);
    weft_stub_cif_cache_stats_get(&seeded);
    CHECK(seeded.entries == 1);
    CHECK(seeded.live_cifs == before.live_cifs + 1);
    CHECK_RC(weft_hostfunc_unregister(reg, (const void *)&host_add3,
                                      "cache_unreg"),
             WEFT_OK);
    weft_stub_cif_cache_stats_get(&after);
    CHECK(after.entries == 0);
    CHECK(after.clears == seeded.clears + 1);
    CHECK(after.live_cifs == before.live_cifs);
    weft_registry_destroy(reg);
}

int main(void)
{
    if (getenv("WEFT_D2_MODE") != NULL)
        return d2cb_run_child_mode();

    test_d1_cross_ctx_callback_isolation();
    test_d2_engine_bridge_retry_contract();
    test_scalars_pointers();
    test_register_overflow();
    test_structs_and_sret();
    test_long_double();
    test_custom_mem_ops();
    test_errors();
    test_varargs_runtime_callback();
    test_reentrancy();
    test_multithread();
    test_lifecycle_reuse();
    test_cif_cache_cleanup_on_unregister();
    test_runtime_signature_tail_v_rejected_direct();
    test_real_engine_integration();

    if (g_fail != 0) {
        fprintf(stderr,
                "bridge callback tests: %d passed, %d failed, %d skipped\n",
                g_pass, g_fail, g_skipped);
        return 1;
    }
    printf("bridge callback tests: %d passed, %d failed, %d skipped\n",
           g_pass, g_fail, g_skipped);
    return g_skipped > 0 ? WEFT_TEST_SKIP_RETURN_CODE : 0;
}
