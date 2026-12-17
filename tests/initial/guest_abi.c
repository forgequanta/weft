/*
 * x86_64 SysV ABI guest fixture for Weft (task 3.6, TDD red contract).
 *
 * Built with tests/initial/build_guest.sh (zig cc -target x86_64-linux-gnu).
 * Every exported function has a deterministic result and documents the NBL
 * signature used by the host runner.  NBL primitive letters:
 *   v void, B uint8_t, b int8_t, S uint16_t, s int16_t,
 *   I uint32_t, i int32_t, L uint64_t, l int64_t,
 *   p pointer, f float, d double, D long double,
 *   H{...} struct, U{...} union, array count suffix (e.g. i4, l8).
 */
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>

#define WEFT_EXPORT __attribute__((visibility("default")))

/* ------------------------------------------------------------------ */
/* Simple entry point (pFv) and integer 0..8 parameters              */
/* ------------------------------------------------------------------ */

WEFT_EXPORT const char *abi_hello(void) /* pFv */
{
    return "hello from abi guest";
}

WEFT_EXPORT int32_t abi_sum_i0(void) /* iFv */
{
    return 0;
}

WEFT_EXPORT int32_t abi_sum_i1(int32_t a) /* iFi */
{
    return a;
}

WEFT_EXPORT int32_t abi_sum_i2(int32_t a, int32_t b) /* iFii */
{
    return a + b;
}

WEFT_EXPORT int32_t abi_sum_i3(int32_t a, int32_t b, int32_t c) /* iFiii */
{
    return a + b + c;
}

WEFT_EXPORT int32_t abi_sum_i4(int32_t a, int32_t b, int32_t c, int32_t d) /* iFiiii */
{
    return a + b + c + d;
}

WEFT_EXPORT int32_t abi_sum_i5(int32_t a, int32_t b, int32_t c, int32_t d,
                               int32_t e) /* iFiiiii */
{
    return a + b + c + d + e;
}

WEFT_EXPORT int32_t abi_sum_i6(int32_t a, int32_t b, int32_t c, int32_t d,
                               int32_t e, int32_t f) /* iFiiiiii */
{
    return a + b + c + d + e + f;
}

WEFT_EXPORT int32_t abi_sum_i7(int32_t a, int32_t b, int32_t c, int32_t d,
                               int32_t e, int32_t f, int32_t g) /* iFiiiiiii */
{
    return a + b + c + d + e + f + g;
}

WEFT_EXPORT int32_t abi_sum_i8(int32_t a, int32_t b, int32_t c, int32_t d,
                               int32_t e, int32_t f, int32_t g,
                               int32_t h) /* iFiiiiiiii */
{
    return a + b + c + d + e + f + g + h;
}

/* Two entries sharing iFii for cache-key / distinct-entry tests. */
WEFT_EXPORT int32_t abi_sub_i2(int32_t a, int32_t b) /* iFii */
{
    return a - b;
}

/* 8 x int64_t: first 6 in GP regs, last 2 on stack. lFllllllll */
WEFT_EXPORT int64_t abi_sum_l8(int64_t a, int64_t b, int64_t c, int64_t d,
                               int64_t e, int64_t f, int64_t g,
                               int64_t h) /* lFllllllll */
{
    return a + b + c + d + e + f + g + h;
}

/* ------------------------------------------------------------------ */
/* Floating-point 1..10 parameters                                    */
/* ------------------------------------------------------------------ */

WEFT_EXPORT double abi_sum_d1(double a) /* dFd */
{
    return a;
}

WEFT_EXPORT double abi_sum_d2(double a, double b) /* dFdd */
{
    return a + b;
}

WEFT_EXPORT double abi_sum_d3(double a, double b, double c) /* dFddd */
{
    return a + b + c;
}

WEFT_EXPORT double abi_sum_d4(double a, double b, double c, double d) /* dFdddd */
{
    return a + b + c + d;
}

WEFT_EXPORT double abi_sum_d5(double a, double b, double c, double d,
                              double e) /* dFddddd */
{
    return a + b + c + d + e;
}

