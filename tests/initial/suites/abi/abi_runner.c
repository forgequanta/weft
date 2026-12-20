/*
 * Host runner for the Weft signature/ABI suite (task 3.6, TDD red contract).
 *
 * Links against $WEFT_BUILD_DIR/libweft.so, loads the zig-built x86_64 guest
 * fixtures (guest_abi.so / guest_va.so), calls every function through
 * weft_dlsym_with_signature() and checks deterministic results.  Each case is
 * fork-isolated by default; --no-fork runs cases in-process for debugging.
 */
#define _GNU_SOURCE 1

#include <dlfcn.h>
#include <errno.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "weft.h"

/* ------------------------------------------------------------------ */
/* Guest-compatible type layouts                                      */
/* ------------------------------------------------------------------ */

struct S8 { int32_t a; int32_t b; };
struct S8Mix { float a; float b; };
struct S12 { int32_t a; int32_t b; int32_t c; };
struct S16 { int64_t a; int64_t b; };
struct S16Mix { double a; double b; };
struct S16IF { int64_t i; double d; };
struct S16FI { double d; int64_t i; };
struct SInner { int32_t x; int32_t y; };
struct S16Nested { struct SInner in; int64_t z; };
struct S16Array { int32_t a[4]; };
union U8 { int64_t l; double d; };
struct S16Union { union U8 u; int64_t tail; };
struct BF { uint32_t a : 3; uint32_t : 2; uint32_t b : 5; uint32_t c : 22; };
struct BFSig { uint32_t raw; };
struct __attribute__((packed)) SPacked { int32_t a; int8_t b; int16_t c; };
struct __attribute__((aligned(16))) S16Aligned { int64_t a; int64_t b; };
struct S24 { int64_t a; int64_t b; int64_t c; };
struct S32 { int64_t a; int64_t b; int64_t c; int64_t d; };
struct S64 { int64_t v[8]; };

_Static_assert(sizeof(struct S8) == 8, "S8 layout");
_Static_assert(sizeof(struct S8Mix) == 8, "S8Mix layout");
_Static_assert(sizeof(struct S12) == 12, "S12 layout");
_Static_assert(sizeof(struct S16) == 16, "S16 layout");
_Static_assert(sizeof(struct S16Mix) == 16, "S16Mix layout");
_Static_assert(sizeof(struct S16IF) == 16, "S16IF layout");
_Static_assert(sizeof(struct S16FI) == 16, "S16FI layout");
_Static_assert(sizeof(struct S16Nested) == 16, "S16Nested layout");
_Static_assert(sizeof(struct S16Array) == 16, "S16Array layout");
_Static_assert(sizeof(union U8) == 8, "U8 layout");
_Static_assert(sizeof(struct S16Union) == 16, "S16Union layout");
_Static_assert(sizeof(struct BF) == 4, "BF layout");
_Static_assert(sizeof(struct SPacked) == 7, "SPacked layout");
_Static_assert(_Alignof(struct S16Aligned) == 16, "S16Aligned align");
_Static_assert(sizeof(struct S24) == 24, "S24 layout");
_Static_assert(sizeof(struct S32) == 32, "S32 layout");
_Static_assert(sizeof(struct S64) == 64, "S64 layout");

/* Task 4.5 large stack-argument layouts (also assert host/guest agreement). */
struct Big9K { int64_t v[9][128]; };
struct Big8K { int64_t v[4][256]; };
_Static_assert(sizeof(struct Big9K) == 9216, "Big9K layout");
_Static_assert(_Alignof(struct Big9K) == 8, "Big9K align");
_Static_assert(sizeof(struct Big8K) == 8192, "Big8K layout");
_Static_assert(_Alignof(struct Big8K) == 8, "Big8K align");
#define NBL_BIG9K \
    "H{H{L128}H{L128}H{L128}H{L128}H{L128}H{L128}H{L128}H{L128}H{L128}}"
#define NBL_BIG8K "H{H{L256}H{L256}H{L256}H{L256}}"

/* x86_64 SysV va_list layout used for direct 'A' tests. */
typedef struct {
    uint32_t gp_offset;
    uint32_t fp_offset;
    void *overflow_arg_area;
    void *reg_save_area;
} X64VaList;
_Static_assert(sizeof(X64VaList) == 24, "x86_64 va_list size");

/* ------------------------------------------------------------------ */
/* Test state / helpers                                               */
/* ------------------------------------------------------------------ */

static const char *g_abi_path;
static const char *g_va_path;
static const char *g_large_path;
static const char *g_x87_path;
static weft_ctx *g_w;
static void *g_abi;
static void *g_va;
static void *g_large;
static void *g_x87;
static int g_fail;
static int g_tamper;
static char g_msg[1024];

static void failf(const char *fmt, ...)
{
    va_list ap;
    if (g_fail == 0) {
        va_start(ap, fmt);
        vsnprintf(g_msg, sizeof(g_msg), fmt, ap);
        va_end(ap);
    }
    g_fail++;
}

