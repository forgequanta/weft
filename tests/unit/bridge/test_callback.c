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
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "bridge/weft_bridge.h"
#include "bridge/vaargs.h"
#include "abi/classify.h"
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
    weft_abi_value ret;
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
    CHECK_RC(weft_hostfunc_find_by_token(reg, token, &ent), WEFT_OK);
    CHECK(ent != NULL);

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
static test_engine_call_fn g_eng_call = NULL;

static int eng_host_scale(int x)
{
    return x * 10 + 7;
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
    "}\n";

static int build_engine_guest(char *src_path, size_t src_cap, char *so_path,
                              size_t so_cap)
{
    FILE *fp;
    char cmd[PATH_MAX * 4];
    if (system("command -v zig >/dev/null 2>&1") != 0) {
        printf("[SKIP] bridge.engine: zig not found; guest fixture not built\n");
        return 0;
    }
    snprintf(src_path, src_cap, "/tmp/weft_bridge_guest_%ld.c", (long)getpid());
    snprintf(so_path, so_cap, "/tmp/weft_bridge_guest_%ld.so", (long)getpid());
    fp = fopen(src_path, "w");
    if (fp == NULL) {
        printf("[SKIP] bridge.engine: cannot create %s (%s)\n", src_path,
               strerror(errno));
        return 0;
    }
    fputs(g_eng_guest_src, fp);
    fclose(fp);
    snprintf(cmd, sizeof(cmd),
             "zig cc -target x86_64-linux-gnu -shared -fPIC -O2 -o '%s' '%s'",
             so_path, src_path);
    if (system(cmd) != 0) {
        fprintf(stderr, "FAIL bridge.engine: zig guest compile failed\n");
        unlink(src_path);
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
    void *guest_add = NULL;
    int rc, ival = 0;
    double dval = 0.0;

    memset(&cfg, 0, sizeof(cfg));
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
    guest_add = api->dlsym(e, h, "add");
    CHECK(call_scale && call_combine && call_dscale && call_dcombine &&
              call_pair && call_pair_swap && call_mix && call_va &&
              call_ld_inc && guest_add);
    if (!call_scale || !call_combine || !call_dscale || !call_dcombine ||
        !call_pair || !call_pair_swap || !call_mix || !call_va ||
        !call_ld_inc || !guest_add) {
        api->dlclose(e, h);
        api->cleanup(e);
        return 0;
    }

    /* ---- A. scalar fallback without dispatcher ---- */
    {
        void *bad = api->make_bridge(e, (const void *)&eng_host_scale,
                                     "iFH{ii}", 900);
        CHECK(bad == NULL && api->dlerror(e)[0] != '\0');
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
            int ld_before = g_eng_ld_calls;
            CHECK(br_ld != NULL);
            CHECK_RC(weft_hostfunc_register_bridge(
                         reg, (const void *)&eng_host_ld_inc, "eng_ld", "DFD",
                         br_ld, 206, &ent),
                     WEFT_OK);
            rc = eng_call_ld_inc(api, e, call_ld_inc,
                                 (void *)&eng_host_ld_inc, &dval);
            CHECK(rc == WEFT_OK && dval == 5.5 &&
                  g_eng_ld_calls == ld_before + 1);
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

        /* fallback path still honours tombstone after dispatcher is cleared */
        CHECK_RC(api->set_dispatcher(e, NULL, NULL), WEFT_OK);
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

static void test_real_engine_integration(void)
{
    void *lib;
    test_engine_api api;
    char src_path[PATH_MAX], so_path[PATH_MAX];
    int built;

    lib = open_real_engine();
    if (lib == NULL) {
        printf("[SKIP] bridge.engine: libweft-engine.so not available (%s)\n",
               dlerror());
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
    built = build_engine_guest(src_path, sizeof(src_path), so_path,
                               sizeof(so_path));
    if (built <= 0) {
        if (built == 0)
            g_pass++; /* explicit SKIP recorded above */
        else
            g_fail++;
        dlclose(lib);
        return;
    }

    run_engine_integration_mode(&api, so_path, 0);
    run_engine_integration_mode(&api, so_path, 1);

    unlink(src_path);
    unlink(so_path);
    dlclose(lib);
}

int main(void)
{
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
    test_real_engine_integration();

    if (g_fail != 0) {
        fprintf(stderr, "bridge callback tests: %d passed, %d failed\n", g_pass,
                g_fail);
        return 1;
    }
    printf("bridge callback tests: %d passed, %d failed\n", g_pass, g_fail);
    return 0;
}
