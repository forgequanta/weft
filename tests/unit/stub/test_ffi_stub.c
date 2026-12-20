/* Unit tests for Weft portable host libffi call stub / closure wrapper. */
#define _GNU_SOURCE 1
#include <dlfcn.h>
#include <malloc.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "stub/weft_stub.h"
#include "abi/classify.h"
#include "abi/weft_abi.h"
#include "sig/weft_sig.h"

static int g_pass = 0;
static int g_fail = 0;
static int g_skip = 0;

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

#define SKIP(reason)                                                       \
    do {                                                                   \
        g_skip++;                                                          \
        printf("[SKIP] %s\n", reason);                                     \
    } while (0)

/* ---- helpers ---- */

static int parse_ok(const char *sig, weft_sig_parsed **out)
{
    char err[256];
    int rc;
    err[0] = '\0';
    *out = NULL;
    rc = weft_sig_parse(sig, out, err, sizeof(err));
    if (rc != WEFT_OK) {
        g_fail++;
        fprintf(stderr, "FAIL parse_ok(\"%s\") rc=%d err=\"%s\"\n",
                sig, rc, err);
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

static long double ld_from_x87_value(const unsigned char x87[16])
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

/* ---- C test functions (host LoongArch64 ABI) ---- */

static int f_add_i(int a, int b) { return a + b; }

static int f_small_args(uint8_t a, int8_t b, uint16_t c, int16_t d,
                        uint32_t e, int32_t f, uint64_t g, int64_t h,
                        void *p)
{
    return a == 0xAB && b == -5 && c == 0xBEEF && d == -1234 &&
           e == 0xDEADBEEFu && f == -123456 &&
           g == 0x1122334455667788ULL &&
           h == -0x1122334455667788LL && p == (void *)0x1234;
}

static uint8_t f_ret_u8(void) { return 0xAB; }
static int8_t f_ret_i8(void) { return (int8_t)-5; }
static uint16_t f_ret_u16(void) { return 0xBEEF; }
static int16_t f_ret_i16(void) { return -1234; }
static uint32_t f_ret_u32(void) { return 0xDEADBEEFu; }
static int32_t f_ret_i32(void) { return -123456; }
static uint64_t f_ret_u64(void) { return 0x1122334455667788ULL; }
static int64_t f_ret_i64(void) { return -0x1122334455667788LL; }

static float f_add_f(float a, float b) { return a + b; }
static double f_add_d(double a, double b) { return a + b; }
static long double f_add_ld(long double a, long double b) { return a + b; }
static long double f_prec_ld(void) { return 1.0L + ldexpl(1.0L, -60); }

static void *f_echo_ptr(void *p) { return p; }
static size_t f_strlen_wrap(const char *s) { return s ? strlen(s) : 0; }

static void f_touch_v(int *p)
{
    if (p)
        *p = 42;
}

static int f_sum8i(int a, int b, int c, int d, int e, int f, int g, int h)
{
    return a + b + c + d + e + f + g + h;
}

static double f_sum10d(double a, double b, double c, double d, double e,
                       double f, double g, double h, double i, double j)
{
    return a + b + c + d + e + f + g + h + i + j;
}

static double f_mixed_overflow(int i1, int i2, int i3, int i4, int i5,
                               int i6, int i7, int i8,
                               double d1, double d2, double d3, double d4,
                               double d5, double d6, double d7, double d8,
                               double d9, double d10)
{
    double s = (double)(i1 + i2 + i3 + i4 + i5 + i6 + i7 + i8);
    s += d1 + d2 + d3 + d4 + d5 + d6 + d7 + d8 + d9 + d10;
    return s;
}

/* structs/unions */
struct S8 { int a, b; };
struct S12 { int a, b, c; };
struct S16 { double a, b; };
struct S16DI { double d; int i; };
struct S16ID { int i; double d; };
struct S24 { int64_t a, b, c; };
struct S32 { double a[4]; };
struct SNested { int a; struct { int b; } inner; };
struct SArr { int a[3]; };
union U4 { int i; float f; };
union U8 { int64_t l; double d; };
union U16 { double v[2]; };

static struct S8 f_s8(struct S8 s)
{
    s.a += 1;
    s.b += 2;
    return s;
}

static struct S12 f_s12(struct S12 s)
{
    struct S12 r;
    r.a = s.a + 1;
    r.b = s.b + 2;
    r.c = s.c + 3;
    return r;
}

static struct S16 f_s16(struct S16 s)
{
    struct S16 r;
    r.a = s.a + 1.5;
    r.b = s.b + 2.5;
    return r;
}

static struct S16DI f_s16di(struct S16DI s)
{
    struct S16DI r;
    memset(&r, 0, sizeof(r));
    r.d = s.d + 1.25;
    r.i = s.i + 7;
    return r;
}

static struct S16ID f_s16id(struct S16ID s)
{
    struct S16ID r;
    memset(&r, 0, sizeof(r));
    r.i = s.i + 7;
    r.d = s.d + 1.25;
    return r;
}

static struct S24 f_s24(struct S24 s)
{
    struct S24 r;
    r.a = s.a + 1;
    r.b = s.b + 2;
    r.c = s.c + 3;
    return r;
}

static struct S32 f_s32(struct S32 s)
{
    struct S32 r;
    int k;
    for (k = 0; k < 4; k++)
        r.a[k] = s.a[k] + (double)(k + 1);
    return r;
}

static struct SNested f_snested(struct SNested s)
{
    struct SNested r;
    r.a = s.a + 10;
    r.inner.b = s.inner.b + 20;
    return r;
}

static struct SArr f_sarr(struct SArr s)
{
    struct SArr r;
    r.a[0] = s.a[0] + 1;
    r.a[1] = s.a[1] + 2;
    r.a[2] = s.a[2] + 3;
    return r;
}

static union U4 f_u4(union U4 u)
{
    union U4 r;
    memset(&r, 0, sizeof(r));
    r.i = u.i + 1;
    return r;
}

static union U8 f_u8(union U8 u)
{
    union U8 r;
    memset(&r, 0, sizeof(r));
    r.l = u.l + 5;
    return r;
}

static union U16 f_u16(union U16 u)
{
    union U16 r;
    r = u;
    return r;
}

/* variadic functions */
static int f_var_sum(int n, ...)
{
    va_list ap;
    int i, s = 0;
    va_start(ap, n);
    for (i = 0; i < n; i++)
        s += va_arg(ap, int);
    va_end(ap);
    return s;
}

static double f_var_dsum(int n, ...)
{
    va_list ap;
    int i;
    double s = 0.0;
    va_start(ap, n);
    for (i = 0; i < n; i++)
        s += va_arg(ap, double);
    va_end(ap);
    return s;
}

/* ---- tests ---- */

static int parse_type_sig(const char *type_sig, weft_sig_parsed **out)
{
    char full[512];
    snprintf(full, sizeof(full), "vF%s", type_sig);
    return parse_ok(full, out);
}

static void test_type_mapping(void)
{
    weft_sig_parsed *p = NULL;
    weft_stub_type *st = NULL;
    char err[256];

    struct {
        const char *sig;
        ffi_type *expected;
    } prims[] = {
        { "B", &ffi_type_uint8 }, { "b", &ffi_type_sint8 },
        { "S", &ffi_type_uint16 }, { "s", &ffi_type_sint16 },
        { "I", &ffi_type_uint32 }, { "i", &ffi_type_sint32 },
        { "L", &ffi_type_uint64 }, { "l", &ffi_type_sint64 },
        { "p", &ffi_type_pointer }, { "f", &ffi_type_float },
        { "d", &ffi_type_double }, { "D", &ffi_type_longdouble },
        { "A", &ffi_type_pointer },
    };
    size_t i;
    for (i = 0; i < sizeof(prims) / sizeof(prims[0]); i++) {
        CHECK(parse_type_sig(prims[i].sig, &p) == WEFT_OK);
        st = NULL;
        err[0] = '\0';
        CHECK(weft_stub_type_from_sig(&p->args[0], &st, err, sizeof(err)) ==
              WEFT_OK);
        CHECK(st != NULL);
        CHECK(weft_stub_type_ffi(st) == prims[i].expected);
        weft_stub_type_destroy(st);
        weft_sig_free(p);
    }

    /* void return type */
    CHECK(parse_ok("vFv", &p) == WEFT_OK);
    st = NULL;
    CHECK(weft_stub_type_from_sig(&p->ret, &st, err, sizeof(err)) == WEFT_OK);
    CHECK(weft_stub_type_ffi(st) == &ffi_type_void);
    CHECK(weft_stub_type_size(st) == 0);
    weft_stub_type_destroy(st);
    weft_sig_free(p);

    /* 4/8-byte union integer mapping, nested struct/array expansion. */
    {
        struct {
            const char *sig;
            ffi_type *expected;
            size_t size;
        } cases[] = {
            { "U{ii}", &ffi_type_uint32, 4 },
            { "U{if}", &ffi_type_uint32, 4 },
            { "U{ld}", &ffi_type_uint64, 8 },
        };
        for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
            CHECK(parse_type_sig(cases[i].sig, &p) == WEFT_OK);
            st = NULL;
            err[0] = '\0';
            CHECK(weft_stub_type_from_sig(&p->args[0], &st, err,
                                          sizeof(err)) == WEFT_OK);
            CHECK(weft_stub_type_ffi(st) == cases[i].expected);
            CHECK(weft_stub_type_size(st) == cases[i].size);
            weft_stub_type_destroy(st);
            weft_sig_free(p);
        }
    }

    {
        const char *structs[] = { "H{ii}", "H{iii}", "H{dd}", "H{iH{i}}",
                                  "H{i3}" };
        for (i = 0; i < sizeof(structs) / sizeof(structs[0]); i++) {
            CHECK(parse_type_sig(structs[i], &p) == WEFT_OK);
            st = NULL;
            err[0] = '\0';
            CHECK(weft_stub_type_from_sig(&p->args[0], &st, err,
                                          sizeof(err)) == WEFT_OK);
            CHECK(weft_stub_type_ffi(st)->type == FFI_TYPE_STRUCT);
            CHECK(weft_stub_type_ffi(st)->elements != NULL);
            weft_stub_type_destroy(st);
            weft_sig_free(p);
        }
    }

    /* 16-byte union must be rejected explicitly (2.7 spike limit). */
    CHECK(parse_type_sig("U{d2}", &p) == WEFT_OK);
    st = NULL;
    err[0] = '\0';
    CHECK(weft_stub_type_from_sig(&p->args[0], &st, err, sizeof(err)) ==
          WEFT_ERR_UNSUPPORTED);
    CHECK(st == NULL);
    CHECK(err[0] != '\0');

    /* Error handling. */
    err[0] = '\0';
    CHECK(weft_stub_type_from_sig(NULL, &st, err, sizeof(err)) < 0);
    CHECK(weft_stub_type_from_sig(&p->args[0], NULL, err, sizeof(err)) < 0);
    weft_stub_type_destroy(NULL);
    weft_sig_free(p);

    /* Bitfield layout -> storage-unit integer ffi type. */
    {
        weft_abi_field_desc f[2];
        weft_abi_desc d;
        weft_abi_struct_layout lay;

        memset(f, 0, sizeof(f));
        f[0].type.kind = WEFT_SIG_I32;
        f[0].type.array_count = 1;
        f[0].is_bitfield = 1;
        f[0].bit_width = 3;
        f[1].type.kind = WEFT_SIG_I32;
        f[1].type.array_count = 1;
        f[1].is_bitfield = 1;
        f[1].bit_width = 5;
        memset(&d, 0, sizeof(d));
        d.fields = f;
        d.field_count = 2;
        memset(&lay, 0, sizeof(lay));
        err[0] = '\0';
        CHECK(weft_abi_layout_desc(&d, &lay, err, sizeof(err)) == WEFT_OK);
        st = NULL;
        CHECK(weft_stub_type_from_layout(&lay, &st, err, sizeof(err)) ==
              WEFT_OK);
        CHECK(weft_stub_type_ffi(st) == &ffi_type_uint32);
        CHECK(weft_stub_type_size(st) == 4);
        weft_stub_type_destroy(st);
        weft_abi_struct_layout_free(&lay);

        /* 1-byte bitfield storage unit -> uint8. */
        memset(f, 0, sizeof(f));
        f[0].type.kind = WEFT_SIG_U8;
        f[0].type.array_count = 1;
        f[0].is_bitfield = 1;
        f[0].bit_width = 4;
        d.field_count = 1;
        memset(&lay, 0, sizeof(lay));
        CHECK(weft_abi_layout_desc(&d, &lay, err, sizeof(err)) == WEFT_OK);
        st = NULL;
        CHECK(weft_stub_type_from_layout(&lay, &st, err, sizeof(err)) ==
              WEFT_OK);
        CHECK(weft_stub_type_ffi(st) == &ffi_type_uint8);
        CHECK(weft_stub_type_size(st) == 1);
        weft_stub_type_destroy(st);
        weft_abi_struct_layout_free(&lay);

        /* Packed bitfield aggregate with size 5 is unsupported. */
        memset(f, 0, sizeof(f));
        f[0].type.kind = WEFT_SIG_I32;
        f[0].type.array_count = 1;
        f[0].is_bitfield = 1;
        f[0].bit_width = 30;
        f[1].type.kind = WEFT_SIG_I32;
        f[1].type.array_count = 1;
        f[1].is_bitfield = 1;
        f[1].bit_width = 4;
        d.packed = 1;
        d.field_count = 2;
        memset(&lay, 0, sizeof(lay));
        CHECK(weft_abi_layout_desc(&d, &lay, err, sizeof(err)) == WEFT_OK);
        CHECK(lay.size == 5);
        st = NULL;
        err[0] = '\0';
        CHECK(weft_stub_type_from_layout(&lay, &st, err, sizeof(err)) ==
              WEFT_ERR_UNSUPPORTED);
        CHECK(st == NULL && err[0] != '\0');
        weft_abi_struct_layout_free(&lay);
    }
}

static void test_call_scalars(void)
{
    weft_sig_parsed *p = NULL;
    weft_abi_value args[24];
    weft_abi_value ret;
    char err[256];

    /* int add */
    CHECK(parse_ok("iFii", &p) == WEFT_OK);
    args[0] = val_int(3);
    args[1] = val_int(4);
    memset(&ret, 0, sizeof(ret));
    err[0] = '\0';
    CHECK(weft_stub_call((void *)f_add_i, p, args, &ret, err,
                         sizeof(err)) == WEFT_OK);
    CHECK(ret.kind == WEFT_ABI_VALUE_INT && ret.u64 == 7);
    weft_sig_free(p);

    /* all small integer / 64-bit / pointer args */
    CHECK(parse_ok("iFBbSsIiLlp", &p) == WEFT_OK);
    args[0] = val_int(0xAB);
    args[1] = val_int((uint64_t)(int64_t)-5);
    args[2] = val_int(0xBEEF);
    args[3] = val_int((uint64_t)(int64_t)-1234);
    args[4] = val_int(0xDEADBEEFu);
    args[5] = val_int((uint64_t)(int64_t)-123456);
    args[6] = val_int(0x1122334455667788ULL);
    args[7] = val_int((uint64_t)(int64_t)(-0x1122334455667788LL));
    args[8] = val_int(0x1234);
    memset(&ret, 0, sizeof(ret));
    CHECK(weft_stub_call((void *)f_small_args, p, args, &ret, err,
                         sizeof(err)) == WEFT_OK);
    CHECK(ret.kind == WEFT_ABI_VALUE_INT && ret.u64 == 1);
    weft_sig_free(p);

    /* Sub-word return normalization + adjacent canary integrity. */
    {
        const struct {
            const char *sig;
            void *fn;
            uint64_t expected;
        } cases[] = {
            { "BFv", (void *)f_ret_u8, 0xABULL },
            { "bFv", (void *)f_ret_i8, 0xFFFFFFFFFFFFFFFBULL },
            { "SFv", (void *)f_ret_u16, 0xBEEFULL },
            { "sFv", (void *)f_ret_i16, 0xFFFFFFFFFFFFFB2EULL },
            { "IFv", (void *)f_ret_u32, 0xDEADBEEFULL },
            { "iFv", (void *)f_ret_i32, 0xFFFFFFFFFFFE1DC0ULL },
            { "LFv", (void *)f_ret_u64, 0x1122334455667788ULL },
            { "lFv", (void *)f_ret_i64, 0xEEDDCCBBAA998878ULL },
        };
        volatile uint64_t canary_a = 0xA5A5A5A5A5A5A5A5ULL;
        volatile uint64_t canary_b = 0x5A5A5A5A5A5A5A5AULL;
        size_t k;
        int n;

        for (k = 0; k < sizeof(cases) / sizeof(cases[0]); k++) {
            CHECK(parse_ok(cases[k].sig, &p) == WEFT_OK);
            for (n = 0; n < 20; n++) {
                memset(&ret, 0, sizeof(ret));
                CHECK(weft_stub_call(cases[k].fn, p, NULL, &ret, err,
                                     sizeof(err)) == WEFT_OK);
                CHECK(ret.kind == WEFT_ABI_VALUE_INT);
                CHECK(ret.u64 == cases[k].expected);
            }
            weft_sig_free(p);
        }
        CHECK(canary_a == 0xA5A5A5A5A5A5A5A5ULL);
        CHECK(canary_b == 0x5A5A5A5A5A5A5A5AULL);
    }

    /* float / double / long double */
    CHECK(parse_ok("fFff", &p) == WEFT_OK);
    args[0] = val_f32(1.5f);
    args[1] = val_f32(2.25f);
    memset(&ret, 0, sizeof(ret));
    CHECK(weft_stub_call((void *)f_add_f, p, args, &ret, err,
                         sizeof(err)) == WEFT_OK);
    CHECK(ret.kind == WEFT_ABI_VALUE_F32 &&
          ret.u64 == f32_bits(3.75f));
    weft_sig_free(p);

    CHECK(parse_ok("dFdd", &p) == WEFT_OK);
    args[0] = val_f64(1.25);
    args[1] = val_f64(2.5);
    memset(&ret, 0, sizeof(ret));
    CHECK(weft_stub_call((void *)f_add_d, p, args, &ret, err,
                         sizeof(err)) == WEFT_OK);
    CHECK(ret.kind == WEFT_ABI_VALUE_F64 &&
          ret.u64 == f64_bits(3.75));
    weft_sig_free(p);

    CHECK(parse_ok("DFDD", &p) == WEFT_OK);
    args[0] = val_ld(1.5L);
    args[1] = val_ld(2.25L);
    memset(&ret, 0, sizeof(ret));
    CHECK(weft_stub_call((void *)f_add_ld, p, args, &ret, err,
                         sizeof(err)) == WEFT_OK);
    CHECK(ret.kind == WEFT_ABI_VALUE_LONG_DOUBLE);
    CHECK(ld_from_x87_value(ret.bytes) == 3.75L);
    weft_sig_free(p);

    CHECK(parse_ok("DFv", &p) == WEFT_OK);
    memset(&ret, 0, sizeof(ret));
    CHECK(weft_stub_call((void *)f_prec_ld, p, NULL, &ret, err,
                         sizeof(err)) == WEFT_OK);
    CHECK(ret.kind == WEFT_ABI_VALUE_LONG_DOUBLE);
    CHECK(ld_from_x87_value(ret.bytes) == 1.0L + ldexpl(1.0L, -60));
    weft_sig_free(p);

    /* pointer args/returns and string */
    CHECK(parse_ok("pFp", &p) == WEFT_OK);
    args[0] = val_int((uint64_t)(uintptr_t)"hello");
    memset(&ret, 0, sizeof(ret));
    CHECK(weft_stub_call((void *)f_echo_ptr, p, args, &ret, err,
                         sizeof(err)) == WEFT_OK);
    CHECK(ret.kind == WEFT_ABI_VALUE_INT);
    CHECK((const void *)(uintptr_t)ret.u64 == (const void *)"hello");
    weft_sig_free(p);

    CHECK(parse_ok("LFp", &p) == WEFT_OK);
    args[0] = val_int((uint64_t)(uintptr_t)"weft-ffi");
    memset(&ret, 0, sizeof(ret));
    CHECK(weft_stub_call((void *)f_strlen_wrap, p, args, &ret, err,
                         sizeof(err)) == WEFT_OK);
    CHECK(ret.kind == WEFT_ABI_VALUE_INT && ret.u64 == 8);
    weft_sig_free(p);

    /* void return */
    {
        int touched = 0;
        CHECK(parse_ok("vFp", &p) == WEFT_OK);
        args[0] = val_int((uint64_t)(uintptr_t)&touched);
        memset(&ret, 0, sizeof(ret));
        CHECK(weft_stub_call((void *)f_touch_v, p, args, &ret, err,
                             sizeof(err)) == WEFT_OK);
        CHECK(ret.kind == WEFT_ABI_VALUE_VOID);
        CHECK(touched == 42);
        weft_sig_free(p);
    }

    /* Register overflow: 8 ints, 10 doubles, mixed 8 int + 10 double. */
    {
        int k;
        CHECK(parse_ok("iFiiiiiiii", &p) == WEFT_OK);
        for (k = 0; k < 8; k++)
            args[k] = val_int((uint64_t)(k + 1));
        memset(&ret, 0, sizeof(ret));
        CHECK(weft_stub_call((void *)f_sum8i, p, args, &ret, err,
                             sizeof(err)) == WEFT_OK);
        CHECK(ret.u64 == 36);
        weft_sig_free(p);

        CHECK(parse_ok("dFdddddddddd", &p) == WEFT_OK);
        for (k = 0; k < 10; k++)
            args[k] = val_f64((double)(k + 1));
        memset(&ret, 0, sizeof(ret));
        CHECK(weft_stub_call((void *)f_sum10d, p, args, &ret, err,
                             sizeof(err)) == WEFT_OK);
        CHECK(ret.u64 == f64_bits(55.0));
        weft_sig_free(p);

        CHECK(parse_ok("dFiiiiiiiidddddddddd", &p) == WEFT_OK);
        for (k = 0; k < 8; k++)
            args[k] = val_int((uint64_t)(k + 1));
        for (k = 0; k < 10; k++)
            args[8 + k] = val_f64((double)(k + 1));
        memset(&ret, 0, sizeof(ret));
        CHECK(weft_stub_call((void *)f_mixed_overflow, p, args, &ret, err,
                             sizeof(err)) == WEFT_OK);
        CHECK(ret.u64 == f64_bits(91.0));
        weft_sig_free(p);
    }
}

static void test_call_structs_unions(void)
{
    weft_sig_parsed *p = NULL;
    weft_abi_value args[4];
    weft_abi_value ret;
    char err[256];

    /* 8 bytes */
    {
        struct S8 s = { 10, 20 };
        struct S8 r;
        CHECK(parse_ok("H{ii}FH{ii}", &p) == WEFT_OK);
        args[0] = val_mem(&s, sizeof(s));
        memset(&ret, 0, sizeof(ret));
        CHECK(weft_stub_call((void *)f_s8, p, args, &ret, err,
                             sizeof(err)) == WEFT_OK);
        CHECK(ret.kind == WEFT_ABI_VALUE_MEMORY && ret.size == 8);
        memcpy(&r, ret.bytes, sizeof(r));
        CHECK(r.a == 11 && r.b == 22);
        weft_sig_free(p);
    }

    /* 12 bytes */
    {
        struct S12 s = { 1, 2, 3 };
        struct S12 r;
        CHECK(parse_ok("H{iii}FH{iii}", &p) == WEFT_OK);
        args[0] = val_mem(&s, sizeof(s));
        memset(&ret, 0, sizeof(ret));
        CHECK(weft_stub_call((void *)f_s12, p, args, &ret, err,
                             sizeof(err)) == WEFT_OK);
        CHECK(ret.kind == WEFT_ABI_VALUE_MEMORY && ret.size == 12);
        memset(&r, 0, sizeof(r));
        memcpy(&r, ret.bytes, 12);
        CHECK(r.a == 2 && r.b == 4 && r.c == 6);
        weft_sig_free(p);
    }

    /* 16 bytes SSE, mixed SSE+INTEGER, INTEGER+SSE */
    {
        struct S16 s = { 1.0, 2.0 };
        struct S16 r;
        CHECK(parse_ok("H{dd}FH{dd}", &p) == WEFT_OK);
        args[0] = val_mem(&s, sizeof(s));
        memset(&ret, 0, sizeof(ret));
        CHECK(weft_stub_call((void *)f_s16, p, args, &ret, err,
                             sizeof(err)) == WEFT_OK);
        memcpy(&r, ret.bytes, sizeof(r));
        CHECK(r.a == 2.5 && r.b == 4.5);
        weft_sig_free(p);

        struct S16DI sdi;
        struct S16DI rdi;
        memset(&sdi, 0, sizeof(sdi));
        sdi.d = 2.5;
        sdi.i = 10;
        CHECK(parse_ok("H{di}FH{di}", &p) == WEFT_OK);
        args[0] = val_mem(&sdi, sizeof(sdi));
        memset(&ret, 0, sizeof(ret));
        CHECK(weft_stub_call((void *)f_s16di, p, args, &ret, err,
                             sizeof(err)) == WEFT_OK);
        memset(&rdi, 0, sizeof(rdi));
        memcpy(&rdi, ret.bytes, sizeof(rdi));
        CHECK(rdi.d == 3.75 && rdi.i == 17);
        weft_sig_free(p);

        struct S16ID sid;
        struct S16ID rid;
        memset(&sid, 0, sizeof(sid));
        sid.i = 10;
        sid.d = 2.5;
        CHECK(parse_ok("H{id}FH{id}", &p) == WEFT_OK);
        args[0] = val_mem(&sid, sizeof(sid));
        memset(&ret, 0, sizeof(ret));
        CHECK(weft_stub_call((void *)f_s16id, p, args, &ret, err,
                             sizeof(err)) == WEFT_OK);
        memset(&rid, 0, sizeof(rid));
        memcpy(&rid, ret.bytes, sizeof(rid));
        CHECK(rid.i == 17 && rid.d == 3.75);
        weft_sig_free(p);
    }

    /* 24/32 bytes: caller buffer required for >16B return. */
    {
        struct S24 s = { 1, 2, 3 };
        struct S24 r;
        CHECK(parse_ok("H{lll}FH{lll}", &p) == WEFT_OK);
        args[0] = val_mem(&s, sizeof(s));
        memset(&ret, 0, sizeof(ret));
        err[0] = '\0';
        CHECK(weft_stub_call((void *)f_s24, p, args, &ret, err,
                             sizeof(err)) < 0);
        CHECK(err[0] != '\0');

        memset(&r, 0, sizeof(r));
        memset(&ret, 0, sizeof(ret));
        ret.ptr = &r;
        ret.size = sizeof(r);
        CHECK(weft_stub_call((void *)f_s24, p, args, &ret, err,
                             sizeof(err)) == WEFT_OK);
        CHECK(ret.kind == WEFT_ABI_VALUE_MEMORY && ret.size == 24);
        CHECK(ret.ptr == &r);
        CHECK(r.a == 2 && r.b == 4 && r.c == 6);
        weft_sig_free(p);

        struct S32 s32;
        struct S32 r32;
        int k;
        for (k = 0; k < 4; k++)
            s32.a[k] = (double)(k + 1);
        memset(&r32, 0, sizeof(r32));
        CHECK(parse_ok("H{d4}FH{d4}", &p) == WEFT_OK);
        args[0] = val_mem(&s32, sizeof(s32));
        memset(&ret, 0, sizeof(ret));
        ret.ptr = &r32;
        ret.size = sizeof(r32);
        CHECK(weft_stub_call((void *)f_s32, p, args, &ret, err,
                             sizeof(err)) == WEFT_OK);
        CHECK(ret.kind == WEFT_ABI_VALUE_MEMORY && ret.size == 32);
        CHECK(ret.ptr == &r32);
        for (k = 0; k < 4; k++)
            CHECK(r32.a[k] == (double)(2 * (k + 1)));
        weft_sig_free(p);
    }

    /* Nested struct and array-inside-struct expansion. */
    {
        struct SNested sn;
        struct SNested rn;
        sn.a = 1;
        sn.inner.b = 2;
        CHECK(parse_ok("H{iH{i}}FH{iH{i}}", &p) == WEFT_OK);
        args[0] = val_mem(&sn, sizeof(sn));
        memset(&ret, 0, sizeof(ret));
        CHECK(weft_stub_call((void *)f_snested, p, args, &ret, err,
                             sizeof(err)) == WEFT_OK);
        memcpy(&rn, ret.bytes, sizeof(rn));
        CHECK(rn.a == 11 && rn.inner.b == 22);
        weft_sig_free(p);

        struct SArr sa = { { 5, 6, 7 } };
        struct SArr ra;
        CHECK(parse_ok("H{i3}FH{i3}", &p) == WEFT_OK);
        args[0] = val_mem(&sa, sizeof(sa));
        memset(&ret, 0, sizeof(ret));
        CHECK(weft_stub_call((void *)f_sarr, p, args, &ret, err,
                             sizeof(err)) == WEFT_OK);
        CHECK(ret.size == 12);
        memset(&ra, 0, sizeof(ra));
        memcpy(&ra, ret.bytes, 12);
        CHECK(ra.a[0] == 6 && ra.a[1] == 8 && ra.a[2] == 10);
        weft_sig_free(p);
    }

    /* Unions: 4B and 8B integer-mapped; 16B explicitly unsupported. */
    {
        union U4 u4;
        union U4 r4;
        memset(&u4, 0, sizeof(u4));
        u4.i = 41;
        CHECK(parse_ok("U{if}FU{if}", &p) == WEFT_OK);
        args[0] = val_mem(&u4, sizeof(u4));
        memset(&ret, 0, sizeof(ret));
        CHECK(weft_stub_call((void *)f_u4, p, args, &ret, err,
                             sizeof(err)) == WEFT_OK);
        CHECK(ret.kind == WEFT_ABI_VALUE_MEMORY && ret.size == 4);
        memset(&r4, 0, sizeof(r4));
        memcpy(&r4, ret.bytes, 4);
        CHECK(r4.i == 42);
        weft_sig_free(p);

        union U8 u8;
        union U8 r8;
        memset(&u8, 0, sizeof(u8));
        u8.l = 100;
        CHECK(parse_ok("U{ld}FU{ld}", &p) == WEFT_OK);
        args[0] = val_mem(&u8, sizeof(u8));
        memset(&ret, 0, sizeof(ret));
        CHECK(weft_stub_call((void *)f_u8, p, args, &ret, err,
                             sizeof(err)) == WEFT_OK);
        CHECK(ret.kind == WEFT_ABI_VALUE_MEMORY && ret.size == 8);
        memset(&r8, 0, sizeof(r8));
        memcpy(&r8, ret.bytes, 8);
        CHECK(r8.l == 105);
        weft_sig_free(p);

        union U16 u16;
        memset(&u16, 0, sizeof(u16));
        CHECK(parse_ok("U{d2}FU{d2}", &p) == WEFT_OK);
        args[0] = val_mem(&u16, sizeof(u16));
        memset(&ret, 0, sizeof(ret));
        err[0] = '\0';
        CHECK(weft_stub_call((void *)f_u16, p, args, &ret, err,
                             sizeof(err)) == WEFT_ERR_UNSUPPORTED);
        CHECK(err[0] != '\0');
        weft_sig_free(p);
    }

    /* Argument/value errors. */
    {
        struct S8 s = { 1, 2 };
        CHECK(parse_ok("H{ii}FH{ii}", &p) == WEFT_OK);
        args[0] = val_int(5); /* wrong kind */
        memset(&ret, 0, sizeof(ret));
        err[0] = '\0';
        CHECK(weft_stub_call((void *)f_s8, p, args, &ret, err,
                             sizeof(err)) < 0);
        CHECK(err[0] != '\0');
        args[0] = val_mem(&s, 4); /* buffer too small */
        err[0] = '\0';
        CHECK(weft_stub_call((void *)f_s8, p, args, &ret, err,
                             sizeof(err)) < 0);
        CHECK(err[0] != '\0');
        args[0] = val_mem(&s, sizeof(s));
        CHECK(weft_stub_call(NULL, p, args, &ret, err, sizeof(err)) < 0);
        CHECK(weft_stub_call((void *)f_s8, NULL, args, &ret, err,
                             sizeof(err)) < 0);
        CHECK(weft_stub_call((void *)f_s8, p, NULL, &ret, err,
                             sizeof(err)) < 0);
        CHECK(weft_stub_call((void *)f_s8, p, args, NULL, err,
                             sizeof(err)) < 0);
        weft_sig_free(p);
    }

    /* CIF lifecycle and error checks. */
    {
        weft_stub_cif *cif = NULL;
        CHECK(parse_ok("iFii", &p) == WEFT_OK);
        err[0] = '\0';
        CHECK(weft_stub_cif_from_sig(p, &cif, err, sizeof(err)) == WEFT_OK);
        CHECK(cif != NULL);
        args[0] = val_int(9);
        args[1] = val_int(5);
        memset(&ret, 0, sizeof(ret));
        CHECK(weft_stub_cif_call(cif, (void *)f_add_i, args, &ret, err,
                                 sizeof(err)) == WEFT_OK);
        CHECK(ret.kind == WEFT_ABI_VALUE_INT && ret.u64 == 14);
        CHECK(weft_stub_cif_call(cif, NULL, args, &ret, err,
                                 sizeof(err)) < 0);
        CHECK(weft_stub_cif_call(NULL, (void *)f_add_i, args, &ret, err,
                                 sizeof(err)) < 0);
        CHECK(weft_stub_cif_call(cif, (void *)f_add_i, NULL, &ret, err,
                                 sizeof(err)) < 0);
        CHECK(weft_stub_cif_call(cif, (void *)f_add_i, args, NULL, err,
                                 sizeof(err)) < 0);
        weft_stub_cif_destroy(cif);
        weft_sig_free(p);
        weft_stub_cif_destroy(NULL);
    }
}

static void test_call_varargs(void)
{
    weft_sig_parsed *p = NULL;
    weft_abi_value args[16];
    weft_abi_value ret;
    weft_sig_type arg_types[12];
    char err[256];
    int k;

    /* Variadic signature via parsed sig is rejected for dynamic runtime types. */
    CHECK(parse_ok("iFiiV", &p) == WEFT_OK);
    {
        weft_stub_cif *cif = NULL;
        err[0] = '\0';
        CHECK(weft_stub_cif_from_sig(p, &cif, err, sizeof(err)) ==
              WEFT_ERR_UNSUPPORTED);
        CHECK(cif == NULL && err[0] != '\0');
    }
    weft_sig_free(p);

    /* Static complete variadic CIF: fixed int n + 3 int varargs. */
    memset(arg_types, 0, sizeof(arg_types));
    for (k = 0; k < 4; k++) {
        arg_types[k].kind = WEFT_SIG_I32;
        arg_types[k].array_count = 1;
    }
    {
        weft_sig_type ret_type;
        memset(&ret_type, 0, sizeof(ret_type));
        ret_type.kind = WEFT_SIG_I32;
        ret_type.array_count = 1;
        args[0] = val_int(3);
        args[1] = val_int(10);
        args[2] = val_int(20);
        args[3] = val_int(30);
        memset(&ret, 0, sizeof(ret));
        err[0] = '\0';
        CHECK(weft_stub_call_var((void *)f_var_sum, &ret_type, arg_types,
                                 4, 1, args, &ret, err, sizeof(err)) ==
              WEFT_OK);
        CHECK(ret.kind == WEFT_ABI_VALUE_INT && ret.u64 == 60);
    }

    /* Mixed double varargs. */
    memset(arg_types, 0, sizeof(arg_types));
    arg_types[0].kind = WEFT_SIG_I32;
    arg_types[0].array_count = 1;
    for (k = 1; k < 4; k++) {
        arg_types[k].kind = WEFT_SIG_F64;
        arg_types[k].array_count = 1;
    }
    {
        weft_sig_type ret_type;
        memset(&ret_type, 0, sizeof(ret_type));
        ret_type.kind = WEFT_SIG_F64;
        ret_type.array_count = 1;
        args[0] = val_int(3);
        args[1] = val_f64(0.5);
        args[2] = val_f64(0.25);
        args[3] = val_f64(0.75);
        memset(&ret, 0, sizeof(ret));
        CHECK(weft_stub_call_var((void *)f_var_dsum, &ret_type, arg_types,
                                 4, 1, args, &ret, err, sizeof(err)) ==
              WEFT_OK);
        CHECK(ret.kind == WEFT_ABI_VALUE_F64 &&
              ret.u64 == f64_bits(1.5));
    }

    /* 9 varargs overflow the integer registers. */
    memset(arg_types, 0, sizeof(arg_types));
    for (k = 0; k < 10; k++) {
        arg_types[k].kind = WEFT_SIG_I32;
        arg_types[k].array_count = 1;
    }
    {
        weft_sig_type ret_type;
        memset(&ret_type, 0, sizeof(ret_type));
        ret_type.kind = WEFT_SIG_I32;
        ret_type.array_count = 1;
        args[0] = val_int(9);
        for (k = 0; k < 9; k++)
            args[1 + k] = val_int((uint64_t)(k + 1));
        memset(&ret, 0, sizeof(ret));
        CHECK(weft_stub_call_var((void *)f_var_sum, &ret_type, arg_types,
                                 10, 1, args, &ret, err, sizeof(err)) ==
              WEFT_OK);
        CHECK(ret.kind == WEFT_ABI_VALUE_INT && ret.u64 == 45);
    }
}

/* ---- closures ---- */

typedef struct {
    int bias;
} add_ctx;

static int cb_add(void *ud, const weft_abi_value *args, size_t nargs,
                  weft_abi_value *ret, char *errbuf, size_t errlen)
{
    add_ctx *c = (add_ctx *)ud;
    (void)errbuf;
    (void)errlen;
    if (nargs != 2)
        return WEFT_ERR_INVALID;
    ret->kind = WEFT_ABI_VALUE_INT;
    ret->u64 = (uint64_t)(int64_t)((int32_t)args[0].u64 +
                                   (int32_t)args[1].u64 + c->bias);
    return WEFT_OK;
}

static int cb_add_d(void *ud, const weft_abi_value *args, size_t nargs,
                    weft_abi_value *ret, char *errbuf, size_t errlen)
{
    (void)ud;
    (void)errbuf;
    (void)errlen;
    if (nargs != 2)
        return WEFT_ERR_INVALID;
    {
        double a, b, r;
        uint64_t ua = args[0].u64, ub = args[1].u64;
        memcpy(&a, &ua, 8);
        memcpy(&b, &ub, 8);
        r = a + b;
        memcpy(&ret->u64, &r, 8);
        ret->kind = WEFT_ABI_VALUE_F64;
    }
    return WEFT_OK;
}

static int cb_ptr(void *ud, const weft_abi_value *args, size_t nargs,
                  weft_abi_value *ret, char *errbuf, size_t errlen)
{
    (void)ud;
    (void)errbuf;
    (void)errlen;
    if (nargs != 1)
        return WEFT_ERR_INVALID;
    ret->kind = WEFT_ABI_VALUE_INT;
    ret->u64 = args[0].u64 + 4;
    return WEFT_OK;
}

static int cb_const_i8(void *ud, const weft_abi_value *args, size_t nargs,
                       weft_abi_value *ret, char *errbuf, size_t errlen)
{
    (void)ud;
    (void)args;
    (void)errbuf;
    (void)errlen;
    if (nargs != 0)
        return WEFT_ERR_INVALID;
    ret->kind = WEFT_ABI_VALUE_INT;
    ret->u64 = (uint64_t)(int64_t)-5;
    return WEFT_OK;
}

static int cb_const_u8(void *ud, const weft_abi_value *args, size_t nargs,
                       weft_abi_value *ret, char *errbuf, size_t errlen)
{
    (void)ud;
    (void)args;
    (void)errbuf;
    (void)errlen;
    if (nargs != 0)
        return WEFT_ERR_INVALID;
    ret->kind = WEFT_ABI_VALUE_INT;
    ret->u64 = 0xAB;
    return WEFT_OK;
}

static int cb_s8(void *ud, const weft_abi_value *args, size_t nargs,
                 weft_abi_value *ret, char *errbuf, size_t errlen)
{
    struct S8 s;
    (void)ud;
    (void)errbuf;
    (void)errlen;
    if (nargs != 1 || args[0].size != sizeof(s) || args[0].ptr == NULL)
        return WEFT_ERR_INVALID;
    memcpy(&s, args[0].ptr, sizeof(s));
    s.a += 1;
    s.b += 2;
    memset(ret, 0, sizeof(*ret));
    ret->kind = WEFT_ABI_VALUE_MEMORY;
    ret->size = sizeof(s);
    memcpy(ret->bytes, &s, sizeof(s));
    return WEFT_OK;
}

typedef struct {
    struct S24 value;
} s24_ctx;

static int cb_s24(void *ud, const weft_abi_value *args, size_t nargs,
                  weft_abi_value *ret, char *errbuf, size_t errlen)
{
    s24_ctx *c = (s24_ctx *)ud;
    struct S24 s;
    (void)errbuf;
    (void)errlen;
    if (nargs != 1 || args[0].size != sizeof(s) || args[0].ptr == NULL)
        return WEFT_ERR_INVALID;
    memcpy(&s, args[0].ptr, sizeof(s));
    s.a += 1;
    s.b += 2;
    s.c += 3;
    c->value = s;
    memset(ret, 0, sizeof(*ret));
    ret->kind = WEFT_ABI_VALUE_MEMORY;
    ret->size = sizeof(c->value);
    ret->ptr = &c->value;
    return WEFT_OK;
}

static int cb_sum_many(void *ud, const weft_abi_value *args, size_t nargs,
                       weft_abi_value *ret, char *errbuf, size_t errlen)
{
    size_t i;
    int64_t sum = 0;
    (void)ud;
    (void)errbuf;
    (void)errlen;
    for (i = 0; i < nargs; i++)
        sum += (int64_t)(int32_t)args[i].u64;
    ret->kind = WEFT_ABI_VALUE_INT;
    ret->u64 = (uint64_t)sum;
    return WEFT_OK;
}

static int cb_sum_many_d(void *ud, const weft_abi_value *args, size_t nargs,
                         weft_abi_value *ret, char *errbuf, size_t errlen)
{
    size_t i;
    double sum = 0.0;
    (void)ud;
    (void)errbuf;
    (void)errlen;
    for (i = 0; i < nargs; i++) {
        double d;
        uint64_t u = args[i].u64;
        memcpy(&d, &u, 8);
        sum += d;
    }
    ret->kind = WEFT_ABI_VALUE_F64;
    memcpy(&ret->u64, &sum, 8);
    return WEFT_OK;
}

static int cb_var_sum(void *ud, const weft_abi_value *args, size_t nargs,
                      weft_abi_value *ret, char *errbuf, size_t errlen)
{
    size_t i;
    int sum = 0;
    (void)ud;
    (void)errbuf;
    (void)errlen;
    if (nargs < 1)
        return WEFT_ERR_INVALID;
    for (i = 1; i < nargs; i++)
        sum += (int32_t)args[i].u64;
    ret->kind = WEFT_ABI_VALUE_INT;
    ret->u64 = (uint64_t)sum;
    return WEFT_OK;
}

/* ---- task 4.11: CIF cache regression tests ---- */

typedef ffi_status (*real_ffi_prep_cif_fn)(ffi_cif *, ffi_abi, unsigned int,
                                           ffi_type *, ffi_type **);
static pthread_once_t g_real_ffi_prep_once = PTHREAD_ONCE_INIT;
static real_ffi_prep_cif_fn g_real_ffi_prep_cif;
static _Atomic int g_prep_barrier_on;
static pthread_barrier_t g_prep_barrier;
static pthread_mutex_t g_prep_gate_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_prep_gate_cv = PTHREAD_COND_INITIALIZER;
static int g_prep_gate_block_on;
static int g_prep_gate_entered;
static int g_prep_gate_release;

static void resolve_real_ffi_prep_cif(void)
{
    g_real_ffi_prep_cif =
        (real_ffi_prep_cif_fn)dlsym(RTLD_NEXT, "ffi_prep_cif");
}

ffi_status ffi_prep_cif(ffi_cif *cif, ffi_abi abi, unsigned int nargs,
                        ffi_type *rtype, ffi_type **atypes)
{
    pthread_once(&g_real_ffi_prep_once, resolve_real_ffi_prep_cif);
    if (atomic_load_explicit(&g_prep_barrier_on, memory_order_acquire))
        pthread_barrier_wait(&g_prep_barrier);
    pthread_mutex_lock(&g_prep_gate_mu);
    if (g_prep_gate_block_on) {
        g_prep_gate_entered = 1;
        pthread_cond_broadcast(&g_prep_gate_cv);
        while (!g_prep_gate_release)
            pthread_cond_wait(&g_prep_gate_cv, &g_prep_gate_mu);
        g_prep_gate_release = 0;
        g_prep_gate_block_on = 0;
    }
    pthread_mutex_unlock(&g_prep_gate_mu);
    if (g_real_ffi_prep_cif == NULL)
        return FFI_BAD_ABI;
    return g_real_ffi_prep_cif(cif, abi, nargs, rtype, atypes);
}

static int cache_fetch_i_args(int nargs, weft_stub_cif **out)
{
    char sig[300];
    char err[128];
    weft_sig_parsed *p = NULL;
    int rc;
    int i;

    if (nargs < 1 || nargs > 200)
        return WEFT_ERR_INVALID;
    sig[0] = 'i';
    sig[1] = 'F';
    for (i = 0; i < nargs; i++)
        sig[2 + i] = 'i';
    sig[2 + nargs] = '\0';
    err[0] = '\0';
    *out = NULL;
    rc = weft_sig_parse(sig, &p, err, sizeof(err));
    if (rc != WEFT_OK)
        return rc;
    rc = weft_stub_cif_from_sig_cached(p, out, err, sizeof(err));
    weft_sig_free(p);
    return rc;
}

static void test_cif_cache_lru_and_oversize(void)
{
    weft_sig_parsed *big = NULL;
    weft_stub_cif *c1 = NULL;
    weft_stub_cif *c2 = NULL;
    weft_stub_cif_cache_stats base;
    weft_stub_cif_cache_stats st;
    char err[256];
    char *sig;
    size_t off;
    int i;

    weft_stub_cif_cache_clear();
    weft_stub_cif_cache_stats_reset();
    weft_stub_cif_cache_stats_get(&base);

    /* Insert 64 distinct keys, touch key 1, then key 65 must evict key 2. */
    for (i = 1; i <= 64; i++) {
        c1 = NULL;
        CHECK(cache_fetch_i_args(i, &c1) == WEFT_OK);
        CHECK(c1 != NULL);
        weft_stub_cif_destroy(c1);
    }
    weft_stub_cif_cache_stats_get(&st);
    CHECK(st.entries == 64);
    CHECK(st.misses == 64);
    CHECK(st.published == 64);
    CHECK(st.evictions == 0);

    c1 = NULL;
    CHECK(cache_fetch_i_args(1, &c1) == WEFT_OK);
    weft_stub_cif_destroy(c1);
    c1 = NULL;
    CHECK(cache_fetch_i_args(65, &c1) == WEFT_OK);
    weft_stub_cif_destroy(c1);
    weft_stub_cif_cache_stats_get(&st);
    CHECK(st.entries == 64);
    CHECK(st.hits == 1);
    CHECK(st.published == 65);
    CHECK(st.evictions == 1);

    c1 = NULL;
    CHECK(cache_fetch_i_args(1, &c1) == WEFT_OK);
    CHECK(c1 != NULL);
    weft_stub_cif_destroy(c1);
    weft_stub_cif_cache_stats_get(&st);
    CHECK(st.hits == 2);
    CHECK(st.evictions == 1);

    c1 = NULL;
    CHECK(cache_fetch_i_args(2, &c1) == WEFT_OK);
    CHECK(c1 != NULL);
    weft_stub_cif_destroy(c1);
    weft_stub_cif_cache_stats_get(&st);
    CHECK(st.misses == 66);
    CHECK(st.evictions == 2);

    weft_stub_cif_cache_clear();
    weft_stub_cif_cache_stats_get(&st);
    CHECK(st.entries == 0);
    CHECK(st.live_cifs == base.live_cifs);

    /* A legal struct type whose content key exceeds 16 KiB bypasses the cache
     * without publishing entries or leaking CIF/type-tree objects. */
    sig = (char *)malloc(4096);
    CHECK(sig != NULL);
    if (sig != NULL) {
        memcpy(sig, "iFH{", 4);
        off = 4;
        for (i = 0; i < 256; i++) {
            memcpy(sig + off, "H{iii}", 6);
            off += 6;
        }
        sig[off++] = '}';
        sig[off] = '\0';
        CHECK(parse_ok(sig, &big) == WEFT_OK);
        free(sig);
    }
    if (big == NULL) {
        weft_stub_cif_cache_clear();
        return;
    }
    weft_stub_cif_cache_clear();
    weft_stub_cif_cache_stats_reset();
    weft_stub_cif_cache_stats_get(&base);

    c1 = NULL;
    c2 = NULL;
    err[0] = '\0';
    CHECK(weft_stub_cif_from_sig_cached(big, &c1, err, sizeof(err)) ==
          WEFT_OK);
    CHECK(c1 != NULL);
    weft_stub_cif_cache_stats_get(&st);
    CHECK(st.bypasses == 1);
    CHECK(st.published == 0);
    CHECK(st.misses == 0);
    CHECK(st.hits == 0);
    CHECK(st.entries == 0);
    CHECK(st.live_cifs == base.live_cifs + 1);

    err[0] = '\0';
    CHECK(weft_stub_cif_from_sig_cached(big, &c2, err, sizeof(err)) ==
          WEFT_OK);
    CHECK(c2 != NULL && c2 != c1);
    weft_stub_cif_cache_stats_get(&st);
    CHECK(st.bypasses == 2);
    CHECK(st.published == 0);
    CHECK(st.entries == 0);
    CHECK(st.live_cifs == base.live_cifs + 2);

    weft_stub_cif_destroy(c1);
    weft_stub_cif_destroy(c2);
    weft_stub_cif_cache_stats_get(&st);
    CHECK(st.live_cifs == base.live_cifs);
    weft_sig_free(big);
}

typedef struct cif_mt_arg {
    pthread_barrier_t *start;
    const weft_sig_parsed *sig;
    weft_stub_cif *cif;
    int rc;
    char err[128];
} cif_mt_arg;

static void *cif_mt_worker(void *opaque)
{
    cif_mt_arg *a = (cif_mt_arg *)opaque;

    a->err[0] = '\0';
    if (a->start != NULL)
        pthread_barrier_wait(a->start);
    a->rc = weft_stub_cif_from_sig_cached(a->sig, &a->cif, a->err,
                                          sizeof(a->err));
    return NULL;
}

typedef struct cif_pin_arg {
    pthread_barrier_t *start;
    const weft_sig_parsed *sig;
    int iterations;
    int ok;
} cif_pin_arg;

static void *cif_pin_worker(void *opaque)
{
    cif_pin_arg *a = (cif_pin_arg *)opaque;
    int i;

    a->ok = 1;
    pthread_barrier_wait(a->start);
    for (i = 0; i < a->iterations; i++) {
        weft_stub_cif *cif = NULL;
        weft_abi_value args[2];
        weft_abi_value ret;
        char err[128];
        err[0] = '\0';
        if (weft_stub_cif_from_sig_cached(a->sig, &cif, err, sizeof(err)) !=
            WEFT_OK) {
            a->ok = 0;
            break;
        }
        args[0] = val_int((uint64_t)(i + 1));
        args[1] = val_int(2);
        memset(&ret, 0, sizeof(ret));
        if (weft_stub_cif_call(cif, (void *)f_add_i, args, &ret, err,
                               sizeof(err)) != WEFT_OK ||
            ret.kind != WEFT_ABI_VALUE_INT ||
            ret.u64 != (uint64_t)(i + 3)) {
            a->ok = 0;
            weft_stub_cif_destroy(cif);
            break;
        }
        weft_stub_cif_destroy(cif);
    }
    return NULL;
}

static void *cif_clear_worker(void *opaque)
{
    cif_pin_arg *a = (cif_pin_arg *)opaque;
    int i;

    a->ok = 1;
    pthread_barrier_wait(a->start);
    for (i = 0; i < a->iterations; i++)
        weft_stub_cif_cache_clear();
    return NULL;
}

static void test_cif_cache_concurrency_and_clear(void)
{
    weft_sig_parsed *p = NULL;
    weft_stub_cif *c1 = NULL;
    weft_stub_cif *c2 = NULL;
    weft_stub_cif_cache_stats base;
    weft_stub_cif_cache_stats st;
    pthread_barrier_t start_bar;
    pthread_t th[2];
    cif_mt_arg mt[2];
    pthread_t one;
    cif_mt_arg blocked;
    cif_pin_arg pins[4];
    cif_pin_arg clearer;
    pthread_t pin_th[4];
    pthread_t clear_th;
    int i;

    weft_stub_cif_cache_clear();
    weft_stub_cif_cache_stats_reset();
    weft_stub_cif_cache_stats_get(&base);
    CHECK(parse_ok("iFii", &p) == WEFT_OK);

    /* Two concurrent misses on the same key both build, but only one closure
     * publishes; the loser releases its CIF and both callers share the winner. */
    pthread_barrier_init(&start_bar, NULL, 2);
    pthread_barrier_init(&g_prep_barrier, NULL, 2);
    atomic_store_explicit(&g_prep_barrier_on, 1, memory_order_release);
    memset(mt, 0, sizeof(mt));
    for (i = 0; i < 2; i++) {
        mt[i].start = &start_bar;
        mt[i].sig = p;
        mt[i].rc = WEFT_ERR_NOMEM;
        CHECK(pthread_create(&th[i], NULL, cif_mt_worker, &mt[i]) == 0);
    }
    for (i = 0; i < 2; i++)
        pthread_join(th[i], NULL);
    atomic_store_explicit(&g_prep_barrier_on, 0, memory_order_release);
    pthread_barrier_destroy(&g_prep_barrier);
    pthread_barrier_destroy(&start_bar);
    CHECK(mt[0].rc == WEFT_OK && mt[1].rc == WEFT_OK);
    CHECK(mt[0].cif != NULL && mt[0].cif == mt[1].cif);
    weft_stub_cif_cache_stats_get(&st);
    CHECK(st.misses == 2);
    CHECK(st.builds == 2);
    CHECK(st.published == 1);
    CHECK(st.losers == 1);
    CHECK(st.entries == 1);
    CHECK(st.live_cifs == base.live_cifs + 1);
    weft_stub_cif_destroy(mt[0].cif);
    weft_stub_cif_destroy(mt[1].cif);
    weft_stub_cif_cache_stats_get(&st);
    CHECK(st.live_cifs == base.live_cifs + 1);
    weft_stub_cif_cache_clear();
    weft_stub_cif_cache_stats_get(&st);
    CHECK(st.entries == 0);
    CHECK(st.live_cifs == base.live_cifs);

    /* clear() during an out-of-lock build invalidates publication; the built
     * CIF is still valid for the caller pin and is freed when released. */
    weft_stub_cif_cache_stats_reset();
    weft_stub_cif_cache_stats_get(&base);
    pthread_mutex_lock(&g_prep_gate_mu);
    g_prep_gate_block_on = 1;
    g_prep_gate_entered = 0;
    g_prep_gate_release = 0;
    pthread_mutex_unlock(&g_prep_gate_mu);
    memset(&blocked, 0, sizeof(blocked));
    blocked.sig = p;
    blocked.rc = WEFT_ERR_NOMEM;
    CHECK(pthread_create(&one, NULL, cif_mt_worker, &blocked) == 0);
    pthread_mutex_lock(&g_prep_gate_mu);
    while (!g_prep_gate_entered)
        pthread_cond_wait(&g_prep_gate_cv, &g_prep_gate_mu);
    pthread_mutex_unlock(&g_prep_gate_mu);
    weft_stub_cif_cache_clear();
    pthread_mutex_lock(&g_prep_gate_mu);
    g_prep_gate_release = 1;
    pthread_cond_broadcast(&g_prep_gate_cv);
    pthread_mutex_unlock(&g_prep_gate_mu);
    pthread_join(one, NULL);
    CHECK(blocked.rc == WEFT_OK && blocked.cif != NULL);
    weft_stub_cif_cache_stats_get(&st);
    CHECK(st.misses == 1);
    CHECK(st.builds == 1);
    CHECK(st.published == 0);
    CHECK(st.entries == 0);
    CHECK(st.clears == 1);
    CHECK(st.live_cifs == base.live_cifs + 1);
    weft_stub_cif_destroy(blocked.cif);
    weft_stub_cif_cache_stats_get(&st);
    CHECK(st.live_cifs == base.live_cifs);

    /* Concurrent callers pin/call CIFs while another thread repeatedly clears
     * the cache; refcount/generation handling must not crash or leak. */
    weft_stub_cif_cache_stats_reset();
    weft_stub_cif_cache_stats_get(&base);
    pthread_barrier_init(&start_bar, NULL, 5);
    memset(pins, 0, sizeof(pins));
    for (i = 0; i < 4; i++) {
        pins[i].start = &start_bar;
        pins[i].sig = p;
        pins[i].iterations = 150;
        CHECK(pthread_create(&pin_th[i], NULL, cif_pin_worker, &pins[i]) ==
              0);
    }
    clearer.start = &start_bar;
    clearer.iterations = 150;
    clearer.ok = 0;
    CHECK(pthread_create(&clear_th, NULL, cif_clear_worker, &clearer) == 0);
    for (i = 0; i < 4; i++)
        pthread_join(pin_th[i], NULL);
    pthread_join(clear_th, NULL);
    pthread_barrier_destroy(&start_bar);
    for (i = 0; i < 4; i++)
        CHECK(pins[i].ok == 1);
    weft_stub_cif_cache_clear();
    weft_stub_cif_cache_stats_get(&st);
    CHECK(st.entries == 0);
    CHECK(st.live_cifs == base.live_cifs);
    CHECK(st.clears >= 150);

    c1 = NULL;
    (void)c2;
    CHECK(cache_fetch_i_args(3, &c1) == WEFT_OK);
    CHECK(c1 != NULL);
    weft_stub_cif_destroy(c1);
    weft_stub_cif_cache_clear();
    weft_sig_free(p);
}

static void test_cif_cache_after_fork_and_leak(void)
{
    weft_sig_parsed *p = NULL;
    weft_stub_cif *cif = NULL;
    weft_stub_cif_cache_stats before;
    weft_stub_cif_cache_stats after;
    struct mallinfo2 m0;
    struct mallinfo2 m1;
    char sig[256];
    size_t off;
    int i;

    /* after_fork drops cached entries and resets the lock/generation. */
    weft_stub_cif_cache_clear();
    weft_stub_cif_cache_stats_get(&before);
    CHECK(parse_ok("iFii", &p) == WEFT_OK);
    cif = NULL;
    {
        char err[128];
        err[0] = '\0';
        CHECK(weft_stub_cif_from_sig_cached(p, &cif, err, sizeof(err)) ==
              WEFT_OK);
    }
    CHECK(cif != NULL);
    weft_stub_cif_destroy(cif);
    weft_stub_cif_cache_stats_get(&before);
    CHECK(before.entries == 1);
    weft_stub_cif_cache_after_fork();
    weft_stub_cif_cache_stats_get(&after);
    CHECK(after.entries == 0);
    CHECK(after.after_forks == before.after_forks + 1);
    CHECK(after.live_cifs == before.live_cifs - 1);
    cif = NULL;
    {
        char err[128];
        err[0] = '\0';
        CHECK(weft_stub_cif_from_sig_cached(p, &cif, err, sizeof(err)) ==
              WEFT_OK);
    }
    CHECK(cif != NULL);
    weft_stub_cif_destroy(cif);
    weft_sig_free(p);

    /* Repeated build/destroy of a nontrivial nested type tree under cache
     * clears must release all CIF/type-tree allocations. */
    memcpy(sig, "iFH{", 4);
    off = 4;
    for (i = 0; i < 16; i++) {
        memcpy(sig + off, "H{iii}", 6);
        off += 6;
    }
    sig[off++] = '}';
    sig[off] = '\0';
    p = NULL;
    CHECK(parse_ok(sig, &p) == WEFT_OK);
    if (p != NULL) {
        weft_stub_cif_cache_clear();
        weft_stub_cif_cache_stats_get(&before);
        malloc_trim(0);
        m0 = mallinfo2();
        for (i = 0; i < 512; i++) {
            char err[128];
            weft_stub_cif *c = NULL;
            err[0] = '\0';
            if (weft_stub_cif_from_sig_cached(p, &c, err, sizeof(err)) !=
                WEFT_OK) {
                CHECK(0);
                break;
            }
            weft_stub_cif_destroy(c);
            weft_stub_cif_cache_clear();
        }
        malloc_trim(0);
        m1 = mallinfo2();
        weft_stub_cif_cache_stats_get(&after);
        CHECK(after.entries == 0);
        CHECK(after.live_cifs == before.live_cifs);
        CHECK(m1.uordblks <= m0.uordblks + 64u * 1024u);
        weft_sig_free(p);
    }
}

static void test_cif_cache_lifecycle(void)
{
    weft_sig_parsed *p = NULL;
    weft_stub_cif *c1 = NULL;
    weft_stub_cif *c2 = NULL;
    struct S8 s = { 10, 20 };
    struct S8 r;
    weft_abi_value args[1];
    weft_abi_value ret;
    char err[256];

    /* Cached CIF deep-copies its type tree: freeing the source AST after
     * cache insertion must not affect subsequent calls. */
    CHECK(parse_ok("H{ii}FH{ii}", &p) == WEFT_OK);
    err[0] = '\0';
    CHECK(weft_stub_cif_from_sig_cached(p, &c1, err, sizeof(err)) ==
          WEFT_OK);
    weft_sig_free(p);
    p = NULL;
    args[0] = val_mem(&s, sizeof(s));
    memset(&ret, 0, sizeof(ret));
    CHECK(weft_stub_cif_call(c1, (void *)f_s8, args, &ret, err,
                             sizeof(err)) == WEFT_OK);
    CHECK(ret.kind == WEFT_ABI_VALUE_MEMORY && ret.size == 8);
    memset(&r, 0, sizeof(r));
    memcpy(&r, ret.bytes, sizeof(r));
    CHECK(r.a == 11 && r.b == 22);

    /* Same content fingerprint returns the shared cached CIF; releasing one
     * caller pin (destroy) must keep it valid for the other in-flight/pinned
     * user, then explicit destroy releases the caller refs. */
    CHECK(parse_ok("H{ii}FH{ii}", &p) == WEFT_OK);
    CHECK(weft_stub_cif_from_sig_cached(p, &c2, err, sizeof(err)) ==
          WEFT_OK);
    CHECK(c2 == c1);
    weft_sig_free(p);
    p = NULL;
    weft_stub_cif_destroy(c1);
    memset(&ret, 0, sizeof(ret));
    CHECK(weft_stub_cif_call(c2, (void *)f_s8, args, &ret, err,
                             sizeof(err)) == WEFT_OK);
    weft_stub_cif_destroy(c2);
    weft_stub_cif_cache_clear();

    /* Cache remains usable after clear (rebuild). */
    CHECK(parse_ok("H{ii}FH{ii}", &p) == WEFT_OK);
    c1 = NULL;
    err[0] = '\0';
    CHECK(weft_stub_cif_from_sig_cached(p, &c1, err, sizeof(err)) ==
          WEFT_OK);
    weft_sig_free(p);
    memset(&ret, 0, sizeof(ret));
    CHECK(weft_stub_cif_call(c1, (void *)f_s8, args, &ret, err,
                             sizeof(err)) == WEFT_OK);
    weft_stub_cif_destroy(c1);
    weft_stub_cif_cache_clear();
}

static void test_closures(void)
{
    weft_sig_parsed *p = NULL;
    weft_abi_value args[16];
    weft_abi_value ret;
    weft_stub_closure *cl = NULL;
    void *entry;
    char err[256];
    int k;

#if !defined(FFI_CLOSURES) || !FFI_CLOSURES
    SKIP("libffi built without closure support (FFI_CLOSURES=0)");
    return;
#else
    /* Scalar int closure: direct typed function pointer + closure_call. */
    {
        add_ctx ctx = { 5 };
        CHECK(parse_ok("iFii", &p) == WEFT_OK);
        cl = NULL;
        err[0] = '\0';
        CHECK(weft_stub_closure_create(p, cb_add, &ctx, &cl, err,
                                       sizeof(err)) == WEFT_OK);
        CHECK(cl != NULL);
        entry = weft_stub_closure_entry(cl);
        CHECK(entry != NULL);
        {
            int (*fn)(int, int) = (int (*)(int, int))entry;
            CHECK(fn(3, 4) == 12);
            CHECK(fn(-10, 2) == -3);
        }
        args[0] = val_int(20);
        args[1] = val_int(30);
        memset(&ret, 0, sizeof(ret));
        CHECK(weft_stub_closure_call(cl, args, &ret, err, sizeof(err)) ==
              WEFT_OK);
        CHECK(ret.kind == WEFT_ABI_VALUE_INT && ret.u64 == 55);
        weft_stub_closure_destroy(cl);
        weft_sig_free(p);
    }

    /* Double return closure. */
    {
        CHECK(parse_ok("dFdd", &p) == WEFT_OK);
        cl = NULL;
        CHECK(weft_stub_closure_create(p, cb_add_d, NULL, &cl, err,
                                       sizeof(err)) == WEFT_OK);
        entry = weft_stub_closure_entry(cl);
        {
            double (*fn)(double, double) =
                (double (*)(double, double))entry;
            CHECK(fn(1.5, 2.25) == 3.75);
        }
        args[0] = val_f64(4.0);
        args[1] = val_f64(5.5);
        memset(&ret, 0, sizeof(ret));
        CHECK(weft_stub_closure_call(cl, args, &ret, err, sizeof(err)) ==
              WEFT_OK);
        CHECK(ret.kind == WEFT_ABI_VALUE_F64 && ret.u64 == f64_bits(9.5));
        weft_stub_closure_destroy(cl);
        weft_sig_free(p);
    }

    /* Pointer arg/return closure. */
    {
        uintptr_t base = 0x1000;
        CHECK(parse_ok("pFp", &p) == WEFT_OK);
        cl = NULL;
        CHECK(weft_stub_closure_create(p, cb_ptr, NULL, &cl, err,
                                       sizeof(err)) == WEFT_OK);
        entry = weft_stub_closure_entry(cl);
        {
            void *(*fn)(void *) = (void *(*)(void *))entry;
            CHECK(fn((void *)base) == (void *)(base + 4));
        }
        args[0] = val_int(base);
        memset(&ret, 0, sizeof(ret));
        CHECK(weft_stub_closure_call(cl, args, &ret, err, sizeof(err)) ==
              WEFT_OK);
        CHECK(ret.kind == WEFT_ABI_VALUE_INT && ret.u64 == base + 4);
        weft_stub_closure_destroy(cl);
        weft_sig_free(p);
    }

    /* Small integer returns (ffi_arg-sized return storage in closure). */
    {
        CHECK(parse_ok("bFv", &p) == WEFT_OK);
        cl = NULL;
        CHECK(weft_stub_closure_create(p, cb_const_i8, NULL, &cl, err,
                                       sizeof(err)) == WEFT_OK);
        entry = weft_stub_closure_entry(cl);
        {
            int8_t (*fn)(void) = (int8_t (*)(void))entry;
            CHECK(fn() == -5);
        }
        memset(&ret, 0, sizeof(ret));
        CHECK(weft_stub_closure_call(cl, NULL, &ret, err, sizeof(err)) ==
              WEFT_OK);
        CHECK(ret.kind == WEFT_ABI_VALUE_INT &&
              ret.u64 == (uint64_t)(int64_t)-5);
        weft_stub_closure_destroy(cl);
        weft_sig_free(p);

        CHECK(parse_ok("BFv", &p) == WEFT_OK);
        cl = NULL;
        CHECK(weft_stub_closure_create(p, cb_const_u8, NULL, &cl, err,
                                       sizeof(err)) == WEFT_OK);
        entry = weft_stub_closure_entry(cl);
        {
            uint8_t (*fn)(void) = (uint8_t (*)(void))entry;
            CHECK(fn() == 0xAB);
        }
        weft_stub_closure_destroy(cl);
        weft_sig_free(p);
    }

    /* Struct return closure (8B) and struct arg+return (24B sret). */
    {
        CHECK(parse_ok("H{ii}FH{ii}", &p) == WEFT_OK);
        cl = NULL;
        CHECK(weft_stub_closure_create(p, cb_s8, NULL, &cl, err,
                                       sizeof(err)) == WEFT_OK);
        entry = weft_stub_closure_entry(cl);
        {
            struct S8 (*fn)(struct S8) =
                (struct S8 (*)(struct S8))entry;
            struct S8 in = { 10, 20 };
            struct S8 out = fn(in);
            CHECK(out.a == 11 && out.b == 22);
        }
        {
            struct S8 in = { 1, 2 };
            memset(&ret, 0, sizeof(ret));
            args[0] = val_mem(&in, sizeof(in));
            CHECK(weft_stub_closure_call(cl, args, &ret, err,
                                         sizeof(err)) == WEFT_OK);
            CHECK(ret.kind == WEFT_ABI_VALUE_MEMORY && ret.size == 8);
            memset(&in, 0, sizeof(in));
            memcpy(&in, ret.bytes, 8);
            CHECK(in.a == 2 && in.b == 4);
        }
        weft_stub_closure_destroy(cl);
        weft_sig_free(p);

        s24_ctx ctx;
        memset(&ctx, 0, sizeof(ctx));
        CHECK(parse_ok("H{lll}FH{lll}", &p) == WEFT_OK);
        cl = NULL;
        err[0] = '\0';
        CHECK(weft_stub_closure_create(p, cb_s24, &ctx, &cl, err,
                                       sizeof(err)) == WEFT_OK);
        entry = weft_stub_closure_entry(cl);
        if (entry != NULL) {
            struct S24 (*fn)(struct S24) =
                (struct S24 (*)(struct S24))entry;
            struct S24 in = { 1, 2, 3 };
            struct S24 out = fn(in);
            CHECK(out.a == 2 && out.b == 4 && out.c == 6);
        }
        if (cl != NULL)
            weft_stub_closure_destroy(cl);
        weft_sig_free(p);
    }

    /* Multi-argument overflow: 8 ints and 10 doubles. */
    {
        CHECK(parse_ok("iFiiiiiiii", &p) == WEFT_OK);
        cl = NULL;
        CHECK(weft_stub_closure_create(p, cb_sum_many, NULL, &cl, err,
                                       sizeof(err)) == WEFT_OK);
        entry = weft_stub_closure_entry(cl);
        {
            int (*fn)(int, int, int, int, int, int, int, int) =
                (int (*)(int, int, int, int, int, int, int, int))entry;
            CHECK(fn(1, 2, 3, 4, 5, 6, 7, 8) == 36);
        }
        weft_stub_closure_destroy(cl);
        weft_sig_free(p);

        CHECK(parse_ok("dFdddddddddd", &p) == WEFT_OK);
        cl = NULL;
        CHECK(weft_stub_closure_create(p, cb_sum_many_d, NULL, &cl, err,
                                       sizeof(err)) == WEFT_OK);
        entry = weft_stub_closure_entry(cl);
        {
            double (*fn)(double, double, double, double, double, double,
                         double, double, double, double) =
                (double (*)(double, double, double, double, double, double,
                            double, double, double, double))entry;
            CHECK(fn(1, 2, 3, 4, 5, 6, 7, 8, 9, 10) == 55.0);
        }
        weft_stub_closure_destroy(cl);
        weft_sig_free(p);
    }

    /* Static complete variadic closure (nfixed=1, total=4). */
    {
        weft_sig_type arg_types[4];
        weft_sig_type ret_type;
        memset(arg_types, 0, sizeof(arg_types));
        for (k = 0; k < 4; k++) {
            arg_types[k].kind = WEFT_SIG_I32;
            arg_types[k].array_count = 1;
        }
        memset(&ret_type, 0, sizeof(ret_type));
        ret_type.kind = WEFT_SIG_I32;
        ret_type.array_count = 1;
        cl = NULL;
        err[0] = '\0';
        CHECK(weft_stub_closure_create_types(&ret_type, arg_types, 4, 1,
                                             cb_var_sum, NULL, &cl, err,
                                             sizeof(err)) == WEFT_OK);
        entry = weft_stub_closure_entry(cl);
        {
            int (*fn)(int, ...) = (int (*)(int, ...))entry;
            CHECK(fn(3, 10, 20, 30) == 60);
        }
        args[0] = val_int(3);
        args[1] = val_int(10);
        args[2] = val_int(20);
        args[3] = val_int(30);
        memset(&ret, 0, sizeof(ret));
        CHECK(weft_stub_closure_call(cl, args, &ret, err, sizeof(err)) ==
              WEFT_OK);
        CHECK(ret.kind == WEFT_ABI_VALUE_INT && ret.u64 == 60);
        weft_stub_closure_destroy(cl);
    }

    /* Dynamic variadic closure is explicitly unsupported. */
    {
        weft_sig_type ret_type;
        void *dyn_entry = (void *)0x1;
        memset(&ret_type, 0, sizeof(ret_type));
        ret_type.kind = WEFT_SIG_I32;
        ret_type.array_count = 1;
        err[0] = '\0';
        CHECK(weft_stub_closure_create_dynamic(&ret_type, cb_var_sum, NULL,
                                               &dyn_entry, err,
                                               sizeof(err)) ==
              WEFT_ERR_UNSUPPORTED);
        CHECK(dyn_entry == NULL && err[0] != '\0');
    }

    /* Error cases. */
    {
        add_ctx ctx = { 0 };
        CHECK(parse_ok("iFiiV", &p) == WEFT_OK);
        cl = NULL;
        err[0] = '\0';
        CHECK(weft_stub_closure_create(p, cb_add, &ctx, &cl, err,
                                       sizeof(err)) == WEFT_ERR_UNSUPPORTED);
        CHECK(cl == NULL && err[0] != '\0');
        weft_sig_free(p);

        CHECK(parse_ok("iFii", &p) == WEFT_OK);
        cl = NULL;
        err[0] = '\0';
        CHECK(weft_stub_closure_create(NULL, cb_add, &ctx, &cl, err,
                                       sizeof(err)) < 0);
        CHECK(weft_stub_closure_create(p, NULL, &ctx, &cl, err,
                                       sizeof(err)) < 0);
        CHECK(weft_stub_closure_create(p, cb_add, &ctx, NULL, err,
                                       sizeof(err)) < 0);
        weft_sig_free(p);
        weft_stub_closure_destroy(NULL);
        CHECK(weft_stub_closure_entry(NULL) == NULL);
        CHECK(weft_stub_closure_call(NULL, NULL, &ret, err, sizeof(err)) < 0);
    }
#endif
}

static void test_closure_lifecycle_and_cache_reuse(void)
{
#if !defined(FFI_CLOSURES) || !FFI_CLOSURES
    SKIP("libffi built without closure support (FFI_CLOSURES=0)");
    return;
#else
    enum { N = 128 };
    weft_sig_parsed *p = NULL;
    weft_stub_closure *closures[N];
    add_ctx contexts[N];
    void *entries[N];
    weft_stub_cif_cache_stats base;
    weft_stub_cif_cache_stats st;
    char err[256];
    int i;

    CHECK(parse_ok("iFii", &p) == WEFT_OK);
    if (p == NULL)
        return;
    weft_stub_cif_cache_clear();
    weft_stub_cif_cache_stats_reset();
    weft_stub_cif_cache_stats_get(&base);
    memset(closures, 0, sizeof(closures));
    memset(entries, 0, sizeof(entries));
    err[0] = '\0';

    /* Many simultaneous closures for one signature share a cached CIF but
     * each owns its own closure entry/callback binding. */
    for (i = 0; i < N; i++) {
        contexts[i].bias = i;
        CHECK(weft_stub_closure_create(p, cb_add, &contexts[i],
                                       &closures[i], err, sizeof(err)) ==
              WEFT_OK);
        CHECK(closures[i] != NULL);
        if (closures[i] == NULL)
            break;
        entries[i] = weft_stub_closure_entry(closures[i]);
        CHECK(entries[i] != NULL);
        if (entries[i] != NULL) {
            int (*fn)(int, int) = (int (*)(int, int))entries[i];
            CHECK(fn(2, 3) == 5 + i);
        }
        if (i > 0)
            CHECK(entries[i] != entries[0]);
    }
    weft_stub_cif_cache_stats_get(&st);
    CHECK(st.entries == 1);
    CHECK(st.misses == 1);
    CHECK(st.builds == 1);
    CHECK(st.published == 1);
    CHECK(st.hits == N - 1);
    CHECK(st.live_cifs == base.live_cifs + 1);

    /* Destroying all closures releases their CIF pins; only the cache entry
     * remains until clear/eviction. */
    for (i = 0; i < N; i++)
        weft_stub_closure_destroy(closures[i]);
    weft_stub_cif_cache_stats_get(&st);
    CHECK(st.live_cifs == base.live_cifs + 1);
    weft_stub_cif_cache_clear();
    weft_stub_cif_cache_stats_get(&st);
    CHECK(st.entries == 0);
    CHECK(st.live_cifs == base.live_cifs);

    /* Repeated create/call/destroy cycles reuse the cached CIF and do not
     * accumulate closures or CIF objects. */
    for (i = 0; i < 200; i++) {
        weft_stub_closure *cl = NULL;
        contexts[0].bias = 10;
        CHECK(weft_stub_closure_create(p, cb_add, &contexts[0], &cl, err,
                                       sizeof(err)) == WEFT_OK);
        if (cl == NULL)
            break;
        {
            int (*fn)(int, int) =
                (int (*)(int, int))weft_stub_closure_entry(cl);
            CHECK(fn(4, 5) == 19);
        }
        weft_stub_closure_destroy(cl);
    }
    weft_stub_cif_cache_stats_get(&st);
    CHECK(st.live_cifs == base.live_cifs + 1);
    /* First iteration after the earlier clear rebuilds once; the remaining
     * 199 iterations reuse the cached CIF. */
    CHECK(st.hits >= N - 1 + 199);
    weft_stub_cif_cache_clear();
    weft_stub_cif_cache_stats_get(&st);
    CHECK(st.live_cifs == base.live_cifs);
    weft_sig_free(p);
#endif
}

int main(void)
{
    test_type_mapping();
    test_call_scalars();
    test_call_structs_unions();
    test_call_varargs();
    test_cif_cache_lifecycle();
    test_cif_cache_lru_and_oversize();
    test_cif_cache_concurrency_and_clear();
    test_cif_cache_after_fork_and_leak();
    test_closures();
    test_closure_lifecycle_and_cache_reuse();

    printf("ffi_stub tests: %d passed, %d failed, %d skipped\n",
           g_pass, g_fail, g_skip);
    return g_fail == 0 ? 0 : 1;
}