#define CHECK(cond)                                                        \
    do {                                                                   \
        if (!(cond))                                                       \
            failf("%s:%d: check failed: %s", __func__, __LINE__, #cond);   \
    } while (0)

#define CHECK_INT(actual, expected)                                        \
    do {                                                                   \
        long long _a = (long long)(actual);                                \
        long long _e = (long long)(expected);                              \
        if (_a != _e)                                                      \
            failf("%s:%d: got %lld, expected %lld (%s)", __func__,         \
                  __LINE__, _a, _e, #actual);                              \
    } while (0)

#define CHECK_UINT(actual, expected)                                       \
    do {                                                                   \
        unsigned long long _a = (unsigned long long)(actual);              \
        unsigned long long _e = (unsigned long long)(expected);            \
        if (_a != _e)                                                      \
            failf("%s:%d: got %llu, expected %llu (%s)", __func__,         \
                  __LINE__, _a, _e, #actual);                              \
    } while (0)

#define CHECK_STR(actual, expected)                                        \
    do {                                                                   \
        const char *_a = (actual);                                         \
        const char *_e = (expected);                                       \
        if (_a == NULL || _e == NULL || strcmp(_a, _e) != 0)               \
            failf("%s:%d: got \"%s\", expected \"%s\"", __func__,          \
                  __LINE__, _a ? _a : "(null)", _e ? _e : "(null)");       \
    } while (0)

static void check_double(double actual, double expected, double eps,
                         const char *what)
{
    if (!(fabs(actual - expected) <= eps))
        failf("%s: got %.17g, expected %.17g", what, actual, expected);
}

static void check_ld(long double actual, long double expected,
                     const char *what)
{
    long double diff = actual - expected;
    if (diff < 0)
        diff = -diff;
    if (!(diff <= 1e-18L))
        failf("%s: got %.21Lg, expected %.21Lg", what, actual, expected);
}

#define RESOLVE(handle, name, sig, fntype, var)                            \
    __typeof__(fntype) var = NULL;                                         \
    do {                                                                   \
        void *_p = weft_dlsym_with_signature(g_w, (handle), (name),        \
                                             (sig));                       \
        if (_p == NULL) {                                                  \
            const char *_e = weft_dlerror(g_w);                            \
            failf("dlsym_with_signature(%s, %s) returned NULL: %s",        \
                  (name), (sig), _e ? _e : "(null)");                      \
            return;                                                        \
        }                                                                  \
        var = (__typeof__(fntype))_p;                                      \
    } while (0)

#define RESOLVE_ABI(name, sig, fntype, var)                                \
    RESOLVE(g_abi, name, sig, fntype, var)

#define RESOLVE_VA(name, sig, fntype, var)                                 \
    RESOLVE(g_va, name, sig, fntype, var)

#define RESOLVE_LARGE(name, sig, fntype, var)                              \
    RESOLVE(g_large, name, sig, fntype, var)

#define RESOLVE_X87(name, sig, fntype, var)                                \
    RESOLVE(g_x87, name, sig, fntype, var)

static int setup_libs(void)
{
    g_w = weft_load(NULL);
    if (g_w == NULL) {
        failf("weft_load(NULL) returned NULL");
        return -1;
    }
    g_abi = weft_dlopen(g_w, g_abi_path, RTLD_NOW);
    if (g_abi == NULL) {
        const char *e = weft_dlerror(g_w);
        failf("weft_dlopen(%s) returned NULL: %s", g_abi_path,
              e ? e : "(null)");
        return -1;
    }
    g_va = weft_dlopen(g_w, g_va_path, RTLD_NOW);
    if (g_va == NULL) {
        const char *e = weft_dlerror(g_w);
        failf("weft_dlopen(%s) returned NULL: %s", g_va_path,
              e ? e : "(null)");
        return -1;
    }
    if (g_large_path != NULL) {
        g_large = weft_dlopen(g_w, g_large_path, RTLD_NOW);
        if (g_large == NULL) {
            const char *e = weft_dlerror(g_w);
            failf("weft_dlopen(%s) returned NULL: %s", g_large_path,
                  e ? e : "(null)");
            return -1;
        }
    }
    if (g_x87_path != NULL) {
        g_x87 = weft_dlopen(g_w, g_x87_path, RTLD_NOW);
        if (g_x87 == NULL) {
            const char *e = weft_dlerror(g_w);
            failf("weft_dlopen(%s) returned NULL: %s", g_x87_path,
                  e ? e : "(null)");
            return -1;
        }
    }
    return 0;
}

static void teardown_libs(void)
{
    if (g_w != NULL) {
        if (g_abi != NULL)
            (void)weft_dlclose(g_w, g_abi);
        if (g_va != NULL)
            (void)weft_dlclose(g_w, g_va);
        if (g_large != NULL)
            (void)weft_dlclose(g_w, g_large);
        if (g_x87 != NULL)
            (void)weft_dlclose(g_w, g_x87);
        (void)weft_unload(g_w);
    }
    g_w = NULL;
    g_abi = NULL;
    g_va = NULL;
    g_large = NULL;
    g_x87 = NULL;
}

/* ------------------------------------------------------------------ */
/* Basic scalar / register / spill cases                              */
/* ------------------------------------------------------------------ */

static void test_hello(void)
{
    RESOLVE_ABI("abi_hello", "pFv", const char *(*)(void), fn);
    CHECK_STR(fn(), "hello from abi guest");
}

static void test_sum_i0(void)
{
    RESOLVE_ABI("abi_sum_i0", "iFv", int32_t (*)(void), fn);
    CHECK_INT(fn(), 0);
}

static void test_sum_i2(void)
{
    RESOLVE_ABI("abi_sum_i2", "iFii",
                int32_t (*)(int32_t, int32_t), fn);
    int32_t expected = 7 + (g_tamper ? 1 : 0);
    CHECK_INT(fn(3, 4), expected);
}

static void test_sum_i8(void)
{
    RESOLVE_ABI("abi_sum_i8", "iF" "iiiiiiii",
                int32_t (*)(int32_t, int32_t, int32_t, int32_t,
                            int32_t, int32_t, int32_t, int32_t), fn);
    CHECK_INT(fn(1, 2, 3, 4, 5, 6, 7, 8), 36);
}

static void test_sum_l8(void)
{
    RESOLVE_ABI("abi_sum_l8", "lF" "llllllll",
                int64_t (*)(int64_t, int64_t, int64_t, int64_t,
                            int64_t, int64_t, int64_t, int64_t), fn);
    int64_t scale = 0x100000000LL;
    int64_t r = fn(1 * scale, 2 * scale, 3 * scale, 4 * scale,
                   5 * scale, 6 * scale, 7 * scale, 8 * scale);
    CHECK_INT(r, 36 * scale);
}

static void test_float_d1(void)
{
    RESOLVE_ABI("abi_sum_d1", "dFd", double (*)(double), fn);
    check_double(fn(1.5), 1.5, 1e-12, "abi_sum_d1");
}

static void test_float_d10(void)
{
    RESOLVE_ABI("abi_sum_d10", "dF" "dddddddddd",
                double (*)(double, double, double, double, double,
                           double, double, double, double, double), fn);
    double r = fn(1.5, 3.0, 4.5, 6.0, 7.5, 9.0, 10.5, 12.0, 13.5, 15.0);
    check_double(r, 82.5, 1e-12, "abi_sum_d10");
}

static void test_float_f4(void)
{
    RESOLVE_ABI("abi_sum_f4", "fFffff",
                float (*)(float, float, float, float), fn);
    float r = fn(1.5f, 2.5f, 3.5f, 2.5f);
    if (fabsf(r - 10.0f) > 1e-5f)
        failf("abi_sum_f4: got %g, expected 10", (double)r);
}

static void test_mixed_spill(void)
{
    RESOLVE_ABI("abi_mix_args", "dF" "iiiiiiii" "dddddddddd",
                double (*)(int32_t, int32_t, int32_t, int32_t,
                           int32_t, int32_t, int32_t, int32_t,
                           double, double, double, double, double,
                           double, double, double, double, double), fn);
    double r = fn(1, 2, 3, 4, 5, 6, 7, 8,
                  1.5, 3.0, 4.5, 6.0, 7.5, 9.0, 10.5, 12.0, 13.5, 15.0);
    check_double(r, 36.0 + 82.5, 1e-12, "abi_mix_args");
}

static void test_stack_align(void)
{
    RESOLVE_ABI("abi_stack_align_check", "iFi",
                int32_t (*)(int32_t), check_fn);
    CHECK_INT(check_fn(10), 17);

    RESOLVE_ABI("abi_stack_align_spill", "iF" "iiiiiiii",
                int32_t (*)(int32_t, int32_t, int32_t, int32_t,
                            int32_t, int32_t, int32_t, int32_t), spill_fn);
    CHECK_INT(spill_fn(1, 2, 3, 4, 5, 6, 7, 8), 36);
}

static void test_small_ints(void)
{
    RESOLVE_ABI("abi_i8_add", "bFbb",
                int8_t (*)(int8_t, int8_t), f_i8_add);
    RESOLVE_ABI("abi_u8_add", "BFBB",
                uint8_t (*)(uint8_t, uint8_t), f_u8_add);
    RESOLVE_ABI("abi_i16_add", "sFss",
                int16_t (*)(int16_t, int16_t), f_i16_add);
    RESOLVE_ABI("abi_u16_add", "SFSS",
                uint16_t (*)(uint16_t, uint16_t), f_u16_add);
    RESOLVE_ABI("abi_i32_add", "iFii",
                int32_t (*)(int32_t, int32_t), f_i32_add);
    RESOLVE_ABI("abi_u32_add", "IFII",
                uint32_t (*)(uint32_t, uint32_t), f_u32_add);
    RESOLVE_ABI("abi_bool_and", "BFBB",
                bool (*)(bool, bool), f_bool_and);
    RESOLVE_ABI("abi_bool_or", "BFBB",
                bool (*)(bool, bool), f_bool_or);
    RESOLVE_ABI("abi_i8_to_i32", "iFb",
                int32_t (*)(int8_t), f_i8_ext);
    RESOLVE_ABI("abi_u8_to_u32", "IFB",
                uint32_t (*)(uint8_t), f_u8_ext);
    RESOLVE_ABI("abi_i16_to_i32", "iFs",
                int32_t (*)(int16_t), f_i16_ext);
    RESOLVE_ABI("abi_u16_to_u32", "IFS",
                uint32_t (*)(uint16_t), f_u16_ext);
    RESOLVE_ABI("abi_bool_to_i32", "iFB",
                int32_t (*)(bool), f_bool_ext);

    CHECK_INT(f_i8_add(-100, 50), -50);
    CHECK_INT(f_u8_add(250, 10), 4);
    CHECK_INT(f_i16_add(-30000, 10000), -20000);
    CHECK_INT(f_u16_add(65000, 1000), 464);
    CHECK_INT(f_i32_add(-1000000000, 1000000000), 0);
    CHECK_UINT(f_u32_add(4000000000u, 500000000u),
               (uint32_t)(4000000000u + 500000000u));
    CHECK_INT(f_bool_and(true, true), 1);
    CHECK_INT(f_bool_and(true, false), 0);
    CHECK_INT(f_bool_or(false, true), 1);
    CHECK_INT(f_bool_or(false, false), 0);
    CHECK_INT(f_i8_ext(-5), -5);
    CHECK_UINT(f_u8_ext(250), 250);
    CHECK_INT(f_i16_ext(-12345), -12345);
    CHECK_UINT(f_u16_ext(60000), 60000);
    CHECK_INT(f_bool_ext(true), 1);
    CHECK_INT(f_bool_ext(false), 0);
}

/* ------------------------------------------------------------------ */
/* Struct / union / bitfield / sret / packed cases                    */
/* ------------------------------------------------------------------ */

static void test_struct_s8(void)
{
    RESOLVE_ABI("abi_s8_sum", "iFH{ii}",
                int32_t (*)(struct S8), sum_fn);
    RESOLVE_ABI("abi_s8_make", "H{ii}Fii",
                struct S8 (*)(int32_t, int32_t), make_fn);
    struct S8 s = make_fn(7, 11);
    CHECK_INT(s.a, 7);
    CHECK_INT(s.b, 11);
    CHECK_INT(sum_fn(s), 7 * 3 + 11);
}

static void test_struct_s8mix(void)
{
    RESOLVE_ABI("abi_s8mix_sum", "dFH{ff}",
                double (*)(struct S8Mix), sum_fn);
    RESOLVE_ABI("abi_s8mix_make", "H{ff}Fff",
                struct S8Mix (*)(float, float), make_fn);
    struct S8Mix s = make_fn(1.5f, 2.25f);
    CHECK(fabsf(s.a - 1.5f) < 1e-6f);
    CHECK(fabsf(s.b - 2.25f) < 1e-6f);
    check_double(sum_fn(s), 6.0, 1e-6, "abi_s8mix_sum");
}

static void test_struct_s12(void)
{
    RESOLVE_ABI("abi_s12_sum", "iFH{iii}",
                int32_t (*)(struct S12), sum_fn);
    RESOLVE_ABI("abi_s12_make", "H{iii}Fiii",
                struct S12 (*)(int32_t, int32_t, int32_t), make_fn);
    struct S12 s = make_fn(7, 8, 9);
    CHECK_INT(s.a, 7);
    CHECK_INT(s.b, 8);
    CHECK_INT(s.c, 9);
    CHECK_INT(sum_fn(s), 789);
}

static void test_struct_s16(void)
{
    RESOLVE_ABI("abi_s16_sum", "lFH{ll}",
                int64_t (*)(struct S16), sum_fn);
    RESOLVE_ABI("abi_s16_make", "H{ll}Fll",
                struct S16 (*)(int64_t, int64_t), make_fn);
    struct S16 s = make_fn(11, 22);
    CHECK_INT(s.a, 11);
    CHECK_INT(s.b, 22);
    CHECK_INT(sum_fn(s), 132);
}

static void test_struct_s16mix(void)
{
    RESOLVE_ABI("abi_s16mix_sum", "dFH{dd}",
                double (*)(struct S16Mix), sum_fn);
    RESOLVE_ABI("abi_s16mix_make", "H{dd}Fdd",
                struct S16Mix (*)(double, double), make_fn);
    struct S16Mix s = make_fn(1.5, 2.25);
    check_double(s.a, 1.5, 1e-12, "s16mix.a");
    check_double(s.b, 2.25, 1e-12, "s16mix.b");
    check_double(sum_fn(s), 5.25, 1e-12, "abi_s16mix_sum");
}

static void test_struct_s16if(void)
{
    RESOLVE_ABI("abi_s16if_sum", "dFH{ld}",
                double (*)(struct S16IF), sum_fn);
    RESOLVE_ABI("abi_s16if_make", "H{ld}Fld",
                struct S16IF (*)(int64_t, double), make_fn);
    struct S16IF s = make_fn(10, 2.5);
    CHECK_INT(s.i, 10);
    check_double(s.d, 2.5, 1e-12, "s16if.d");
    check_double(sum_fn(s), 17.5, 1e-12, "abi_s16if_sum");
}

static void test_struct_s16fi(void)
{
    RESOLVE_ABI("abi_s16fi_sum", "dFH{dl}",
                double (*)(struct S16FI), sum_fn);
    RESOLVE_ABI("abi_s16fi_make", "H{dl}Fdl",
                struct S16FI (*)(double, int64_t), make_fn);
    struct S16FI s = make_fn(2.5, 10);
    check_double(s.d, 2.5, 1e-12, "s16fi.d");
    CHECK_INT(s.i, 10);
    check_double(sum_fn(s), 12.5, 1e-12, "abi_s16fi_sum");
}

static void test_struct_s16nested(void)
{
    RESOLVE_ABI("abi_s16nested_sum", "lFH{H{ii}l}",
                int64_t (*)(struct S16Nested), sum_fn);
    RESOLVE_ABI("abi_s16nested_make", "H{H{ii}l}Fiil",
                struct S16Nested (*)(int32_t, int32_t, int64_t), make_fn);
    struct S16Nested s = make_fn(3, 4, 500);
    CHECK_INT(s.in.x, 3);
    CHECK_INT(s.in.y, 4);
    CHECK_INT(s.z, 500);
    CHECK_INT(sum_fn(s), 3900);
}

static void test_struct_s16array(void)
{
    RESOLVE_ABI("abi_s16array_sum", "iFH{i4}",
                int32_t (*)(struct S16Array), sum_fn);
    RESOLVE_ABI("abi_s16array_make", "H{i4}Fiiii",
                struct S16Array (*)(int32_t, int32_t, int32_t, int32_t),
                make_fn);
    struct S16Array s = make_fn(1, 2, 3, 4);
    CHECK_INT(s.a[0], 1);
    CHECK_INT(s.a[1], 2);
    CHECK_INT(s.a[2], 3);
    CHECK_INT(s.a[3], 4);
    CHECK_INT(sum_fn(s), 30);
}

static void test_union(void)
{
    RESOLVE_ABI("abi_u8_make", "U{ld}Fl",
                union U8 (*)(int64_t), make_fn);
    RESOLVE_ABI("abi_u8_get", "lFU{ld}",
                int64_t (*)(union U8), get_fn);
    RESOLVE_ABI("abi_u8_as_double", "dFU{ld}",
                double (*)(union U8), dbl_fn);
    RESOLVE_ABI("abi_s16union_sum", "lFH{U{ld}l}",
                int64_t (*)(struct S16Union), sum_fn);
    RESOLVE_ABI("abi_s16union_make", "H{U{ld}l}Fll",
                struct S16Union (*)(int64_t, int64_t), make_fn2);

    union U8 u = make_fn(0x1122334455667788LL);
    CHECK_INT(u.l, 0x1122334455667788LL);
    CHECK_INT(get_fn(u), 0x1122334455667788LL);
    union U8 ud;
    memset(&ud, 0, sizeof(ud));
    ud.d = 2.5;
    check_double(dbl_fn(ud), 2.5, 1e-12, "abi_u8_as_double");

    struct S16Union su = make_fn2(1000, 234);
    CHECK_INT(su.u.l, 1000);
    CHECK_INT(su.tail, 234);
    CHECK_INT(sum_fn(su), 1234);
}

static void test_bitfield(void)
{
    RESOLVE_ABI("abi_bf_make", "H{I}Fiii",
                struct BFSig (*)(int32_t, int32_t, int32_t), make_fn);
    RESOLVE_ABI("abi_bf_sum", "iFH{I}",
                int32_t (*)(struct BFSig), sum_fn);

    struct BFSig s = make_fn(5, 17, 0x12345);
    uint32_t expected_raw = 5u | (17u << 5) | (0x12345u << 10);
    CHECK_UINT(s.raw, expected_raw);
    CHECK_INT(sum_fn(s), 5 * 100 + 17 * 10 + 0x12345);
}

static void test_packed_aligned(void)
{
    RESOLVE_ABI("abi_packed_sum", "iFp",
                int32_t (*)(const struct SPacked *), packed_fn);
    RESOLVE_ABI("abi_s16aligned_sum_ptr", "lFp",
                int64_t (*)(const struct S16Aligned *), aligned_fn);

    struct SPacked p = { 1000, -7, 3000 };
    CHECK_INT(packed_fn(&p), 1000 - 7000 + 6000000);

    struct S16Aligned a = { 7, 9 };
    CHECK_INT(aligned_fn(&a), 79);
}

static void test_struct_s24_sret(void)
{
    RESOLVE_ABI("abi_s24_sum", "lFH{lll}",
                int64_t (*)(struct S24), sum_fn);
    RESOLVE_ABI("abi_s24_make", "H{lll}Flll",
                struct S24 (*)(int64_t, int64_t, int64_t), make_fn);
    struct S24 s = make_fn(2, 3, 4);
    CHECK_INT(s.a, 2);
    CHECK_INT(s.b, 3);
    CHECK_INT(s.c, 4);
    CHECK_INT(sum_fn(s), 234);
}

static void test_struct_s32_sret(void)
{
    RESOLVE_ABI("abi_s32_sum", "lFH{llll}",
                int64_t (*)(struct S32), sum_fn);
    RESOLVE_ABI("abi_s32_make", "H{llll}Fllll",
                struct S32 (*)(int64_t, int64_t, int64_t, int64_t),
                make_fn);
    struct S32 s = make_fn(1, 2, 3, 4);
    CHECK_INT(s.a, 1);
    CHECK_INT(s.d, 4);
    CHECK_INT(sum_fn(s), 30);
}

static void test_struct_s64_sret(void)
{
    RESOLVE_ABI("abi_s64_sum", "lFH{l8}",
                int64_t (*)(struct S64), sum_fn);
    RESOLVE_ABI("abi_s64_make", "H{l8}Fl",
                struct S64 (*)(int64_t), make_fn);
    struct S64 s = make_fn(10);
    int64_t expected_sum = 0;
    int i;
    for (i = 0; i < 8; i++) {
        CHECK_INT(s.v[i], 10 + i);
        expected_sum += (int64_t)(10 + i) * (i + 1);
    }
    CHECK_INT(sum_fn(s), expected_sum);
}

static void test_inout(void)
{
    RESOLVE_ABI("abi_inout_i32", "vFpi",
                void (*)(int32_t *, int32_t), f_i32);
    RESOLVE_ABI("abi_inout_double", "vFpd",
                void (*)(double *, double), f_double);
    RESOLVE_ABI("abi_swap_i64", "vFpp",
                void (*)(int64_t *, int64_t *), f_swap);
    RESOLVE_ABI("abi_inout_struct", "iFpld",
                int32_t (*)(struct S16IF *, int64_t, double), f_struct);

    int32_t v = 10;
    f_i32(&v, -3);
    CHECK_INT(v, 7);

    double d = 1.25;
    f_double(&d, 4.0);
    check_double(d, 5.0, 1e-12, "abi_inout_double");

    int64_t a = 11, b = 22;
    f_swap(&a, &b);
    CHECK_INT(a, 22);
    CHECK_INT(b, 11);

    struct S16IF s = { 10, 2.5 };
    int32_t rc = f_struct(&s, 5, 1.5);
    CHECK_INT(s.i, 15);
    check_double(s.d, 4.0, 1e-12, "inout_struct.d");
    CHECK_INT(rc, 19);
}

static void test_long_double(void)
{
    RESOLVE_ABI("abi_ld_add", "DFDD",
                long double (*)(long double, long double), f_add);
    RESOLVE_ABI("abi_ld_mul", "DFDD",
                long double (*)(long double, long double), f_mul);
    RESOLVE_ABI("abi_ld_calc", "DFD",
                long double (*)(long double), f_calc);
    RESOLVE_ABI("abi_ld_const", "DFv",
                long double (*)(void), f_const);
    RESOLVE_ABI("abi_ld_gt_one", "iFD",
                int32_t (*)(long double), f_gt);

    check_ld(f_add(1.5L, 2.25L), 3.75L, "abi_ld_add");
    check_ld(f_mul(1.5L, -2.0L), -3.0L, "abi_ld_mul");
    check_ld(f_calc(4.0L), 8.5L, "abi_ld_calc");
    check_ld(f_const(), 3.14159265358979323846264338327950288L,
             "abi_ld_const");
    CHECK_INT(f_gt(0.5L), 0);
    CHECK_INT(f_gt(1.5L), 1);
}

/* ------------------------------------------------------------------ */
/* Variadic / va_list cases                                           */
/* ------------------------------------------------------------------ */

static void test_va_sum(void)
{
    RESOLVE_VA("va_sum", "iFi", int32_t (*)(int32_t), f0);
    CHECK_INT(f0(0), 0);

    RESOLVE_VA("va_sum", "iFiiiii",
               int32_t (*)(int32_t, int32_t, int32_t, int32_t, int32_t), f4);
    CHECK_INT(f4(4, 1, 2, 3, 4), 10);

    RESOLVE_VA("va_sum", "iF" "iiiiiiiii",
               int32_t (*)(int32_t, int32_t, int32_t, int32_t, int32_t,
                           int32_t, int32_t, int32_t, int32_t), f8);
    CHECK_INT(f8(8, 1, 2, 3, 4, 5, 6, 7, 8), 36);
}

static void test_va_many(void)
{
    RESOLVE_VA("va_many", "iF" "iiiiiiiiiiiii",
               int32_t (*)(int32_t, int32_t, int32_t, int32_t, int32_t,
                           int32_t, int32_t, int32_t, int32_t, int32_t,
                           int32_t, int32_t, int32_t), fn);
    CHECK_INT(fn(12, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12), 78);
}

static void test_va_forward(void)
{
    RESOLVE_VA("va_forward", "iFiiiii",
               int32_t (*)(int32_t, int32_t, int32_t, int32_t, int32_t), fn);
    CHECK_INT(fn(4, 5, 6, 7, 8), 26 + 100);
}

static void check_mix_output(int32_t rc, const char *expected)
{
    const char *expected_out =
        "n=42 s=weft f=3.25 big=1234567890123";
    if (expected != NULL)
        expected_out = expected;
    CHECK_INT(rc, (int32_t)strlen(expected_out));
    RESOLVE_VA("va_last_output", "pFv",
               const char *(*)(void), out_fn);
    CHECK_STR(out_fn(), expected_out);
}

static void test_va_mix(void)
{
    RESOLVE_VA("va_mix", "iFpipdl",
               int32_t (*)(const char *, int32_t, const char *, double,
                           long long), fn);
    int32_t rc = fn("n=%d s=%s f=%.2f big=%lld",
                    42, "weft", 3.25, 1234567890123LL);
    check_mix_output(rc, NULL);

    RESOLVE_VA("va_mix", "iFpil",
               int32_t (*)(const char *, int32_t, long long), fn2);
    rc = fn2("neg=%d big=%lld", -7, -1234567890123LL);
    check_mix_output(rc, "neg=-7 big=-1234567890123");
}

static void test_va_mix_vsnprintf(void)
{
    RESOLVE_VA("va_mix_vsnprintf", "iFpipdl",
               int32_t (*)(const char *, int32_t, const char *, double,
                           long long), fn);
    int32_t rc = fn("n=%d s=%s f=%.2f big=%lld",
                    42, "weft", 3.25, 1234567890123LL);
    check_mix_output(rc, NULL);
}

static void test_va_list_a(void)
{
    /* Task 4.2 contract: host->guest static va_list ('A') stubs are rejected
     * before creation. Both explicit A argument positions must return NULL,
     * set a readable dlerror mentioning va_list/A/unsupported, and must not
     * produce a callable stub. Guest->host A-tail coverage lives in the
     * registry/vaargs policy suites instead. */
    void *stub;
    const char *err;

    stub = weft_dlsym_with_signature(g_w, g_va, "va_sum_va", "iFiA");
    CHECK(stub == NULL);
    err = weft_dlerror(g_w);
    CHECK(err != NULL && err[0] != '\0');
    CHECK(err != NULL &&
          (strstr(err, "va_list") != NULL || strstr(err, "A") != NULL ||
           strstr(err, "unsupported") != NULL));

    stub = weft_dlsym_with_signature(g_w, g_va, "va_mix_v", "iFpA");
    CHECK(stub == NULL);
    err = weft_dlerror(g_w);
    CHECK(err != NULL && err[0] != '\0');
    CHECK(err != NULL &&
          (strstr(err, "va_list") != NULL || strstr(err, "A") != NULL ||
           strstr(err, "unsupported") != NULL));
}

/* ------------------------------------------------------------------ */
/* Invalid signatures / cache distinct entries                        */
/* ------------------------------------------------------------------ */

static void test_invalid_signature(void)
{
    static const char *const bad_sigs[] = {
        "F",
        "iFZ",
        "iFH{ii",
        "iFH{i0}",
        "iFH{}",
        "iFC1",
        "iFiiVx",
        "iF",
        NULL
    };
    int i;

    for (i = 0; bad_sigs[i] != NULL; i++) {
        void *p = weft_dlsym_with_signature(g_w, g_abi, "abi_sum_i2",
                                            bad_sigs[i]);
        const char *e;
        if (p != NULL)
            failf("invalid signature \"%s\" unexpectedly succeeded",
                  bad_sigs[i]);
        e = weft_dlerror(g_w);
        if (e == NULL || e[0] == '\0')
            failf("invalid signature \"%s\" did not set dlerror", bad_sigs[i]);
    }

    {
        void *p = weft_dlsym_with_signature(g_w, g_abi, "abi_missing_symbol",
                                            "iFii");
        const char *e = weft_dlerror(g_w);
        if (p != NULL)
            failf("missing symbol lookup unexpectedly succeeded");
        if (e == NULL || e[0] == '\0')
            failf("missing symbol lookup did not set dlerror");
    }

    /* Host must still be alive and able to issue a valid call. */
    RESOLVE_ABI("abi_sum_i2", "iFii",
                int32_t (*)(int32_t, int32_t), fn);
    CHECK_INT(fn(20, 22), 42);
}

static void test_cache_distinct_entries(void)
{
    RESOLVE_ABI("abi_i32_add", "iFii",
                int32_t (*)(int32_t, int32_t), f_add);
    RESOLVE_ABI("abi_sub_i2", "iFii",
                int32_t (*)(int32_t, int32_t), f_sub);
    CHECK_INT(f_add(10, 3), 13);
    CHECK_INT(f_sub(10, 3), 7);

    RESOLVE_ABI("abi_sub_i2", "iFii",
                int32_t (*)(int32_t, int32_t), f_sub2);
    CHECK_INT(f_sub2(9, 4), 5);

    {
        void *raw = weft_dlsym(g_w, g_abi, "abi_sub_i2");
        if (raw == NULL) {
            failf("weft_dlsym(abi_sub_i2) returned NULL");
        } else {
            Dl_info dli;
            void *stub;
            memset(&dli, 0, sizeof(dli));
            if (dladdr(raw, &dli) != 0)
                failf("weft_dlsym raw address %p resolves to host symbol %s; "
                      "raw guest address must not be directly callable",
                      raw, dli.dli_fname ? dli.dli_fname : "(unknown)");
            stub = weft_method_stub(g_w, "iFii", raw);
            if (stub == NULL) {
                failf("weft_method_stub(iFii) returned NULL");
            } else if (stub == raw) {
                failf("weft_method_stub must not return the raw guest address");
            } else {
                int32_t (*fn)(int32_t, int32_t) =
                    (int32_t (*)(int32_t, int32_t))stub;
                CHECK_INT(fn(100, 58), 42);
            }
        }
    }
}

/* ------------------------------------------------------------------ */
/* Task 4.5: large stack args / large frames / seccomp (RED)          */
/* ------------------------------------------------------------------ */

static int expected_large_frame_checksum(int seed, size_t bytes, unsigned step)
{
    unsigned sum = 0;
    size_t i;
    for (i = 0; i < bytes; i++)
        sum += (unsigned char)((seed + (int)(i * step)) & 0xFF);
    return (int)(sum & 0x7FFFFFFFu);
}

static void test_large_stack_args_9k(void)
{
    struct Big9K s;
    int64_t expected = 0;
    size_t i, j;

    for (i = 0; i < 9; i++) {
        for (j = 0; j < 128; j++) {
            int64_t v = (int64_t)((int)(i * 128u + j) % 11) - 5;
            s.v[i][j] = v;
            expected += v;
        }
    }
    RESOLVE_LARGE("abi_big_stack_9k", "lF" NBL_BIG9K,
                  int64_t (*)(struct Big9K), fn);
    CHECK_INT(fn(s), expected);
}

static void test_large_stack_args_16k(void)
{
    struct Big8K a, b;
    int64_t expected = 0;
    size_t i, j;

    for (i = 0; i < 4; i++) {
        for (j = 0; j < 256; j++) {
            int64_t va = (int64_t)((int)(i * 256u + j) % 13) - 6;
            int64_t vb = (int64_t)((int)(j * 4u + i) % 17) - 8;
            a.v[i][j] = va;
            b.v[i][j] = vb;
            expected += va + vb;
        }
    }
    RESOLVE_LARGE("abi_big_stack_16k", "lF" NBL_BIG8K NBL_BIG8K,
                  int64_t (*)(struct Big8K, struct Big8K), fn);
    CHECK_INT(fn(a, b), expected);
}

static void test_large_stack_frame_160k(void)
{
    RESOLVE_LARGE("abi_large_frame_160k", "iFi", int (*)(int), fn);
    CHECK_INT(fn(3), expected_large_frame_checksum(3, 160u * 1024u, 7u));
}

static int install_deny_process_vm_readv(void)
{
#ifdef __NR_process_vm_readv
    struct sock_filter filter[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS,
                 (uint32_t)offsetof(struct seccomp_data, nr)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K,
                 (uint32_t)__NR_process_vm_readv, 0, 1),
        BPF_STMT(BPF_RET | BPF_K,
                 SECCOMP_RET_ERRNO | (EPERM & SECCOMP_RET_DATA)),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
    };
    struct sock_fprog prog;
    prog.len = (unsigned short)(sizeof(filter) / sizeof(filter[0]));
    prog.filter = filter;
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0)
        return -1;
    if (prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &prog) != 0)
        return -1;
    return 0;
#else
    errno = ENOSYS;
    return -1;
#endif
}

