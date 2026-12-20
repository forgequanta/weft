/*
 * Deterministic x86_64 guest ISA / runtime test library for Weft initial
 * suites (task 1.5).
 *
 * Every exported test function returns 0 on success and a non-zero failure
 * id otherwise, except the small set of value-returning helpers used to
 * exercise integer ABI arguments/returns.  No wall-clock or random input is
 * used: all expected values are fixed goldens.
 *
 * Built with:
 *   tests/initial/build_guest.sh guest_isa.c guest_isa.so -msse4.2
 *
 * Optional ISA paths (AVX / CRC32) are compiled with per-function target
 * attributes and gated at runtime by isa_cpu_features().
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <immintrin.h>
#include <pthread.h>
#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define ISA_EXPORT __attribute__((visibility("default")))

/* ------------------------------------------------------------------ */
/* Small value-returning helpers (ABI sanity)                          */
/* ------------------------------------------------------------------ */

ISA_EXPORT int isa_add_i32(int a, int b)
{
    return a + b;
}

ISA_EXPORT long isa_mix_i64(long a, long b)
{
    return (a ^ (b << 7)) + a;
}

/* ------------------------------------------------------------------ */
/* Integer arithmetic: add / sub / imul / idiv                         */
/* ------------------------------------------------------------------ */

ISA_EXPORT int isa_arith(void)
{
    volatile int a = 100000;
    volatile int b = 23456;
    int out;

    __asm__ volatile("movl %1, %0\n\taddl %2, %0"
                     : "=&r"(out)
                     : "r"(a), "r"(b)
                     : "cc");
    if (out != 123456)
        return 1;

    __asm__ volatile("movl %1, %0\n\tsubl %2, %0"
                     : "=&r"(out)
                     : "r"(a), "r"(b)
                     : "cc");
    if (out != 76544)
        return 2;

    volatile int m1 = 1000;
    volatile int m2 = -30;
    __asm__ volatile("movl %1, %0\n\timull %2, %0"
                     : "=&r"(out)
                     : "r"(m1), "r"(m2)
                     : "cc");
    if (out != -30000)
        return 3;

    /* imul r32, r/m32 with full 64-bit destination */
    volatile int64_t mm1 = -123456789;
    volatile int64_t mm2 = 987654321;
    int64_t out64;
    __asm__ volatile("movq %1, %0\n\timulq %2, %0"
                     : "=&r"(out64)
                     : "r"(mm1), "r"(mm2)
                     : "cc");
    if (out64 != -121932631112635269LL)
        return 4;

    /* Signed idiv: truncation toward zero, remainder has dividend sign */
    {
        volatile int num = -100000;
        volatile int den = 7;
        int q, r;
        __asm__ volatile(
            "movl %2, %%eax\n\t"
            "cltd\n\t"
            "idivl %3\n\t"
            "movl %%eax, %0\n\t"
            "movl %%edx, %1"
            : "=&r"(q), "=&r"(r)
            : "r"(num), "r"(den)
            : "eax", "edx", "cc");
        if (q != -14285 || r != -5)
            return 5;
    }

    {
        volatile int num = 100000;
        volatile unsigned den = 7;
        unsigned q, r;
        __asm__ volatile(
            "movl %2, %%eax\n\t"
            "xorl %%edx, %%edx\n\t"
            "divl %3\n\t"
            "movl %%eax, %0\n\t"
            "movl %%edx, %1"
            : "=&r"(q), "=&r"(r)
            : "r"(num), "r"(den)
            : "eax", "edx", "cc");
        if (q != 14285u || r != 5u)
            return 6;
    }

    {
        volatile int num = INT32_MIN;
        volatile int den = -1;
        int q;
        /* INT32_MIN / -1 traps; use 64-bit idiv to get deterministic result */
        int64_t n64 = num;
        int64_t d64 = den;
        int64_t q64;
        __asm__ volatile(
            "movq %1, %%rax\n\t"
            "cqto\n\t"
            "idivq %2\n\t"
            "movq %%rax, %0"
            : "=&r"(q64)
            : "r"(n64), "r"(d64)
            : "rax", "rdx", "cc");
        q = (int)q64;
        if (q != INT32_MIN)
            return 7;
    }

    return 0;
}

/* ------------------------------------------------------------------ */
/* Condition codes from cmp                                             */
/* ------------------------------------------------------------------ */

static int cc_bits(int lhs, int rhs)
{
    unsigned char o;
    int bits = 0;
    /* Explicit, readable condition-code checks. */
    __asm__ volatile("cmpl %2, %1\n\tsete %0" : "=q"(o) : "r"(lhs), "r"(rhs) : "cc");
    bits |= (int)o << 0;
    __asm__ volatile("cmpl %2, %1\n\tsetne %0" : "=q"(o) : "r"(lhs), "r"(rhs) : "cc");
    bits |= (int)o << 1;
    __asm__ volatile("cmpl %2, %1\n\tsetl %0" : "=q"(o) : "r"(lhs), "r"(rhs) : "cc");
    bits |= (int)o << 2;
    __asm__ volatile("cmpl %2, %1\n\tsetle %0" : "=q"(o) : "r"(lhs), "r"(rhs) : "cc");
    bits |= (int)o << 3;
    __asm__ volatile("cmpl %2, %1\n\tsetg %0" : "=q"(o) : "r"(lhs), "r"(rhs) : "cc");
    bits |= (int)o << 4;
    __asm__ volatile("cmpl %2, %1\n\tsetge %0" : "=q"(o) : "r"(lhs), "r"(rhs) : "cc");
    bits |= (int)o << 5;
    __asm__ volatile("cmpl %2, %1\n\tsetb %0" : "=q"(o) : "r"(lhs), "r"(rhs) : "cc");
    bits |= (int)o << 6;
    __asm__ volatile("cmpl %2, %1\n\tsetbe %0" : "=q"(o) : "r"(lhs), "r"(rhs) : "cc");
    bits |= (int)o << 7;
    __asm__ volatile("cmpl %2, %1\n\tseta %0" : "=q"(o) : "r"(lhs), "r"(rhs) : "cc");
    bits |= (int)o << 8;
    __asm__ volatile("cmpl %2, %1\n\tsetae %0" : "=q"(o) : "r"(lhs), "r"(rhs) : "cc");
    bits |= (int)o << 9;
    return bits;
}