WEFT_EXPORT double abi_sum_d6(double a, double b, double c, double d,
                              double e, double f) /* dFdddddd */
{
    return a + b + c + d + e + f;
}

WEFT_EXPORT double abi_sum_d7(double a, double b, double c, double d,
                              double e, double f, double g) /* dFddddddd */
{
    return a + b + c + d + e + f + g;
}

WEFT_EXPORT double abi_sum_d8(double a, double b, double c, double d,
                              double e, double f, double g,
                              double h) /* dFdddddddd */
{
    return a + b + c + d + e + f + g + h;
}

WEFT_EXPORT double abi_sum_d9(double a, double b, double c, double d,
                              double e, double f, double g, double h,
                              double i) /* dFddddddddd */
{
    return a + b + c + d + e + f + g + h + i;
}

WEFT_EXPORT double abi_sum_d10(double a, double b, double c, double d,
                               double e, double f, double g, double h,
                               double i, double j) /* dFdddddddddd */
{
    return a + b + c + d + e + f + g + h + i + j;
}

WEFT_EXPORT float abi_sum_f4(float a, float b, float c, float d) /* fFffff */
{
    return a + b + c + d;
}

/* 8 ints (2 int spill) + 10 doubles (2 SSE spill). Mixed register classes.
 * Signature: dFiiiiiiiidddddddddd */
WEFT_EXPORT double abi_mix_args(int32_t i0, int32_t i1, int32_t i2, int32_t i3,
                                int32_t i4, int32_t i5, int32_t i6, int32_t i7,
                                double d0, double d1, double d2, double d3,
                                double d4, double d5, double d6, double d7,
                                double d8, double d9) /* dFiiiiiiiidddddddddd */
{
    double r = (double)(i0 + i1 + i2 + i3 + i4 + i5 + i6 + i7);
    r += d0 + d1 + d2 + d3 + d4 + d5 + d6 + d7 + d8 + d9;
    return r;
}

/* ------------------------------------------------------------------ */
/* Stack alignment checks (SysV: RSP % 16 == 8 on function entry)     */
/* ------------------------------------------------------------------ */

__asm__(
    ".text\n"
    ".globl abi_stack_align_check\n"
    ".type abi_stack_align_check, @function\n"
    "abi_stack_align_check:\n"
    "  movq %rsp, %rax\n"
    "  andl $15, %eax\n"
    "  cmpl $8, %eax\n"
    "  jne .Labi_align_bad1\n"
    "  movl %edi, %eax\n"
    "  addl $7, %eax\n"
    "  ret\n"
    ".Labi_align_bad1:\n"
    "  movl $2989, %eax\n"
    "  ret\n"
    ".size abi_stack_align_check, .-abi_stack_align_check\n"
);

/* 8 int32_t args (2 stack args); returns sum if stack aligned, else 0xBAD. */
__asm__(
    ".text\n"
    ".globl abi_stack_align_spill\n"
    ".type abi_stack_align_spill, @function\n"
    "abi_stack_align_spill:\n"
    "  movq %rsp, %rax\n"
    "  andl $15, %eax\n"
    "  cmpl $8, %eax\n"
    "  jne .Labi_align_bad2\n"
    "  movl %edi, %eax\n"
    "  addl %esi, %eax\n"
    "  addl %edx, %eax\n"
    "  addl %ecx, %eax\n"
    "  addl %r8d, %eax\n"
    "  addl %r9d, %eax\n"
    "  addl 8(%rsp), %eax\n"
    "  addl 16(%rsp), %eax\n"
    "  ret\n"
    ".Labi_align_bad2:\n"
    "  movl $2989, %eax\n"
    "  ret\n"
    ".size abi_stack_align_spill, .-abi_stack_align_spill\n"
);

/* ------------------------------------------------------------------ */
/* Small integers and bool: arguments, returns, extension semantics   */
/* ------------------------------------------------------------------ */

WEFT_EXPORT int8_t abi_i8_add(int8_t a, int8_t b) /* bFbb */
{
    return (int8_t)(a + b);
}

WEFT_EXPORT uint8_t abi_u8_add(uint8_t a, uint8_t b) /* BFBB */
{
    return (uint8_t)(a + b);
}