static void test_seccomp_large_frame_8m(void)
{
    int expected = expected_large_frame_checksum(9, 8u * 1024u * 1024u, 5u);
    RESOLVE_LARGE("abi_large_frame_8m", "iFi", int (*)(int), fn);
    if (install_deny_process_vm_readv() != 0) {
        failf("seccomp filter install failed: %s", strerror(errno));
        return;
    }
    errno = 0;
#ifdef __NR_process_vm_readv
    {
        long sr = syscall(__NR_process_vm_readv, (pid_t)getpid(),
                          NULL, 0, NULL, 0, 0);
        if (!(sr == -1 && errno == EPERM)) {
            failf("seccomp did not deny process_vm_readv: "
                  "rc=%ld errno=%d (%s)",
                  sr, errno, strerror(errno));
            return;
        }
    }
#endif
    CHECK_INT(fn(9), expected);
}

/* ------------------------------------------------------------------ */
/* Task 4.7/4.8: x87 control-word precision (NaN conversion lives in   */
/* tests/unit/abi/test_layout.c:test_long_double_nan_contract)         */
/*                                                                     */
/* Current LA64 build has LD80BITS=OFF, where x87emu_private.c         */
/* fpu_st_set_ld()/fpu_st_set_ld_exact() applies C87_PC/C87_RD via     */
/* fpu_ld80_encode(), so abi.x87_precision_cw passes here. Task 4.8    */
/* also applies C87_PC 24/53-bit rounding in the HAVE_LD80BITS branch  */
/* of fpu_st_set_ld(); on a HAVE_LD80BITS build (e.g. x86_64           */
/* -DLD80BITS=ON) running this same guest fixture is the conditional   */
/* validation of PC=24/53 rounding (PC24 1+2^-24 must round to 1.0).   */
/*                                                                     */
/* Task 4.8 replaced raw 10-byte copies in owned files:                */
/* - libweft/weft_engine.c weft_callback_write_x87_return() uses       */
/*   fpu_st_set_raw()                                                  */
/* - x87emu_private.c fpu_st_get_raw/set_raw(), PrintLD(),             */
/*   full_ld_fprem() use explicit raw field/numeric helpers            */
/* Remaining out-of-ownership legacy raw 10-byte copies:               */
/* - x64rundd.c:160 (FNSAVE raw store)                                 */
/* - x64rundb.c:190 (FSTP tbyte raw store)                             */
/* - x64run66dd.c:109 (FNSAVE raw store)                               */
/* Those still need a future unified portable conversion cleanup.      */
/* ------------------------------------------------------------------ */