ISA_EXPORT int isa_cond(void)
{
    /* lhs=-5, rhs=3 (signed -5 < 3, unsigned 0xfffffffb > 3)
     * bits: eq ne l le g ge b be a ae
     *       0  1  1 1  0 0  0 0  1 1  => 0x30e */
    unsigned expected_neg = 0x30eu;
    if ((unsigned)cc_bits(-5, 3) != expected_neg)
        return 1;

    /* lhs=3, rhs=-5: signed 3 > -5, unsigned 3 < 0xfffffffb
     * bits: 0 1 0 0 1 1 1 1 0 0 = 0x0f2 */
    unsigned expected_pos = 0x0f2u;
    if ((unsigned)cc_bits(3, -5) != expected_pos)
        return 2;

    /* equal: eq=1 ne=0 l=0 le=1 g=0 ge=1 b=0 be=1 a=0 ae=1 => 0x2a9 */
    unsigned expected_eq = 0x2a9u;
    if ((unsigned)cc_bits(7, 7) != expected_eq)
        return 3;

    /*
     * Signed overflow condition: INT32_MAX cmp -1:
     * 0x7fffffff > -1 signed => g=1, l=0; unsigned 0x7fffffff < 0xffffffff
     * => b=1, a=0.  OF=1, SF=1, ZF=0.
     */
    unsigned overflow_expected = 0x0f2u;
    if ((unsigned)cc_bits(INT32_MAX, -1) != overflow_expected)
        return 4;

    return 0;
}

/* ------------------------------------------------------------------ */
/* Shifts / rotates                                                     */
/* ------------------------------------------------------------------ */

ISA_EXPORT int isa_shift(void)
{
    volatile unsigned v;
    volatile unsigned cnt;
    unsigned out;

    v = 0x12345678u;
    cnt = 8;
    __asm__ volatile("movl %1, %0\n\troll %%cl, %0"
                     : "=&r"(out) : "r"(v), "c"(cnt) : "cc");
    if (out != 0x34567812u)
        return 1;

    v = 0x12345678u;
    __asm__ volatile("movl %1, %0\n\trorl %%cl, %0" : "=&r"(out) : "r"(v), "c"(cnt) : "cc");
    if (out != 0x78123456u)
        return 2;

    v = 1u;
    cnt = 31;
    __asm__ volatile("movl %1, %0\n\tshll %%cl, %0" : "=&r"(out) : "r"(v), "c"(cnt) : "cc");
    if (out != 0x80000000u)
        return 3;

    /* Shift count is masked to 5 bits on x86: 33 == 1 */
    v = 0x40000000u;
    cnt = 33;
    __asm__ volatile("movl %1, %0\n\tshrl %%cl, %0" : "=&r"(out) : "r"(v), "c"(cnt) : "cc");
    if (out != 0x20000000u)
        return 4;

    v = 0x80000000u;
    cnt = 1;
    __asm__ volatile("movl %1, %0\n\tshrl %%cl, %0" : "=&r"(out) : "r"(v), "c"(cnt) : "cc");
    if (out != 0x40000000u)
        return 5;

    v = (unsigned)-16;
    cnt = 2;
    __asm__ volatile("movl %1, %0\n\tsarl %%cl, %0" : "=&r"(out) : "r"(v), "c"(cnt) : "cc");
    if ((int)out != -4)
        return 6;

    /* Flag checks: sar sets CF to last bit shifted out; shl sets ZF/CF. */
    {
        unsigned char cf = 0, zf = 0;
        v = (unsigned)-1;
        cnt = 1;
        __asm__ volatile(
            "movl %2, %%eax\n\t"
            "shll %%cl, %%eax\n\t"
            "setc %0\n\t"
            "setz %1"
            : "=q"(cf), "=q"(zf)
            : "r"(v), "c"(cnt)
            : "eax", "cc");
        if (cf != 1 || zf != 0)
            return 7;

        v = 1u;
        cnt = 1;
        __asm__ volatile(
            "movl %2, %%eax\n\t"
            "shrl %%cl, %%eax\n\t"
            "setc %0\n\t"
            "setz %1"
            : "=q"(cf), "=q"(zf)
            : "r"(v), "c"(cnt)
            : "eax", "cc");
        if (cf != 1 || zf != 1)
            return 8;
    }

    return 0;
}

/* ------------------------------------------------------------------ */
/* Sign / zero extension                                                */
/* ------------------------------------------------------------------ */