WEFT_EXPORT int16_t abi_i16_add(int16_t a, int16_t b) /* sFss */
{
    return (int16_t)(a + b);
}

WEFT_EXPORT uint16_t abi_u16_add(uint16_t a, uint16_t b) /* SFSS */
{
    return (uint16_t)(a + b);
}

WEFT_EXPORT int32_t abi_i32_add(int32_t a, int32_t b) /* iFii */
{
    return a + b;
}

WEFT_EXPORT uint32_t abi_u32_add(uint32_t a, uint32_t b) /* IFII */
{
    return a + b;
}

WEFT_EXPORT bool abi_bool_and(bool a, bool b) /* BFBB */
{
    return (bool)(a && b);
}

WEFT_EXPORT bool abi_bool_or(bool a, bool b) /* BFBB */
{
    return (bool)(a || b);
}

WEFT_EXPORT int32_t abi_i8_to_i32(int8_t x) /* iFb */
{
    return (int32_t)x;
}

WEFT_EXPORT uint32_t abi_u8_to_u32(uint8_t x) /* IFB */
{
    return (uint32_t)x;
}

WEFT_EXPORT int32_t abi_i16_to_i32(int16_t x) /* iFs */
{
    return (int32_t)x;
}

WEFT_EXPORT uint32_t abi_u16_to_u32(uint16_t x) /* IFS */
{
    return (uint32_t)x;
}

WEFT_EXPORT int32_t abi_bool_to_i32(bool b) /* iFB */
{
    return b ? 1 : 0;
}

/* ------------------------------------------------------------------ */
/* Struct / union / bitfield / packed layouts                         */
/* ------------------------------------------------------------------ */

/* 8 bytes: H{ii} */
struct S8 {
    int32_t a;
    int32_t b;
};

/* 8 bytes, SSE/SSE: H{ff} */
struct S8Mix {
    float a;
    float b;
};

/* 12 bytes: H{iii} */
struct S12 {
    int32_t a;
    int32_t b;
    int32_t c;
};

/* 16 bytes: H{ll} */
struct S16 {
    int64_t a;
    int64_t b;
};

/* 16 bytes, SSE/SSE: H{dd} */
struct S16Mix {
    double a;
    double b;
};

/* 16 bytes, INTEGER/SSE (int64 at 0, double at 8): H{ld} */
struct S16IF {
    int64_t i;
    double d;
};

/* 16 bytes, SSE/INTEGER (double at 0, int64 at 8): H{dl} */
struct S16FI {
    double d;
    int64_t i;
};

/* 16 bytes nested: H{H{ii}l} */
struct SInner {
    int32_t x;
    int32_t y;
};

struct S16Nested {
    struct SInner in;
    int64_t z;
};

/* 16 bytes array: H{i4} */
struct S16Array {
    int32_t a[4];
};

/* 8-byte union of int64 and double, classified INTEGER: U{ld} */
union U8 {
    int64_t l;
    double d;
};

/* 16 bytes struct containing a union: H{U{ld}l} */
struct S16Union {
    union U8 u;
    int64_t tail;
};

/* 4 bytes bitfield with unused bits and all 32 bits covered: H{I}.
 * Layout: a bits[0:2], unnamed bits[3:4], b bits[5:9], c bits[10:31]. */
struct BF {
    uint32_t a : 3;
    uint32_t : 2;
    uint32_t b : 5;
    uint32_t c : 22;
};

/* Optional packed layout, exercised through a pointer (signature iFp). */
struct __attribute__((packed)) SPacked {
    int32_t a;
    int8_t b;
    int16_t c;
};

/* Optional over-aligned layout, exercised through a pointer (signature lFp). */
struct __attribute__((aligned(16))) S16Aligned {
    int64_t a;
    int64_t b;
};

/* 24 bytes, hidden sret: H{lll} */
struct S24 {
    int64_t a;
    int64_t b;
    int64_t c;
};

/* 32 bytes, hidden sret: H{llll} */
struct S32 {
    int64_t a;
    int64_t b;
    int64_t c;
    int64_t d;
};