static uint64_t x87_read_le64(const unsigned char *p)
{
    uint64_t v = 0;
    int i;
    for (i = 7; i >= 0; i--)
        v = (v << 8) | p[i];
    return v;
}

static void x87_make_raw(unsigned char out[10], uint16_t expword,
                         uint64_t sig)
{
    int i;
    for (i = 0; i < 8; i++) {
        out[i] = (unsigned char)(sig & 0xFFu);
        sig >>= 8;
    }
    out[8] = (unsigned char)(expword & 0xFFu);
    out[9] = (unsigned char)(expword >> 8);
}

static uint16_t x87_expword(const unsigned char raw[10])
{
    return (uint16_t)(raw[8] | ((uint16_t)raw[9] << 8));
}

static void check_x87_result(const char *what, const unsigned char out[10],
                             uint16_t expword, uint64_t sig)
{
    uint64_t got_sig = x87_read_le64(out);
    uint16_t got_exp = x87_expword(out);
    if (got_sig != sig || got_exp != expword) {
        failf("%s: got sig=%016llx exp=%04x, expected sig=%016llx exp=%04x",
              what, (unsigned long long)got_sig, (unsigned)got_exp,
              (unsigned long long)sig, (unsigned)expword);
    }
}

static void test_x87_precision_cw(void)
{
    RESOLVE_X87("x87_precision_add", "vFIppp",
                void (*)(uint32_t, const unsigned char *,
                         const unsigned char *, unsigned char *),
                fn);
    unsigned char one[10], tiny24[10], tiny53[10], out[10];

    /* 1.0 and 2^-24 / 2^-53 in x87 extended encoding. */
    x87_make_raw(one, 0x3FFF, 0x8000000000000000ULL);
    x87_make_raw(tiny24, 0x3FE7, 0x8000000000000000ULL);
    x87_make_raw(tiny53, 0x3FCA, 0x8000000000000000ULL);

    /* 1 + 2^-24: exact at 53/64-bit PC, halfway tie-to-even -> 1.0 at 24. */
    memset(out, 0, sizeof(out));
    fn(0x0300, one, tiny24, out);
    check_x87_result("abi.x87_precision_cw pc64 1+2^-24", out, 0x3FFF,
                     0x8000008000000000ULL);
    memset(out, 0, sizeof(out));
    fn(0x0200, one, tiny24, out);
    check_x87_result("abi.x87_precision_cw pc53 1+2^-24", out, 0x3FFF,
                     0x8000008000000000ULL);
    memset(out, 0, sizeof(out));
    fn(0x0000, one, tiny24, out);
    check_x87_result("abi.x87_precision_cw pc24 1+2^-24", out, 0x3FFF,
                     0x8000000000000000ULL);

    /* 1 + 2^-53: exact at 64-bit PC, tie-to-even -> 1.0 at 53/24-bit PC. */
    memset(out, 0, sizeof(out));
    fn(0x0300, one, tiny53, out);
    check_x87_result("abi.x87_precision_cw pc64 1+2^-53", out, 0x3FFF,
                     0x8000000000000400ULL);
    memset(out, 0, sizeof(out));
    fn(0x0200, one, tiny53, out);
    check_x87_result("abi.x87_precision_cw pc53 1+2^-53", out, 0x3FFF,
                     0x8000000000000000ULL);
    memset(out, 0, sizeof(out));
    fn(0x0000, one, tiny53, out);
    check_x87_result("abi.x87_precision_cw pc24 1+2^-53", out, 0x3FFF,
                     0x8000000000000000ULL);
}