ISA_EXPORT int isa_sign_extend(void)
{
    volatile int8_t c = -1;
    volatile uint8_t uc = 0x80;
    volatile int16_t s = -32768;
    volatile uint16_t us = 0x8000;
    volatile int32_t i = INT32_MIN;
    long out;

    __asm__ volatile("movsbq %1, %0" : "=r"(out) : "m"(c));
    if (out != -1L)
        return 1;

    __asm__ volatile("movsbq %1, %0" : "=r"(out) : "m"(uc));
    if (out != -128L)
        return 2;

    __asm__ volatile("movzbq %1, %0" : "=r"(out) : "m"(uc));
    if (out != 128L)
        return 3;

    __asm__ volatile("movswq %1, %0" : "=r"(out) : "m"(s));
    if (out != -32768L)
        return 4;

    __asm__ volatile("movzwq %1, %0" : "=r"(out) : "m"(us));
    if (out != 32768L)
        return 5;

    /* movsxd: sign-extend 32-bit int to 64-bit long */
    __asm__ volatile("movslq %1, %0" : "=r"(out) : "m"(i));
    if (out != (long)INT32_MIN)
        return 6;

    /* Zero-extending movl from memory: upper 32 bits cleared */
    volatile uint32_t u32 = 0xffffffffu;
    unsigned long u64out;
    __asm__ volatile("movl %1, %k0" : "=r"(u64out) : "m"(u32));
    if (u64out != 0x00000000ffffffffUL)
        return 7;

    /* Sign-extending movsxd of -2 */
    volatile int32_t m2 = -2;
    __asm__ volatile("movslq %1, %0" : "=r"(out) : "m"(m2));
    if (out != -2L)
        return 8;

    /* C casts at char/short/int/long boundaries */
    volatile int8_t boundary_c = (int8_t)0x80;
    volatile int16_t boundary_s = (int16_t)0x8000;
    volatile int32_t boundary_i = (int32_t)0x80000000u;
    if ((long)boundary_c != -128L)
        return 9;
    if ((long)boundary_s != -32768L)
        return 10;
    if ((long)boundary_i != (long)INT32_MIN)
        return 11;
    if ((unsigned long)(uint32_t)boundary_i != 0x0000000080000000UL)
        return 12;

    return 0;
}

/* ------------------------------------------------------------------ */
/* SSE / SSE2 vector arithmetic and shuffles                           */
/* ------------------------------------------------------------------ */

ISA_EXPORT int isa_sse2_arith(void)
{
    int32_t tmp[4];
    float ftmp[4];

    __m128i a = _mm_setr_epi32(4, 3, 2, 1);
    __m128i b = _mm_setr_epi32(40, 30, 20, 10);
    __m128i sum = _mm_add_epi32(a, b);
    _mm_storeu_si128((__m128i *)tmp, sum);
    if (tmp[0] != 44 || tmp[1] != 33 || tmp[2] != 22 || tmp[3] != 11)
        return 1;

    __m128i diff = _mm_sub_epi32(b, a);
    _mm_storeu_si128((__m128i *)tmp, diff);
    if (tmp[0] != 36 || tmp[1] != 27 || tmp[2] != 18 || tmp[3] != 9)
        return 2;

    __m128i p = _mm_setr_epi16(2, -3, 4, -5, 6, -7, 8, -9);
    __m128i q = _mm_setr_epi16(10, 11, 12, 13, 14, 15, 16, 17);
    __m128i prod = _mm_mullo_epi16(p, q);
    int16_t stmp[8];
    _mm_storeu_si128((__m128i *)stmp, prod);
    if (stmp[0] != 20 || stmp[1] != -33 || stmp[5] != -105 || stmp[7] != -153)
        return 3;

    __m128 fa = _mm_setr_ps(1.0f, 2.0f, 3.0f, 4.0f);
    __m128 fb = _mm_setr_ps(0.5f, 0.25f, 2.0f, -1.0f);
    __m128 fsum = _mm_add_ps(fa, fb);
    __m128 fmul = _mm_mul_ps(fa, fb);
    _mm_storeu_ps(ftmp, fsum);
    if (ftmp[0] != 1.5f || ftmp[1] != 2.25f || ftmp[2] != 5.0f || ftmp[3] != 3.0f)
        return 4;
    _mm_storeu_ps(ftmp, fmul);
    if (ftmp[0] != 0.5f || ftmp[1] != 0.5f || ftmp[2] != 6.0f || ftmp[3] != -4.0f)
        return 5;

    __m128 da = _mm_setr_pd(1.5, -2.0);
    __m128 db = _mm_setr_pd(4.0, 3.0);
    double dtmp[2];
    _mm_storeu_pd(dtmp, _mm_add_pd(da, db));
    if (dtmp[0] != 5.5 || dtmp[1] != 1.0)
        return 6;
    _mm_storeu_pd(dtmp, _mm_mul_pd(da, db));
    if (dtmp[0] != 6.0 || dtmp[1] != -6.0)
        return 7;

    /* pshufd: reverse lanes */
    __m128i rev = _mm_shuffle_epi32(a, _MM_SHUFFLE(0, 1, 2, 3));
    _mm_storeu_si128((__m128i *)tmp, rev);
    if (tmp[0] != 1 || tmp[1] != 2 || tmp[2] != 3 || tmp[3] != 4)
        return 8;

    /* pcmpeqd */
    __m128i eq = _mm_cmpeq_epi32(a, _mm_setr_epi32(4, 0, 2, 1));
    _mm_storeu_si128((__m128i *)tmp, eq);
    if (tmp[0] != -1 || tmp[1] != 0 || tmp[2] != -1 || tmp[3] != -1)
        return 9;

    return 0;
}