/* 64 bytes array, hidden sret: H{l8} */
struct S64 {
    int64_t v[8];
};

/* --- 8B --- */
WEFT_EXPORT int32_t abi_s8_sum(struct S8 s) /* iFH{ii} */
{
    return s.a * 3 + s.b;
}

WEFT_EXPORT struct S8 abi_s8_make(int32_t a, int32_t b) /* H{ii}Fii */
{
    struct S8 s = { a, b };
    return s;
}

WEFT_EXPORT double abi_s8mix_sum(struct S8Mix s) /* dFH{ff} */
{
    return (double)s.a + (double)s.b * 2.0;
}

WEFT_EXPORT struct S8Mix abi_s8mix_make(float a, float b) /* H{ff}Fff */
{
    struct S8Mix s = { a, b };
    return s;
}

/* --- 12B --- */
WEFT_EXPORT int32_t abi_s12_sum(struct S12 s) /* iFH{iii} */
{
    return s.a * 100 + s.b * 10 + s.c;
}

WEFT_EXPORT struct S12 abi_s12_make(int32_t a, int32_t b, int32_t c) /* H{iii}Fiii */
{
    struct S12 s = { a, b, c };
    return s;
}

/* --- 16B --- */
WEFT_EXPORT int64_t abi_s16_sum(struct S16 s) /* lFH{ll} */
{
    return s.a * 10 + s.b;
}

WEFT_EXPORT struct S16 abi_s16_make(int64_t a, int64_t b) /* H{ll}Fll */
{
    struct S16 s = { a, b };
    return s;
}

WEFT_EXPORT double abi_s16mix_sum(struct S16Mix s) /* dFH{dd} */
{
    return s.a * 2.0 + s.b;
}

WEFT_EXPORT struct S16Mix abi_s16mix_make(double a, double b) /* H{dd}Fdd */
{
    struct S16Mix s = { a, b };
    return s;
}

WEFT_EXPORT double abi_s16if_sum(struct S16IF s) /* dFH{ld} */
{
    return (double)s.i * 1.5 + s.d;
}

WEFT_EXPORT struct S16IF abi_s16if_make(int64_t i, double d) /* H{ld}Fld */
{
    struct S16IF s = { i, d };
    return s;
}

WEFT_EXPORT double abi_s16fi_sum(struct S16FI s) /* dFH{dl} */
{
    return s.d + (double)s.i;
}

WEFT_EXPORT struct S16FI abi_s16fi_make(double d, int64_t i) /* H{dl}Fdl */
{
    struct S16FI s = { d, i };
    return s;
}

WEFT_EXPORT int64_t abi_s16nested_sum(struct S16Nested s) /* lFH{H{ii}l} */
{
    return (int64_t)s.in.x * 1000 + (int64_t)s.in.y * 100 + s.z;
}

WEFT_EXPORT struct S16Nested abi_s16nested_make(int32_t x, int32_t y,
                                                int64_t z) /* H{H{ii}l}Fiil */
{
    struct S16Nested s;
    s.in.x = x;
    s.in.y = y;
    s.z = z;
    return s;
}

WEFT_EXPORT int32_t abi_s16array_sum(struct S16Array s) /* iFH{i4} */
{
    return s.a[0] + 2 * s.a[1] + 3 * s.a[2] + 4 * s.a[3];
}

WEFT_EXPORT struct S16Array abi_s16array_make(int32_t a0, int32_t a1,
                                              int32_t a2, int32_t a3) /* H{i4}Fiiii */
{
    struct S16Array s = { { a0, a1, a2, a3 } };
    return s;
}

WEFT_EXPORT int64_t abi_u8_get(union U8 u) /* lFU{ld} */
{
    return u.l;
}

WEFT_EXPORT union U8 abi_u8_make(int64_t l) /* U{ld}Fl */
{
    union U8 u;
    u.l = l;
    return u;
}

WEFT_EXPORT double abi_u8_as_double(union U8 u) /* dFU{ld} */
{
    return u.d;
}

WEFT_EXPORT int64_t abi_s16union_sum(struct S16Union s) /* lFH{U{ld}l} */
{
    return s.u.l + s.tail;
}