/* ------------------------------------------------------------------ */
/* Case table and fork-isolated driver                                */
/* ------------------------------------------------------------------ */

typedef void (*test_fn)(void);

typedef struct {
    const char *name;
    test_fn fn;
} test_case;

static const test_case k_cases[] = {
    { "abi.hello", test_hello },
    { "abi.sum_i0", test_sum_i0 },
    { "abi.sum_i2", test_sum_i2 },
    { "abi.sum_i8", test_sum_i8 },
    { "abi.sum_l8", test_sum_l8 },
    { "abi.float_d1", test_float_d1 },
    { "abi.float_d10", test_float_d10 },
    { "abi.float_f4", test_float_f4 },
    { "abi.mixed_spill", test_mixed_spill },
    { "abi.stack_align", test_stack_align },
    { "abi.small_ints", test_small_ints },
    { "abi.struct_s8", test_struct_s8 },
    { "abi.struct_s8mix", test_struct_s8mix },
    { "abi.struct_s12", test_struct_s12 },
    { "abi.struct_s16", test_struct_s16 },
    { "abi.struct_s16mix", test_struct_s16mix },
    { "abi.struct_s16if", test_struct_s16if },
    { "abi.struct_s16fi", test_struct_s16fi },
    { "abi.struct_s16nested", test_struct_s16nested },
    { "abi.struct_s16array", test_struct_s16array },
    { "abi.union", test_union },
    { "abi.bitfield", test_bitfield },
    { "abi.packed_aligned", test_packed_aligned },
    { "abi.struct_s24_sret", test_struct_s24_sret },
    { "abi.struct_s32_sret", test_struct_s32_sret },
    { "abi.struct_s64_sret", test_struct_s64_sret },
    { "abi.inout", test_inout },
    { "abi.long_double", test_long_double },
    { "abi.va_sum", test_va_sum },
    { "abi.va_many", test_va_many },
    { "abi.va_forward", test_va_forward },
    { "abi.va_mix", test_va_mix },
    { "abi.va_mix_vsnprintf", test_va_mix_vsnprintf },
    { "abi.va_list_a_rejected", test_va_list_a },
    { "abi.invalid_signature", test_invalid_signature },
    { "abi.cache_distinct_entries", test_cache_distinct_entries },
    { "abi.large_stack_args_9k", test_large_stack_args_9k },
    { "abi.large_stack_args_16k", test_large_stack_args_16k },
    { "abi.large_stack_frame_160k", test_large_stack_frame_160k },
    { "abi.seccomp_large_frame_8m", test_seccomp_large_frame_8m },
    { "abi.x87_precision_cw", test_x87_precision_cw },
};