__attribute__((target("ssse3")))
ISA_EXPORT int isa_ssse3_pshufb(void)
{
    __m128i v = _mm_setr_epi8(0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15);
    __m128i mask = _mm_setr_epi8(
        15, 14, 13, 12, 11, 10, 9, 8,
        7, 6, 5, 4, 3, 2, 1, 0);
    __m128i out = _mm_shuffle_epi8(v, mask);
    int8_t tmp[16];
    _mm_storeu_si128((__m128i *)tmp, out);
    for (int i = 0; i < 16; i++) {
        if (tmp[i] != (int8_t)(15 - i))
            return 1 + i;
    }

    /* High bit in mask selects zero byte */
    __m128i zmask = _mm_setr_epi8(
        0, (char)0x80, 2, (char)0x80, 4, (char)0x80, 6, (char)0x80,
        8, (char)0x80, 10, (char)0x80, 12, (char)0x80, 14, (char)0x80);
    __m128i zout = _mm_shuffle_epi8(v, zmask);
    _mm_storeu_si128((__m128i *)tmp, zout);
    for (int i = 0; i < 16; i++) {
        int expected = (i & 1) ? 0 : i;
        if (tmp[i] != (int8_t)expected)
            return 20 + i;
    }

    /* SSSE3 palignr: concatenate and shift right by 5 bytes */
    __m128i lo = _mm_setr_epi8(0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15);
    __m128i hi = _mm_setr_epi8(16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31);
    __m128i al = _mm_alignr_epi8(hi, lo, 5);
    _mm_storeu_si128((__m128i *)tmp, al);
    for (int i = 0; i < 16; i++) {
        if (tmp[i] != (int8_t)(i + 5))
            return 40 + i;
    }

    return 0;
}

__attribute__((target("sse4.1")))
ISA_EXPORT int isa_sse4_ptest(void)
{
    __m128i zero = _mm_setzero_si128();
    __m128i a = _mm_setr_epi32(1, 2, 3, 4);
    __m128i b = _mm_setr_epi32(4, 2, 8, 1);

    /* ptest: zf=1 when (a & b) == 0 */
    if (_mm_testz_si128(a, zero) != 1)
        return 1;
    if (_mm_testz_si128(a, b) != 0) /* lane 2 (value 2) overlaps */
        return 2;
    /* all-zero test on ~(a | b): ptest with all-ones marker */
    __m128i all = _mm_set1_epi32(-1);
    if (_mm_testc_si128(a, all) != 0)
        return 3;
    if (_mm_testc_si128(all, a) != 1)
        return 4;
    if (_mm_testnzc_si128(a, b) != 1)
        return 5;

    /* ptest with a disjoint pair must report zero (ZF=1) */
    __m128i c = _mm_setr_epi32(8, 16, 32, 64);
    if (_mm_testz_si128(a, c) != 1)
        return 6;

    /* pcmpeqq (SSE4.1) */
    __m128i x = _mm_set_epi64x(-1LL, 0x1122334455667788LL);
    __m128i y = _mm_set_epi64x(0LL, 0x1122334455667788LL);
    __m128i eq = _mm_cmpeq_epi64(x, y);
    int64_t tmp[2];
    _mm_storeu_si128((__m128i *)tmp, eq);
    if (tmp[0] != -1LL || tmp[1] != 0LL)
        return 7;

    /* pminsd / pmaxsd / pmulld */
    __m128i p = _mm_setr_epi32(-5, 10, -100, 7);
    __m128i q = _mm_setr_epi32(3, -2, 50, 7);
    int32_t t32[4];
    _mm_storeu_si128((__m128i *)t32, _mm_min_epi32(p, q));
    if (t32[0] != -5 || t32[1] != -2 || t32[2] != -100 || t32[3] != 7)
        return 8;
    _mm_storeu_si128((__m128i *)t32, _mm_max_epi32(p, q));
    if (t32[0] != 3 || t32[1] != 10 || t32[2] != 50 || t32[3] != 7)
        return 9;
    _mm_storeu_si128((__m128i *)t32, _mm_mullo_epi32(p, q));
    if (t32[0] != -15 || t32[1] != -20 || t32[2] != -5000 || t32[3] != 49)
        return 10;

    return 0;
}

__attribute__((target("sse4.2")))
ISA_EXPORT int isa_sse4_pcmpistri(void)
{
    char hay_buf[16] = "abcdef";
    char needle_any_buf[16] = "z9c";
    char needle_a_buf[16] = "za";
    char needle_eq_buf[16] = "abXdef";
    char needle_d_buf[16] = "d";
    __m128i hay = _mm_loadu_si128((const __m128i *)(const void *)hay_buf);
    __m128i needle_any =
        _mm_loadu_si128((const __m128i *)(const void *)needle_any_buf);
    /*
     * PCMPISTRI searches the second operand for a byte satisfying the
     * comparison against the first operand; the returned index refers to the
     * second operand.  EQUAL_ANY: first byte of "abcdef" matching any byte of
     * "z9c" is 'c' at index 2.
     */
    int idx = _mm_cmpistri(needle_any, hay,
                           _SIDD_CMP_EQUAL_ANY | _SIDD_UBYTE_OPS | _SIDD_LEAST_SIGNIFICANT);
    if (idx != 2)
        return 1;

    __m128i needle_a =
        _mm_loadu_si128((const __m128i *)(const void *)needle_a_buf);
    idx = _mm_cmpistri(needle_a, hay,
                       _SIDD_CMP_EQUAL_ANY | _SIDD_UBYTE_OPS | _SIDD_LEAST_SIGNIFICANT);
    if (idx != 0)
        return 2;

    /* EQUAL_EACH + NEGATIVE_POLARITY finds first mismatch:
     * "abXdef" differs from "abcdef" at index 2. */
    __m128i needle_eq =
        _mm_loadu_si128((const __m128i *)(const void *)needle_eq_buf);
    idx = _mm_cmpistri(needle_eq, hay,
                       _SIDD_CMP_EQUAL_EACH | _SIDD_NEGATIVE_POLARITY |
                       _SIDD_UBYTE_OPS | _SIDD_LEAST_SIGNIFICANT);
    if (idx != 2)
        return 3;

    /* pcmpestri with explicit lengths: find 'd' in haystack[0..5] */
    __m128i needle_d =
        _mm_loadu_si128((const __m128i *)(const void *)needle_d_buf);
    idx = _mm_cmpestri(needle_d, 1, hay, 6,
                       _SIDD_CMP_EQUAL_ANY | _SIDD_UBYTE_OPS | _SIDD_LEAST_SIGNIFICANT);
    if (idx != 3)
        return 4;

    return 0;
}

