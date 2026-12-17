/*
 * Host runner for the Weft signature/ABI suite (task 3.6, TDD red contract).
 *
 * Links against $WEFT_BUILD_DIR/libweft.so, loads the zig-built x86_64 guest
 * fixtures (guest_abi.so / guest_va.so), calls every function through
 * weft_dlsym_with_signature() and checks deterministic results.  Each case is
 * fork-isolated by default; --no-fork runs cases in-process for debugging.
 */
#define _POSIX_C_SOURCE 200809L

#include <dlfcn.h>
#include <errno.h>
#include <math.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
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
static weft_ctx *g_w;
static void *g_abi;
static void *g_va;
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
    return 0;
}

static void teardown_libs(void)
{
    if (g_w != NULL) {
        if (g_abi != NULL)
            (void)weft_dlclose(g_w, g_abi);
        if (g_va != NULL)
            (void)weft_dlclose(g_w, g_va);
        (void)weft_unload(g_w);
    }
    g_w = NULL;
    g_abi = NULL;
    g_va = NULL;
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
    /* Direct A: va_sum_va(int count, va_list ap), gp-only spill test. */
    RESOLVE_VA("va_sum_va", "iFiA",
               int32_t (*)(int32_t, void *), sum_a_fn);

    uint8_t regsave[176];
    uint64_t overflow[4];
    X64VaList ap;
    int i;
    memset(regsave, 0, sizeof(regsave));
    memset(overflow, 0, sizeof(overflow));
    {
        uint64_t *gp = (uint64_t *)regsave;
        for (i = 0; i < 6; i++)
            gp[i] = (uint64_t)((i + 1) * 11);
    }
    overflow[0] = 77;
    overflow[1] = 88;
    ap.gp_offset = 0;
    ap.fp_offset = 48;
    ap.overflow_arg_area = overflow;
    ap.reg_save_area = regsave;
    CHECK_INT(sum_a_fn(8, &ap), 11 + 22 + 33 + 44 + 55 + 66 + 77 + 88);

    /* Direct A: va_mix_v(const char *fmt, va_list ap), mixed GP/FP args. */
    RESOLVE_VA("va_mix_v", "iFpA",
               int32_t (*)(const char *, void *), mix_a_fn);

    uint8_t regsave2[176];
    uint64_t overflow2[4];
    X64VaList ap2;
    memset(regsave2, 0, sizeof(regsave2));
    memset(overflow2, 0, sizeof(overflow2));
    {
        uint64_t *gp = (uint64_t *)regsave2;
        double *fp;
        static const char word[] = "weft";
        gp[0] = 42;
        gp[1] = (uint64_t)(uintptr_t)word;
        gp[2] = (uint64_t)1234567890123LL;
        fp = (double *)(regsave2 + 48);
        *fp = 3.25;
    }
    ap2.gp_offset = 0;
    ap2.fp_offset = 48;
    ap2.overflow_arg_area = overflow2;
    ap2.reg_save_area = regsave2;
    {
        int32_t rc = mix_a_fn("n=%d s=%s f=%.2f big=%lld", &ap2);
        check_mix_output(rc, NULL);
    }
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
            void *stub = weft_method_stub(g_w, "iFii", raw);
            if (stub == NULL) {
                failf("weft_method_stub(iFii) returned NULL");
            } else {
                int32_t (*fn)(int32_t, int32_t) =
                    (int32_t (*)(int32_t, int32_t))stub;
                CHECK_INT(fn(100, 58), 42);
            }
        }
    }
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
    { "abi.va_list_a", test_va_list_a },
    { "abi.invalid_signature", test_invalid_signature },
    { "abi.cache_distinct_entries", test_cache_distinct_entries },
};

static void run_test_body(test_fn fn)
{
    g_fail = 0;
    g_msg[0] = '\0';
    g_w = NULL;
    g_abi = NULL;
    g_va = NULL;
    if (setup_libs() == 0) {
        fn();
        teardown_libs();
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

        close(pipefd[1]);
        while (total < (ssize_t)sizeof(buf) - 1) {
            n = read(pipefd[0], buf + total, sizeof(buf) - 1 - (size_t)total);
            if (n <= 0)
                break;
            total += n;
        }
        buf[total] = '\0';
        close(pipefd[0]);
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
            ;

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
    const char *positional[2] = { NULL, NULL };
    int npos = 0;

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--no-fork") == 0) {
            no_fork = 1;
        } else if (strcmp(argv[i], "--tamper") == 0) {
            tamper = 1;
        } else if (argv[i][0] == '-') {
            fprintf(stderr,
                    "Usage: %s [--no-fork] [--tamper] <guest_abi.so> <guest_va.so>\n",
                    argv[0]);
            return 2;
        } else if (npos < 2) {
            positional[npos++] = argv[i];
        }
    }
    if (npos != 2) {
        fprintf(stderr,
                "Usage: %s [--no-fork] [--tamper] <guest_abi.so> <guest_va.so>\n",
                argv[0]);
        return 2;
    }
    if (getenv("WEFT_NO_FORK") != NULL &&
        strcmp(getenv("WEFT_NO_FORK"), "1") == 0)
        no_fork = 1;

    g_abi_path = positional[0];
    g_va_path = positional[1];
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