static void run_test_body(test_fn fn)
{
    g_fail = 0;
    g_msg[0] = '\0';
    g_w = NULL;
    g_abi = NULL;
    g_va = NULL;
    g_large = NULL;
    g_x87 = NULL;
    if (setup_libs() == 0) {
        fn();
        teardown_libs();
    }
}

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

static long long monotonic_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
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

static int run_one(const test_case *tc, int no_fork)
{
    if (no_fork) {
        run_test_body(tc->fn);
        if (g_fail == 0) {
            printf("[PASS] %s\n", tc->name);
            fflush(stdout);
            return 0;
        }
        printf("[FAIL] %s: %s\n", tc->name,
               g_msg[0] ? g_msg : "check failed");
        fflush(stdout);
        return 1;
    }

    {
        int pipefd[2];
        pid_t pid;
        char buf[1200];
        ssize_t total = 0;
        ssize_t n;
        int status = 0;
        int timed_out = 0;
        int timeout_ms = case_timeout_ms();
        long long deadline;

        if (pipe(pipefd) != 0) {
            printf("[FAIL] %s: pipe() failed: %s\n", tc->name,
                   strerror(errno));
            return 1;
        }
        pid = fork();
        if (pid < 0) {
            printf("[FAIL] %s: fork() failed: %s\n", tc->name,
                   strerror(errno));
            close(pipefd[0]);
            close(pipefd[1]);
            return 1;
        }
        if (pid == 0) {
            int len;
            (void)setpgid(0, 0);
            close(pipefd[0]);
            run_test_body(tc->fn);
            len = snprintf(buf, sizeof(buf), "%d\n%s", g_fail, g_msg);
            if (len > 0) {
                if ((size_t)len >= sizeof(buf))
                    len = (int)sizeof(buf) - 1;
                (void)write(pipefd[1], buf, (size_t)len);
            }
            close(pipefd[1]);
            _exit(g_fail == 0 ? 0 : 1);
        }
        (void)setpgid(pid, pid);
        deadline = monotonic_ms() + timeout_ms;

        close(pipefd[1]);
        while (total < (ssize_t)sizeof(buf) - 1) {
            struct pollfd pfd;
            long long now = monotonic_ms();
            int pr;
            if (now >= deadline) {
                timed_out = 1;
                break;
            }
            pfd.fd = pipefd[0];
            pfd.events = POLLIN;
            pfd.revents = 0;
            pr = poll(&pfd, 1, (int)(deadline - now));
            if (pr == 0) {
                timed_out = 1;
                break;
            }
            if (pr < 0) {
                if (errno == EINTR)
                    continue;
                break;
            }
            n = read(pipefd[0], buf + total,
                     sizeof(buf) - 1 - (size_t)total);
            if (n > 0) {
                total += n;
                continue;
            }
            if (n == 0)
                break;
            if (errno == EINTR || errno == EAGAIN)
                continue;
            break;
        }
        buf[total] = '\0';
        close(pipefd[0]);
        if (timed_out) {
            (void)kill(-pid, SIGKILL);
            (void)kill(pid, SIGKILL);
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
                ;
            printf("[FAIL] %s: child timed out after %dms\n", tc->name,
                   timeout_ms);
            fflush(stdout);
            return 1;
        }
        {
            long long remain = deadline - monotonic_ms();
            if (remain < 100)
                remain = 100;
            if (wait_child_timeout(pid, &status, (int)remain, &timed_out) < 0) {
                printf("[FAIL] %s: waitpid failed: %s\n", tc->name,
                       strerror(errno));
                fflush(stdout);
                return 1;
            }
            if (timed_out) {
                printf("[FAIL] %s: child timed out after %dms\n", tc->name,
                       timeout_ms);
                fflush(stdout);
                return 1;
            }
        }

        if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
            printf("[PASS] %s\n", tc->name);
            fflush(stdout);
            return 0;
        }
        {
            char *nl = strchr(buf, '\n');
            const char *detail = "";
            if (nl != NULL)
                detail = nl + 1;
            if (WIFSIGNALED(status)) {
                printf("[FAIL] %s: child killed by signal %d\n",
                       tc->name, WTERMSIG(status));
            } else if (detail[0] != '\0') {
                printf("[FAIL] %s: %s\n", tc->name, detail);
            } else if (WIFEXITED(status)) {
                printf("[FAIL] %s: child exited %d\n", tc->name,
                       WEXITSTATUS(status));
            } else {
                printf("[FAIL] %s: child failed (status=%d)\n",
                       tc->name, status);
            }
            fflush(stdout);
            return 1;
        }
    }
}