/* ------------------------------------------------------------------ */
/* SIMD intrinsics (SSE3 / SSSE3 / SSE4.1)                              */
/* ------------------------------------------------------------------ */

__attribute__((target("ssse3")))
ISA_EXPORT int isa_simd_intrinsics(void)
{
    int32_t tmp[4];

    /* SSE3: horizontal add */
    __m128i a = _mm_setr_epi32(1, 2, 3, 4);
    __m128i b = _mm_setr_epi32(10, 20, 30, 40);
    __m128i h = _mm_hadd_epi32(a, b);
    _mm_storeu_si128((__m128i *)tmp, h);
    if (tmp[0] != 3 || tmp[1] != 7 || tmp[2] != 30 || tmp[3] != 70)
        return 1;

    /* SSSE3: pabsd */
    __m128i s = _mm_setr_epi32(-1, -2, 3, INT32_MIN);
    __m128i ab = _mm_abs_epi32(s); /* abs(INT32_MIN) wraps to INT32_MIN */
    _mm_storeu_si128((__m128i *)tmp, ab);
    if (tmp[0] != 1 || tmp[1] != 2 || tmp[2] != 3 || tmp[3] != INT32_MIN)
        return 2;

    /* SSSE3: psignb */
    __m128i vals = _mm_setr_epi8(5, 6, 7, 8, 9, 10, 11, 12,
                                 13, 14, 15, 16, 17, 18, 19, 20);
    __m128i signs = _mm_setr_epi8(1, -1, 0, 1, -1, 0, 1, -1,
                                  0, 1, -1, 0, 1, -1, 0, 1);
    int8_t bt[16];
    _mm_storeu_si128((__m128i *)bt, _mm_sign_epi8(vals, signs));
    if (bt[0] != 5 || bt[1] != -6 || bt[2] != 0 || bt[4] != -9 || bt[7] != -12)
        return 3;

    /* 128-bit float vector dot via shuffle + add */
    __m128 v = _mm_setr_ps(1.0f, 2.0f, 3.0f, 4.0f);
    __m128 w = _mm_setr_ps(5.0f, 6.0f, 7.0f, 8.0f);
    __m128 prod = _mm_mul_ps(v, w); /* 5,12,21,32 */
    __m128 shuf = _mm_shuffle_ps(prod, prod, _MM_SHUFFLE(2, 3, 0, 1));
    __m128 partial = _mm_add_ps(prod, shuf); /* 17, 44, 17, 44 */
    __m128 shuf2 = _mm_shuffle_ps(partial, partial, _MM_SHUFFLE(1, 0, 3, 2));
    __m128 total = _mm_add_ps(partial, shuf2);
    float ft[4];
    _mm_storeu_ps(ft, total);
    if (ft[0] != 70.0f || ft[1] != 70.0f || ft[2] != 70.0f || ft[3] != 70.0f)
        return 4;

    return 0;
}

/* ------------------------------------------------------------------ */
/* x87 / long double                                                    */
/* ------------------------------------------------------------------ */

ISA_EXPORT int isa_x87_longdouble(void)
{
    /* Basic 80-bit arithmetic */
    volatile long double a = 1.5L;
    volatile long double b = 2.25L;
    long double c = a * b + 0.125L;
    if (c != 3.5L)
        return 1;

    volatile long double div = 3.0L / 4.0L;
    if (div != 0.75L)
        return 2;

    /*
     * Verify x87 extended precision (64-bit significand) survives:
     * 1.0L + 1e-18L differs from 1.0L in long double, but rounds back to
     * 1.0 when converted to double (IEEE double epsilon ~2.2e-16).
     */
    volatile long double one = 1.0L;
    volatile long double tiny = 1e-18L;
    long double sum = one + tiny;
    if (sum == one)
        return 3;
    if ((double)sum != 1.0)
        return 4;

    /* Conversions between long double and integer/double */
    volatile long double x = 123456789.75L;
    long long li = (long long)x;
    if (li != 123456789LL)
        return 5;
    double d = (double)x;
    if (d != 123456789.75)
        return 6;
    volatile double dsrc = -0.5;
    long double ld = (long double)dsrc;
    if (ld != -0.5L)
        return 7;

    volatile long double neg = -40.25L;
    long long trunc = (long long)neg;
    if (trunc != -40LL)
        return 8;

    /* fld/fstp round trip via inline asm */
    {
        volatile long double in = 987654321.125L;
        long double out = 0.0L;
        __asm__ volatile("fldt %1\n\tfstpt %0" : "=m"(out) : "m"(in) : "st");
        if (out != 987654321.125L)
            return 9;
    }

    /* Comparison against fixed golden hex-ish constant */
    volatile long double g = 8.0L * 0.125L + 0.5L; /* 1.5 */
    if (!(g == 1.5L) || (g < 1.5L) || (g > 1.5L))
        return 10;

    return 0;
}

/* ------------------------------------------------------------------ */
/* Atomic operations with 8 threads x 100000 increments                 */
/* ------------------------------------------------------------------ */

static long isa_atomic_counter;

static void *isa_atomic_worker(void *arg)
{
    (void)arg;
    for (int i = 0; i < 100000; i++) {
        __atomic_fetch_add(&isa_atomic_counter, 1, __ATOMIC_RELAXED);
    }
    return NULL;
}