WEFT_EXPORT struct S16Union abi_s16union_make(int64_t u,
                                              int64_t tail) /* H{U{ld}l}Fll */
{
    struct S16Union s;
    s.u.l = u;
    s.tail = tail;
    return s;
}

WEFT_EXPORT int32_t abi_bf_sum(struct BF v) /* iFH{I} */
{
    return (int32_t)v.a * 100 + (int32_t)v.b * 10 + (int32_t)v.c;
}

WEFT_EXPORT struct BF abi_bf_make(int32_t a, int32_t b, int32_t c) /* H{I}Fiii */
{
    struct BF v;
    memset(&v, 0, sizeof(v));
    v.a = (uint32_t)a;
    v.b = (uint32_t)b;
    v.c = (uint32_t)c;
    return v;
}

WEFT_EXPORT int32_t abi_packed_sum(const struct SPacked *p) /* iFp */
{
    return p->a + (int32_t)p->b * 1000 + (int32_t)p->c * 2000;
}

WEFT_EXPORT int64_t abi_s16aligned_sum_ptr(const struct S16Aligned *p) /* lFp */
{
    return p->a * 10 + p->b;
}

/* --- 24/32/64B: returned via hidden sret --- */
WEFT_EXPORT int64_t abi_s24_sum(struct S24 s) /* lFH{lll} */
{
    return s.a * 100 + s.b * 10 + s.c;
}

WEFT_EXPORT struct S24 abi_s24_make(int64_t a, int64_t b, int64_t c) /* H{lll}Flll */
{
    struct S24 s = { a, b, c };
    return s;
}

WEFT_EXPORT int64_t abi_s32_sum(struct S32 s) /* lFH{llll} */
{
    return s.a + 2 * s.b + 3 * s.c + 4 * s.d;
}

WEFT_EXPORT struct S32 abi_s32_make(int64_t a, int64_t b, int64_t c,
                                    int64_t d) /* H{llll}Fllll */
{
    struct S32 s = { a, b, c, d };
    return s;
}

WEFT_EXPORT int64_t abi_s64_sum(struct S64 s) /* lFH{l8} */
{
    int64_t r = 0;
    int i;
    for (i = 0; i < 8; i++)
        r += s.v[i] * (i + 1);
    return r;
}

WEFT_EXPORT struct S64 abi_s64_make(int64_t base) /* H{l8}Fl */
{
    struct S64 s;
    int i;
    for (i = 0; i < 8; i++)
        s.v[i] = base + i;
    return s;
}

/* ------------------------------------------------------------------ */
/* inout pointer modification                                         */
/* ------------------------------------------------------------------ */

WEFT_EXPORT void abi_inout_i32(int32_t *p, int32_t delta) /* vFpi */
{
    *p += delta;
}

WEFT_EXPORT void abi_inout_double(double *p, double scale) /* vFpd */
{
    *p *= scale;
}

WEFT_EXPORT void abi_swap_i64(int64_t *a, int64_t *b) /* vFpp */
{
    int64_t t = *a;
    *a = *b;
    *b = t;
}

WEFT_EXPORT int32_t abi_inout_struct(struct S16IF *p, int64_t add_i,
                                     double add_d) /* iFpld */
{
    p->i += add_i;
    p->d += add_d;
    return (int32_t)(p->i + (int64_t)p->d);
}

/* ------------------------------------------------------------------ */
/* long double (NBL 'D'): x86_64 80-bit x87 vs host binary128         */
/* ------------------------------------------------------------------ */

WEFT_EXPORT long double abi_ld_add(long double a, long double b) /* DFDD */
{
    return a + b;
}

WEFT_EXPORT long double abi_ld_mul(long double a, long double b) /* DFDD */
{
    return a * b;
}

WEFT_EXPORT long double abi_ld_calc(long double x) /* DFD */
{
    return x * 2.0L + 0.5L;
}

WEFT_EXPORT long double abi_ld_const(void) /* DFv */
{
    return 3.14159265358979323846264338327950288L;
}

WEFT_EXPORT int32_t abi_ld_gt_one(long double x) /* iFD */
{
    return x > 1.0L ? 1 : 0;
}