int main(int argc, char **argv)
{
    int no_fork = 0;
    int tamper = 0;
    int i;
    int passed = 0;
    int failed = 0;
    const char *positional[4] = { NULL, NULL, NULL, NULL };
    int npos = 0;

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--no-fork") == 0) {
            no_fork = 1;
        } else if (strcmp(argv[i], "--tamper") == 0) {
            tamper = 1;
        } else if (argv[i][0] == '-') {
            fprintf(stderr,
                    "Usage: %s [--no-fork] [--tamper] <guest_abi.so> "
                    "<guest_va.so> <guest_large_stack.so> <guest_x87.so>\n",
                    argv[0]);
            return 2;
        } else if (npos < 4) {
            positional[npos++] = argv[i];
        }
    }
    if (npos != 4) {
        fprintf(stderr,
                "Usage: %s [--no-fork] [--tamper] <guest_abi.so> "
                "<guest_va.so> <guest_large_stack.so> <guest_x87.so>\n",
                argv[0]);
        return 2;
    }
    if (getenv("WEFT_NO_FORK") != NULL &&
        strcmp(getenv("WEFT_NO_FORK"), "1") == 0)
        no_fork = 1;

    g_abi_path = positional[0];
    g_va_path = positional[1];
    g_large_path = positional[2];
    g_x87_path = positional[3];
    g_tamper = tamper;

    for (i = 0; i < (int)(sizeof(k_cases) / sizeof(k_cases[0])); i++) {
        if (run_one(&k_cases[i], no_fork) == 0)
            passed++;
        else
            failed++;
    }

    printf("Summary: %d passed, %d failed\n", passed, failed);
    fflush(stdout);
    return failed == 0 ? 0 : 1;
}