ISA_EXPORT int isa_atomic_threads(void)
{
    pthread_t th[8];
    __atomic_store_n(&isa_atomic_counter, 0, __ATOMIC_SEQ_CST);

    for (int i = 0; i < 8; i++) {
        if (pthread_create(&th[i], NULL, isa_atomic_worker, NULL) != 0)
            return 1;
    }
    for (int i = 0; i < 8; i++) {
        if (pthread_join(th[i], NULL) != 0)
            return 2;
    }
    if (__atomic_load_n(&isa_atomic_counter, __ATOMIC_SEQ_CST) != 800000L)
        return 3;

    /* Single-thread compare-exchange sanity */
    long expected = 800000L;
    if (!__atomic_compare_exchange_n(&isa_atomic_counter, &expected, 42L, 0,
                                     __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
        return 4;
    if (__atomic_load_n(&isa_atomic_counter, __ATOMIC_SEQ_CST) != 42L)
        return 5;
    if (__atomic_exchange_n(&isa_atomic_counter, 7L, __ATOMIC_SEQ_CST) != 42L)
        return 6;

    return 0;
}

/* ------------------------------------------------------------------ */
/* String / memory / rep movsb & stosb                                  */
/* ------------------------------------------------------------------ */

ISA_EXPORT int isa_string_memory(void)
{
    const char *src = "weft-x86_64-isa";
    char buf[64];
    char dst[64];

    if (strlen(src) != 15)
        return 1;

    memset(buf, 'A', sizeof(buf));
    memcpy(buf, src, strlen(src) + 1);
    if (memcmp(buf, "weft-x86_64-isa", 16) != 0)
        return 2;
    if (strcmp(buf, "weft-x86_64-isa") != 0)
        return 3;
    if (strncmp(buf, "weft-x86", 8) != 0 || strncmp(buf, "weft-y", 6) == 0)
        return 4;

    memmove(buf + 5, buf, 15);
    if (memcmp(buf + 5, "weft-x86_64-isa", 15) != 0)
        return 5;

    memmove(buf, buf + 5, 15);
    if (memcmp(buf, "weft-x86_64-isa", 15) != 0)
        return 6;

    /* strchr/strrchr/strstr */
    if (strchr(src, '_') != src + 8)
        return 7;
    if (strrchr(src, 'a') != src + 14)
        return 8;
    if (strstr(src, "x86_64") != src + 5)
        return 9;

    /* rep stosb fills 16 bytes with 0x5a */
    {
        char fill[16];
        char *p = fill;
        size_t n = sizeof(fill);
        unsigned char val = 0x5a;
        __asm__ volatile("cld\n\trep stosb"
                         : "+D"(p), "+c"(n)
                         : "a"(val)
                         : "memory");
        for (int i = 0; i < 16; i++) {
            if (fill[i] != 0x5a)
                return 10 + i;
        }
    }

    /* rep movsb copies the golden string */
    {
        char copy[32];
        memset(copy, 0, sizeof(copy));
        const char *sp = src;
        char *dp = copy;
        size_t n = 16;
        __asm__ volatile("cld\n\trep movsb"
                         : "+S"(sp), "+D"(dp), "+c"(n)
                         :
                         : "memory");
        if (memcmp(copy, "weft-x86_64-isa", 16) != 0)
            return 30;
    }

    /* repne scasb finds NUL */
    {
        const char *hp = src;
        size_t n = 16;
        unsigned char zero = 0;
        __asm__ volatile("cld\n\trepne scasb"
                         : "+D"(hp), "+c"(n)
                         : "a"(zero)
                         : "cc", "memory");
        if ((size_t)(hp - src - 1) != 15)
            return 31;
    }

    dst[0] = 'Z';
    dst[1] = '\0';
    if (strcmp(dst, "Z") != 0)
        return 32;

    return 0;
}

/* ------------------------------------------------------------------ */
/* TLS: initial-exec / local-dynamic / global-dynamic (+ local-exec)   */
/* ------------------------------------------------------------------ */

__thread int isa_tls_gd __attribute__((tls_model("global-dynamic"))) = 33;
static __thread int isa_tls_ld __attribute__((tls_model("local-dynamic"))) = 22;
__thread int isa_tls_ie __attribute__((tls_model("initial-exec"))) = 11;

#ifdef WEFT_TLS_LOCAL_EXEC
static __thread int isa_tls_le __attribute__((tls_model("local-exec"))) = 44;
#endif

static int isa_tls_read_all(void)
{
    int sum = isa_tls_gd + isa_tls_ld + isa_tls_ie;
#ifdef WEFT_TLS_LOCAL_EXEC
    sum += isa_tls_le;
#endif
    return sum;
}

struct isa_tls_worker_arg {
    int result;
};

static void *isa_tls_worker(void *arg)
{
    struct isa_tls_worker_arg *wa = (struct isa_tls_worker_arg *)arg;
    /* Fresh thread must see initial TLS image values. */
    int ok = 0;
    if (isa_tls_gd == 33 && isa_tls_ld == 22 && isa_tls_ie == 11) {
        ok = 1;
#ifdef WEFT_TLS_LOCAL_EXEC
        if (isa_tls_le != 44)
            ok = 0;
#endif
    }
    /* Modify this thread's copies; must not affect main thread. */
    isa_tls_gd = 1033;
    isa_tls_ld = 1022;
    isa_tls_ie = 1011;
#ifdef WEFT_TLS_LOCAL_EXEC
    isa_tls_le = 1044;
#endif
    if (isa_tls_read_all() != 1033 + 1022 + 1011 +
#ifdef WEFT_TLS_LOCAL_EXEC
                                1044
#else
                                0
#endif
    )
        ok = 0;
    wa->result = ok ? 0 : 1;
    return NULL;
}

ISA_EXPORT int isa_tls_local_exec_supported(void)
{
#ifdef WEFT_TLS_LOCAL_EXEC
    return 1;
#else
    return 0;
#endif
}

ISA_EXPORT int isa_tls_models(void)
{
    if (isa_tls_read_all() != 33 + 22 + 11)
        return 1;
    if (isa_tls_read_all() == 33 + 22 + 11 &&
        (isa_tls_gd != 33 || isa_tls_ld != 22 || isa_tls_ie != 11))
        return 2;

    /* Mutate main thread values, then spawn worker that must see originals. */
    isa_tls_gd = 133;
    isa_tls_ld = 122;
    isa_tls_ie = 111;
#ifdef WEFT_TLS_LOCAL_EXEC
    isa_tls_le = 144;
#endif
    if (isa_tls_gd != 133 || isa_tls_ld != 122 || isa_tls_ie != 111)
        return 3;

    struct isa_tls_worker_arg arg = { .result = 1 };
    pthread_t th;
    if (pthread_create(&th, NULL, isa_tls_worker, &arg) != 0)
        return 4;
    if (pthread_join(th, NULL) != 0)
        return 5;
    if (arg.result != 0)
        return 6;

    /* Main thread values must be untouched by the worker */
    if (isa_tls_gd != 133 || isa_tls_ld != 122 || isa_tls_ie != 111)
        return 7;

    /* Restore defaults for later cases in the same process */
    isa_tls_gd = 33;
    isa_tls_ld = 22;
    isa_tls_ie = 11;
#ifdef WEFT_TLS_LOCAL_EXEC
    isa_tls_le = 44;
#endif
    if (isa_tls_read_all() != 33 + 22 + 11 +
#ifdef WEFT_TLS_LOCAL_EXEC
                                44
#else
                                0
#endif
    )
        return 8;

    return 0;
}

#ifdef WEFT_TLS_LOCAL_EXEC
ISA_EXPORT int isa_tls_local_exec(void)
{
    if (isa_tls_le != 44)
        return 1;
    isa_tls_le = 77;
    if (isa_tls_le != 77)
        return 2;
    isa_tls_le = 44;
    return 0;
}
#else
ISA_EXPORT int isa_tls_local_exec(void)
{
    return 42; /* not compiled in: host should skip instead of calling */
}
#endif

/* ------------------------------------------------------------------ */
/* switch jump table / indirect calls / setjmp-longjmp                  */
/* ------------------------------------------------------------------ */

__attribute__((noinline))
static int isa_switch_fn(int x)
{
    switch (x) {
    case 0: return 100;
    case 1: return 101;
    case 2: return 104;
    case 3: return 109;
    case 4: return 116;
    case 5: return 125;
    case 6: return 136;
    case 7: return 149;
    case 8: return 164;
    case 9: return 181;
    case 10: return 200;
    case 11: return 221;
    case 12: return 244;
    case 13: return 269;
    case 14: return 296;
    case 15: return 325;
    default: return -1;
    }
}

static int isa_call0(int x) { return x + 7; }
static int isa_call1(int x) { return x * 3; }
static int isa_call2(int x) { return x - 11; }
static int isa_call3(int x) { return x * x; }

static jmp_buf isa_jmpbuf;

__attribute__((noinline))
static void isa_do_longjmp(int value)
{
    longjmp(isa_jmpbuf, value);
}

ISA_EXPORT int isa_control_flow(void)
{
    for (int i = 0; i < 16; i++) {
        int expected = i * i + 100;
        if (isa_switch_fn(i) != expected)
            return 1 + i;
    }
    if (isa_switch_fn(-1) != -1 || isa_switch_fn(16) != -1 || isa_switch_fn(1000) != -1)
        return 20;

    int (*volatile fns[4])(int) = { isa_call0, isa_call1, isa_call2, isa_call3 };
    int args[4] = { 5, 6, -3, 9 };
    int expect[4] = { 12, 18, -14, 81 };
    for (int i = 0; i < 4; i++) {
        if (fns[i](args[i]) != expect[i])
            return 30 + i;
    }

    /* setjmp returns 0 first; longjmp supplies 42 */
    volatile int stage = 0;
    int r = setjmp(isa_jmpbuf);
    if (r == 0) {
        stage = 1;
        isa_do_longjmp(42);
        return 40; /* unreachable */
    }
    if (r != 42)
        return 41;
    if (stage != 1)
        return 42;

    /* Second jump with value 7 */
    r = setjmp(isa_jmpbuf);
    if (r == 0)
        isa_do_longjmp(7);
    if (r != 7)
        return 43;

    return 0;
}

/* ------------------------------------------------------------------ */
/* libc basics: malloc/realloc/calloc, fopen/fread/fwrite, pthread      */
/* ------------------------------------------------------------------ */

ISA_EXPORT int isa_malloc_basic(void)
{
    unsigned char *p = (unsigned char *)malloc(256);
    if (!p)
        return 1;
    for (int i = 0; i < 256; i++)
        p[i] = (unsigned char)(i ^ 0x5a);
    p = (unsigned char *)realloc(p, 512);
    if (!p)
        return 2;
    for (int i = 0; i < 256; i++) {
        if (p[i] != (unsigned char)(i ^ 0x5a))
            return 3 + (i & 0x3f);
    }
    for (int i = 256; i < 512; i++)
        p[i] = (unsigned char)(0xff - (i & 0xff));

    int *z = (int *)calloc(64, sizeof(int));
    if (!z)
        return 10;
    for (int i = 0; i < 64; i++) {
        if (z[i] != 0)
            return 11;
    }
    z[63] = 0x1234;
    if (z[63] != 0x1234)
        return 12;

    free(z);
    free(p);
    return 0;
}

ISA_EXPORT int isa_fopen_basic(void)
{
    const char *tmp = getenv("TMPDIR");
    char root[256];
    char path[320];
    char missing_path[320];
    char buf[32];
    const char *msg = "weft-libc-ok";
    FILE *fp = NULL;
    FILE *bad = NULL;
    size_t n = 0;
    int ret = 0;

    if (tmp == NULL || tmp[0] == '\0')
        tmp = "/tmp";
    if (snprintf(root, sizeof(root), "%s/weft_isa_XXXXXX", tmp) >=
        (int)sizeof(root))
        return 9;
    if (mkdtemp(root) == NULL)
        return 10;
    if (snprintf(path, sizeof(path), "%s/data.tmp", root) >=
            (int)sizeof(path) ||
        snprintf(missing_path, sizeof(missing_path), "%s/definitely_missing",
                 root) >= (int)sizeof(missing_path)) {
        ret = 11;
        goto cleanup;
    }

    fp = fopen(path, "wb+");
    if (!fp) {
        ret = 1;
        goto cleanup;
    }
    if (fwrite(msg, 1, strlen(msg), fp) != strlen(msg)) {
        ret = 2;
        goto cleanup;
    }
    if (fflush(fp) != 0) {
        ret = 3;
        goto cleanup;
    }
    if (fseek(fp, 0, SEEK_SET) != 0) {
        ret = 4;
        goto cleanup;
    }
    memset(buf, 0, sizeof(buf));
    n = fread(buf, 1, sizeof(buf) - 1, fp);
    if (n != strlen(msg)) {
        ret = 5;
        goto cleanup;
    }
    if (strcmp(buf, "weft-libc-ok") != 0) {
        ret = 6;
        goto cleanup;
    }

    /* Negative path: fopen missing file must return NULL and set errno. */
    errno = 0;
    bad = fopen(missing_path, "rb");
    if (bad != NULL) {
        ret = 7;
        goto cleanup;
    }
    if (errno != ENOENT)
        ret = 8;

cleanup:
    if (bad != NULL)
        fclose(bad);
    if (fp != NULL)
        fclose(fp);
    unlink(path);
    rmdir(root);
    return ret;
}

static void *isa_pthread_worker(void *arg)
{
    int *v = (int *)arg;
    *v = *v * 2 + 1;
    return (void *)(intptr_t)77;
}

ISA_EXPORT int isa_pthread_basic(void)
{
    int value = 20;
    pthread_t th;
    if (pthread_create(&th, NULL, isa_pthread_worker, &value) != 0)
        return 1;
    void *ret = NULL;
    if (pthread_join(th, &ret) != 0)
        return 2;
    if (value != 41)
        return 3;
    if ((intptr_t)ret != 77)
        return 4;

    pthread_mutex_t mtx = PTHREAD_MUTEX_INITIALIZER;
    if (pthread_mutex_lock(&mtx) != 0)
        return 5;
    if (pthread_mutex_unlock(&mtx) != 0)
        return 6;
    pthread_mutex_destroy(&mtx);

    return 0;
}

/* ------------------------------------------------------------------ */
/* Optional CPU features: AVX / CRC32                                   */
/* ------------------------------------------------------------------ */

ISA_EXPORT long isa_cpu_features(void)
{
    unsigned a = 1, b = 0, c = 0, d = 0;
    __asm__ volatile("cpuid" : "+a"(a), "=b"(b), "=c"(c), "=d"(d) : "c"(0));
    long bits = 0;
    if (c & (1u << 20))
        bits |= 1; /* SSE4.2 */
    if (c & (1u << 28))
        bits |= 2; /* AVX */
    if (c & (1u << 20))
        bits |= 4; /* CRC32 (part of SSE4.2) */
    return bits;
}

__attribute__((target("avx")))
ISA_EXPORT int isa_avx_vec(void)
{
    __m256 a = _mm256_setr_ps(1.0f, 2.0f, 3.0f, 4.0f, 5.0f, 6.0f, 7.0f, 8.0f);
    __m256 b = _mm256_setr_ps(8.0f, 7.0f, 6.0f, 5.0f, 4.0f, 3.0f, 2.0f, 1.0f);
    __m256 sum = _mm256_add_ps(a, b); /* all 9 */
    __m256 scaled = _mm256_mul_ps(sum, _mm256_set1_ps(2.0f)); /* all 18 */
    float out[8];
    _mm256_storeu_ps(out, scaled);
    for (int i = 0; i < 8; i++) {
        if (out[i] != 18.0f)
            return 1 + i;
    }
    /* AVX 256-bit subtract */
    __m256 diff = _mm256_sub_ps(b, a);
    _mm256_storeu_ps(out, diff);
    for (int i = 0; i < 8; i++) {
        float expected = (float)(7 - 2 * i);
        if (out[i] != expected)
            return 10 + i;
    }
    return 0;
}

__attribute__((target("sse4.2,crc32")))
ISA_EXPORT int isa_crc32(void)
{
    const unsigned char data[] = "123456789";
    uint32_t crc = 0xffffffffu;
    for (size_t i = 0; i < 9; i++)
        crc = _mm_crc32_u8(crc, data[i]);
    crc ^= 0xffffffffu;
    /* CRC-32C (Castagnoli) check value for "123456789" */
    if (crc != 0xe3069283u)
        return 1;

    /* Multi-byte crc32q intrinsic path */
    uint64_t v = 0x0123456789abcdefULL;
    uint32_t crc2 = 0xffffffffu;
    crc2 = _mm_crc32_u64(crc2, v);
    if (crc2 != 0x9a4f27dcu)
        return 2;
    return 0;
}
