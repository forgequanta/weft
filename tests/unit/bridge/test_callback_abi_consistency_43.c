/* Red-contract tests for task 4.3: unified guest frame, mem_ops, va_list and
 * cross-entry integer normalization consistency.
 *
 * Kept in a separate translation unit so parallel work on
 * tests/unit/bridge/test_callback.c and test_vaargs_policy.c does not
 * conflict. All expected public-value rules are 64-bit sign/zero extension
 * for weft_abi_value.u64; x86_64 register packing is checked separately
 * because guest register width still masks <=32-bit values to 32 bits.
 */
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "abi/classify.h"
#include "abi/frame.h"
#include "abi/vaargs.h"
#include "abi/weft_abi.h"
#include "bridge/vaargs.h"
#include "bridge/weft_bridge.h"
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

#define CHECK_U64(actual, expected)                                        \
    do {                                                                   \
        uint64_t _a = (uint64_t)(actual);                                  \
        uint64_t _e = (uint64_t)(expected);                                \
        if (_a == _e) {                                                    \
            g_pass++;                                                      \
        } else {                                                           \
            g_fail++;                                                      \
            fprintf(stderr, "FAIL %s:%d: got 0x%016llx, expected "         \
                    "0x%016llx (%s)\n", __FILE__, __LINE__,               \
                    (unsigned long long)_a, (unsigned long long)_e,        \
                    #actual);                                              \
        }                                                                  \
    } while (0)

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

static weft_sig_type mk_type(weft_sig_kind kind)
{
    weft_sig_type t;
    memset(&t, 0, sizeof(t));
    t.kind = kind;
    t.array_count = 1;
    return t;
}

static uint64_t read_le64(const unsigned char *p)
{
    uint64_t v = 0;
    int i;
    for (i = 7; i >= 0; i--)
        v = (v << 8) | p[i];
    return v;
}

/* ====================================================================== */
/* 1. Cross-entry integer normalization matrix                            */
/* ====================================================================== */

typedef struct norm_case {
    const char *code;
    weft_sig_kind kind;
    uint64_t raw;
    uint64_t expected64;
    uint64_t expected_reg;
} norm_case;

static const norm_case g_norm_cases[] = {
    /* high garbage bits must be masked to the declared type width */
    { "b", WEFT_SIG_I8, 0xDEADBEEF000000FFULL,
      0xFFFFFFFFFFFFFFFFULL, 0x00000000FFFFFFFFULL },
    { "B", WEFT_SIG_U8, 0xDEADBEEF000000FFULL,
      0x00000000000000FFULL, 0x00000000000000FFULL },
    { "s", WEFT_SIG_I16, 0xDEADBEEF0000FFFFULL,
      0xFFFFFFFFFFFFFFFFULL, 0x00000000FFFFFFFFULL },
    { "S", WEFT_SIG_U16, 0xDEADBEEF0000FFFFULL,
      0x000000000000FFFFULL, 0x000000000000FFFFULL },
    { "i", WEFT_SIG_I32, 0xDEADBEEF80000001ULL,
      0xFFFFFFFF80000001ULL, 0x0000000080000001ULL },
    { "i", WEFT_SIG_I32, 0x00000000FFFFFFFFULL,
      0xFFFFFFFFFFFFFFFFULL, 0x00000000FFFFFFFFULL },
    { "I", WEFT_SIG_U32, 0xDEADBEEFFFFFFFFFULL,
      0x00000000FFFFFFFFULL, 0x00000000FFFFFFFFULL },
    { "l", WEFT_SIG_I64, 0x8000000000000000ULL,
      0x8000000000000000ULL, 0x8000000000000000ULL },
    { "l", WEFT_SIG_I64, 0xFFFFFFFFFFFFFFFFULL,
      0xFFFFFFFFFFFFFFFFULL, 0xFFFFFFFFFFFFFFFFULL },
    { "L", WEFT_SIG_U64, 0xFFFFFFFFFFFFFFFFULL,
      0xFFFFFFFFFFFFFFFFULL, 0xFFFFFFFFFFFFFFFFULL },
    { "p", WEFT_SIG_PTR, 0xFFFFFFFF80000001ULL,
      0xFFFFFFFF80000001ULL, 0xFFFFFFFF80000001ULL },
};

static void test_integer_normalization_matrix(void)
{
    size_t i;
    char err[256];

    for (i = 0; i < sizeof(g_norm_cases) / sizeof(g_norm_cases[0]); i++) {
        const norm_case *c = &g_norm_cases[i];
        char sig_ret[16];
        char sig_arg[16];
        char sig_fixed[16];
        weft_sig_parsed *p = NULL;

        /* 1. x86_64 return unpack: public value is 64-bit sign/zero extended. */
        snprintf(sig_ret, sizeof(sig_ret), "%sFv", c->code);
        if (parse_ok(sig_ret, &p) == WEFT_OK) {
            weft_x64_call_frame frame;
            weft_abi_value out;
            memset(&frame, 0, sizeof(frame));
            frame.rax = c->raw;
            err[0] = '\0';
            if (weft_x64_unpack_return(&p->ret, &frame, &out, err,
                                       sizeof(err)) == WEFT_OK) {
                CHECK(out.kind == WEFT_ABI_VALUE_INT);
                CHECK_U64(out.u64, c->expected64);
            } else {
                CHECK(0);
            }
            weft_sig_free(p);
        }

        /* 2. x86_64 argument packing: preserve guest register-width golden. */
        snprintf(sig_arg, sizeof(sig_arg), "vF%s", c->code);
        p = NULL;
        if (parse_ok(sig_arg, &p) == WEFT_OK) {
            unsigned char stack[64] __attribute__((aligned(16)));
            weft_abi_value args[1];
            weft_x64_call_frame frame;
            memset(&frame, 0, sizeof(frame));
            frame.stack = stack;
            frame.stack_size = sizeof(stack);
            args[0] = val_int(c->raw);
            err[0] = '\0';
            if (weft_x64_pack_call(p, args, NULL, 0, &frame, err,
                                   sizeof(err)) == WEFT_OK) {
                CHECK_U64(frame.iregs[0], c->expected_reg);
            } else {
                CHECK(0);
            }
            weft_sig_free(p);
        }

        /* 3. x86_64 va_list traversal: public value is 64-bit normalized. */
        p = NULL;
        {
            unsigned char regs[WEFT_X64_VA_REG_SAVE_SIZE];
            unsigned char stack[64];
            weft_va_list_x64 ap;
            weft_sig_type t = mk_type(c->kind);
            weft_abi_value out;
            memset(regs, 0, sizeof(regs));
            memset(stack, 0, sizeof(stack));
            memcpy(regs, &c->raw, 8);
            if (weft_va_list_x64_init(&ap, regs, 0, 48, stack, err,
                                      sizeof(err)) == WEFT_OK) {
                memset(&out, 0, sizeof(out));
                if (weft_va_list_x64_arg(&ap, &t, &out, err,
                                         sizeof(err)) == WEFT_OK) {
                    CHECK(out.kind == WEFT_ABI_VALUE_INT);
                    CHECK_U64(out.u64, c->expected64);
                } else {
                    CHECK(0);
                }
            } else {
                CHECK(0);
            }
        }

        /* 4. runtime variadic frame decode (va_pack reader). */
        snprintf(sig_fixed, sizeof(sig_fixed), "vF%sV", c->code);
        {
            weft_vaargs_plan plan;
            weft_x64_call_frame frame;
            weft_abi_value out[1];
            size_t n = 0;
            memset(&plan, 0, sizeof(plan));
            memset(&frame, 0, sizeof(frame));
            memset(out, 0, sizeof(out));
            err[0] = '\0';
            if (weft_vaargs_plan_parse(sig_fixed, "vFv", -1, &plan, err,
                                       sizeof(err)) == WEFT_OK) {
                frame.iregs[0] = c->raw;
                if (weft_vaargs_decode_plan(&plan, &frame, out, 1, &n, err,
                                            sizeof(err)) == WEFT_OK) {
                    CHECK(n == 1);
                    CHECK(out[0].kind == WEFT_ABI_VALUE_INT);
                    CHECK_U64(out[0].u64, c->expected64);
                } else {
                    CHECK(0);
                }
                weft_vaargs_plan_destroy(&plan);
            } else {
                CHECK(0);
            }
        }

        /* 5. bridge guest->host callback argument unpack.  Currently callback.c
         * masks signed <=32-bit values to 32 bits (upper 32 zero), which is
         * the ABI-10 divergence this matrix pins down as RED. */
        p = NULL;
        if (parse_ok(sig_arg, &p) == WEFT_OK) {
            weft_bridge_frame frame;
            weft_abi_value *args = NULL;
            size_t count = 0;
            uint64_t sret = 0;
            memset(&frame, 0, sizeof(frame));
            frame.regs.rdi = c->raw;
            err[0] = '\0';
            if (weft_bridge_unpack_args(p, &frame, &args, &count, &sret, err,
                                        sizeof(err)) == WEFT_OK) {
                CHECK(count == 1);
                if (count == 1) {
                    CHECK(args[0].kind == WEFT_ABI_VALUE_INT);
                    CHECK_U64(args[0].u64, c->expected64);
                }
                weft_bridge_values_free(args, count);
            } else {
                CHECK(0);
            }
            weft_sig_free(p);
        }
    }
}

/* Host functions for libffi return normalization (already 64-bit correct;
 * included as green cross-entry regression evidence). */
static int8_t ffi_ret_i8(void) { return (int8_t)-1; }
static uint8_t ffi_ret_u8(void) { return (uint8_t)0xFF; }
static int16_t ffi_ret_i16(void) { return (int16_t)-1; }
static uint16_t ffi_ret_u16(void) { return (uint16_t)0xFFFF; }
static int32_t ffi_ret_i32(void) { return (int32_t)-1; }
static uint32_t ffi_ret_u32(void) { return (uint32_t)0x80000001u; }
static int64_t ffi_ret_i64(void) { return INT64_MIN; }
static uint64_t ffi_ret_u64(void) { return UINT64_MAX; }
static void *ffi_ret_ptr(void)
{
    return (void *)(uintptr_t)0xFFFFFFFF80000001ULL;
}

typedef struct ffi_ret_case {
    const char *sig;
    void *fn;
    uint64_t expected;
} ffi_ret_case;

static void test_ffi_return_normalization(void)
{
    static const ffi_ret_case cases[] = {
        { "bFv", (void *)&ffi_ret_i8, 0xFFFFFFFFFFFFFFFFULL },
        { "BFv", (void *)&ffi_ret_u8, 0x00000000000000FFULL },
        { "sFv", (void *)&ffi_ret_i16, 0xFFFFFFFFFFFFFFFFULL },
        { "SFv", (void *)&ffi_ret_u16, 0x000000000000FFFFULL },
        { "iFv", (void *)&ffi_ret_i32, 0xFFFFFFFFFFFFFFFFULL },
        { "IFv", (void *)&ffi_ret_u32, 0x0000000080000001ULL },
        { "lFv", (void *)&ffi_ret_i64, 0x8000000000000000ULL },
        { "LFv", (void *)&ffi_ret_u64, 0xFFFFFFFFFFFFFFFFULL },
        { "pFv", (void *)&ffi_ret_ptr, 0xFFFFFFFF80000001ULL },
    };
    size_t i;
    char err[256];

    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        weft_sig_parsed *p = NULL;
        weft_abi_value ret;
        err[0] = '\0';
        if (parse_ok(cases[i].sig, &p) == WEFT_OK) {
            memset(&ret, 0, sizeof(ret));
            if (weft_stub_call(cases[i].fn, p, NULL, &ret, err,
                               sizeof(err)) == WEFT_OK) {
                CHECK(ret.kind == WEFT_ABI_VALUE_INT);
                CHECK_U64(ret.u64, cases[i].expected);
            } else {
                CHECK(0);
            }
            weft_sig_free(p);
        }
    }
}

static void test_struct_return_regression(void)
{
    weft_sig_parsed *p = NULL;
    weft_x64_call_frame frame;
    weft_abi_value out;
    char err[256];

    if (parse_ok("H{ii}Fv", &p) == WEFT_OK) {
        memset(&frame, 0, sizeof(frame));
        /* H{ii} occupies one INTEGER eightbyte: low dword 1, high dword 2. */
        frame.rax = 0x0000000200000001ULL;
        memset(&out, 0, sizeof(out));
        err[0] = '\0';
        CHECK(weft_x64_unpack_return(&p->ret, &frame, &out, err,
                                     sizeof(err)) == WEFT_OK);
        CHECK(out.kind == WEFT_ABI_VALUE_MEMORY);
        CHECK(out.size == 8);
        CHECK(read_le64(out.bytes) == 0x0000000200000001ULL);
        weft_sig_free(p);
    }
}

/* ====================================================================== */
/* 1b. Closure path vs direct host-call path ABI consistency              */
/* ====================================================================== */

typedef struct abi43_s8 {
    int32_t a;
    int32_t b;
} abi43_s8;

static int abi43_host_add(int a, int b) { return a + b; }

static double abi43_host_add_d(double a, double b) { return a + b; }

static abi43_s8 abi43_host_s8(abi43_s8 in)
{
    abi43_s8 out;
    out.a = in.a + 1;
    out.b = in.b * 2;
    return out;
}

static int abi43_cb_add(void *ud, const weft_abi_value *args, size_t nargs,
                        weft_abi_value *ret, char *errbuf, size_t errlen)
{
    (void)ud;
    (void)errbuf;
    (void)errlen;
    if (nargs != 2)
        return WEFT_ERR_INVALID;
    ret->kind = WEFT_ABI_VALUE_INT;
    ret->u64 = (uint64_t)(int64_t)((int32_t)args[0].u64 +
                                   (int32_t)args[1].u64);
    return WEFT_OK;
}

static int abi43_cb_add_d(void *ud, const weft_abi_value *args, size_t nargs,
                          weft_abi_value *ret, char *errbuf, size_t errlen)
{
    double a, b, r;
    (void)ud;
    (void)errbuf;
    (void)errlen;
    if (nargs != 2)
        return WEFT_ERR_INVALID;
    memcpy(&a, &args[0].u64, sizeof(a));
    memcpy(&b, &args[1].u64, sizeof(b));
    r = a + b;
    ret->kind = WEFT_ABI_VALUE_F64;
    memcpy(&ret->u64, &r, sizeof(ret->u64));
    return WEFT_OK;
}

static int abi43_cb_s8(void *ud, const weft_abi_value *args, size_t nargs,
                       weft_abi_value *ret, char *errbuf, size_t errlen)
{
    abi43_s8 in;
    abi43_s8 *out = (abi43_s8 *)ud;
    const unsigned char *src;
    (void)errbuf;
    (void)errlen;
    if (nargs != 1 || out == NULL)
        return WEFT_ERR_INVALID;
    src = (args[0].ptr != NULL) ? (const unsigned char *)args[0].ptr
                                : args[0].bytes;
    memcpy(&in, src, sizeof(in));
    out->a = in.a + 1;
    out->b = in.b * 2;
    ret->kind = WEFT_ABI_VALUE_MEMORY;
    ret->ptr = out;
    ret->size = sizeof(*out);
    return WEFT_OK;
}

static weft_abi_value abi43_val_f64(double d)
{
    weft_abi_value v;
    memset(&v, 0, sizeof(v));
    v.kind = WEFT_ABI_VALUE_F64;
    memcpy(&v.u64, &d, sizeof(d));
    return v;
}

static double abi43_get_f64(const weft_abi_value *v)
{
    double d = 0.0;
    memcpy(&d, &v->u64, sizeof(d));
    return d;
}

static weft_abi_value abi43_val_mem(const void *p, size_t n)
{
    weft_abi_value v;
    memset(&v, 0, sizeof(v));
    v.kind = WEFT_ABI_VALUE_MEMORY;
    v.ptr = p;
    v.size = n;
    return v;
}

static void test_closure_vs_call_cross_path(void)
{
#if !defined(FFI_CLOSURES) || !FFI_CLOSURES
    return;
#else
    weft_sig_parsed *p = NULL;
    weft_stub_closure *cl = NULL;
    weft_abi_value args[2];
    weft_abi_value ret;
    char err[256];

    /* Scalar int: direct CIF call and per-signature libffi closure agree. */
    if (parse_ok("iFii", &p) == WEFT_OK) {
        args[0] = val_int(10);
        args[1] = val_int((uint64_t)(int64_t)-3);
        memset(&ret, 0, sizeof(ret));
        err[0] = '\0';
        CHECK_RC(weft_stub_call((void *)&abi43_host_add, p, args, &ret, err,
                                sizeof(err)), WEFT_OK);
        CHECK(ret.kind == WEFT_ABI_VALUE_INT && ret.u64 == 7);

        cl = NULL;
        CHECK_RC(weft_stub_closure_create(p, abi43_cb_add, NULL, &cl, err,
                                          sizeof(err)), WEFT_OK);
        if (cl != NULL) {
            int (*fn)(int, int) =
                (int (*)(int, int))weft_stub_closure_entry(cl);
            CHECK(fn(10, -3) == 7);
            memset(&ret, 0, sizeof(ret));
            CHECK_RC(weft_stub_closure_call(cl, args, &ret, err,
                                            sizeof(err)), WEFT_OK);
            CHECK(ret.kind == WEFT_ABI_VALUE_INT && ret.u64 == 7);
            weft_stub_closure_destroy(cl);
        }
        weft_sig_free(p);
        p = NULL;
    }

    /* Double args/return. */
    if (parse_ok("dFdd", &p) == WEFT_OK) {
        args[0] = abi43_val_f64(1.5);
        args[1] = abi43_val_f64(2.25);
        memset(&ret, 0, sizeof(ret));
        err[0] = '\0';
        CHECK_RC(weft_stub_call((void *)&abi43_host_add_d, p, args, &ret,
                                err, sizeof(err)), WEFT_OK);
        CHECK(ret.kind == WEFT_ABI_VALUE_F64 &&
              abi43_get_f64(&ret) == 3.75);

        cl = NULL;
        CHECK_RC(weft_stub_closure_create(p, abi43_cb_add_d, NULL, &cl, err,
                                          sizeof(err)), WEFT_OK);
        if (cl != NULL) {
            double (*fn)(double, double) =
                (double (*)(double, double))weft_stub_closure_entry(cl);
            CHECK(fn(1.5, 2.25) == 3.75);
            memset(&ret, 0, sizeof(ret));
            CHECK_RC(weft_stub_closure_call(cl, args, &ret, err,
                                            sizeof(err)), WEFT_OK);
            CHECK(ret.kind == WEFT_ABI_VALUE_F64 &&
                  abi43_get_f64(&ret) == 3.75);
            weft_stub_closure_destroy(cl);
        }
        weft_sig_free(p);
        p = NULL;
    }

    /* 8-byte struct arg/return. */
    if (parse_ok("H{ii}FH{ii}", &p) == WEFT_OK) {
        abi43_s8 in = { 2, 5 };
        abi43_s8 out;
        args[0] = abi43_val_mem(&in, sizeof(in));
        memset(&ret, 0, sizeof(ret));
        err[0] = '\0';
        CHECK_RC(weft_stub_call((void *)&abi43_host_s8, p, args, &ret, err,
                                sizeof(err)), WEFT_OK);
        CHECK(ret.kind == WEFT_ABI_VALUE_MEMORY && ret.size == sizeof(out));
        if (ret.size == sizeof(out)) {
            memcpy(&out, ret.ptr != NULL ? ret.ptr : ret.bytes, sizeof(out));
            CHECK(out.a == 3 && out.b == 10);
        }

        memset(&out, 0, sizeof(out));
        cl = NULL;
        CHECK_RC(weft_stub_closure_create(p, abi43_cb_s8, &out, &cl, err,
                                          sizeof(err)), WEFT_OK);
        if (cl != NULL) {
            abi43_s8 (*fn)(abi43_s8) =
                (abi43_s8 (*)(abi43_s8))weft_stub_closure_entry(cl);
            abi43_s8 two = fn(in);
            CHECK(two.a == 3 && two.b == 10);
            out.a = 0;
            out.b = 0;
            memset(&ret, 0, sizeof(ret));
            CHECK_RC(weft_stub_closure_call(cl, args, &ret, err,
                                            sizeof(err)), WEFT_OK);
            CHECK(ret.kind == WEFT_ABI_VALUE_MEMORY &&
                  ret.size == sizeof(abi43_s8));
            if (ret.size == sizeof(abi43_s8)) {
                abi43_s8 via;
                memcpy(&via, ret.ptr != NULL ? ret.ptr : ret.bytes,
                       sizeof(via));
                CHECK(via.a == 3 && via.b == 10);
            }
            weft_stub_closure_destroy(cl);
        }
        weft_sig_free(p);
        p = NULL;
    }
#endif
}

/* ====================================================================== */
/* 2. A-tail + custom mem_ops red tests                                   */
/* ====================================================================== */

typedef struct mem_region {
    uint64_t base;
    unsigned char *host;
    size_t size;
} mem_region;

typedef struct fake_mem {
    mem_region regions[4];
    int count;
    int read_calls;
    int write_calls;
    int rejected_reads;
} fake_mem;

static int fake_mem_read(void *user, uint64_t addr, void *dst, size_t len)
{
    fake_mem *m = (fake_mem *)user;
    int i;

    if (len == 0)
        return 0;
    m->read_calls++;
    if (addr == 0) {
        m->rejected_reads++;
        return -1;
    }
    for (i = 0; i < m->count; i++) {
        mem_region *r = &m->regions[i];
        if (addr >= r->base) {
            size_t off = (size_t)(addr - r->base);
            if (off <= r->size && len <= r->size - off) {
                memcpy(dst, r->host + off, len);
                return 0;
            }
        }
    }
    m->rejected_reads++;
    return -1;
}

static int fake_mem_write(void *user, uint64_t addr, const void *src,
                          size_t len)
{
    fake_mem *m = (fake_mem *)user;
    int i;

    if (len == 0)
        return 0;
    m->write_calls++;
    for (i = 0; i < m->count; i++) {
        mem_region *r = &m->regions[i];
        if (addr >= r->base) {
            size_t off = (size_t)(addr - r->base);
            if (off <= r->size && len <= r->size - off) {
                memcpy(r->host + off, src, len);
                return 0;
            }
        }
    }
    return -1;
}

static void fake_add_region(fake_mem *m, uint64_t base, void *host,
                            size_t size)
{
    if (m->count < (int)(sizeof(m->regions) / sizeof(m->regions[0]))) {
        m->regions[m->count].base = base;
        m->regions[m->count].host = (unsigned char *)host;
        m->regions[m->count].size = size;
        m->count++;
    }
}

static void fake_attach(weft_bridge_frame *frame, fake_mem *m)
{
    frame->mem.user = m;
    frame->mem.read = fake_mem_read;
    frame->mem.write = fake_mem_write;
}

static int g_tagged_va_calls;

static void cb_runtime_iFii(void *ctx, char *out_sig)
{
    (void)ctx;
    strcpy(out_sig, "iFii");
}

static int host_tagged_va(const void *tag, va_list ap)
{
    int a = va_arg(ap, int);
    int b = va_arg(ap, int);
    int tag_ok = (tag == (const void *)(uintptr_t)0x12345678ULL);
    g_tagged_va_calls++;
    return (tag_ok ? 10000 : 0) + a * 100 + b;
}

static int register_tagged_a_tail(weft_registry *reg,
                                  const weft_reg_entry **out_ent,
                                  uint32_t *out_token)
{
    char err[256];
    int rc;
    err[0] = '\0';
    rc = weft_hostfunc_register_with_callback_arg(
        reg, (const void *)&host_tagged_va, "tagged_va_43", "iFpA",
        (const void *)&cb_runtime_iFii, "vFpp", 0, out_ent);
    if (rc != WEFT_OK) {
        fprintf(stderr, "register tagged_va_43 failed rc=%d\n", rc);
        return rc;
    }
    *out_token = atomic_load(&(*out_ent)->token);
    return WEFT_OK;
}

/* (a) A-tail guest va_list pointer lies outside the mem_ops region.  The old
 * path casts the guest pointer and dereferences host memory directly, so it
 * succeeds even though the mem.read hook rejects every read there. */
static void test_a_tail_pointer_bypasses_mem_ops(void)
{
    weft_registry *reg = NULL;
    const weft_reg_entry *ent = NULL;
    uint32_t token = 0;
    unsigned char *stack_buf;
    weft_bridge_frame in;
    weft_bridge_frame out;
    char err[256];
    weft_va_list_x64 ap_host;
    unsigned char host_regs[WEFT_X64_VA_REG_SAVE_SIZE];
    uint64_t host_overflow[2] = { 7, 9 };
    fake_mem mem;

    CHECK_RC(weft_registry_create(&reg), WEFT_OK);
    if (reg == NULL)
        return;
    if (register_tagged_a_tail(reg, &ent, &token) != WEFT_OK) {
        weft_registry_destroy(reg);
        return;
    }
    stack_buf = (unsigned char *)calloc(1, 8192);
    CHECK(stack_buf != NULL);
    if (stack_buf == NULL) {
        weft_registry_destroy(reg);
        return;
    }
    memset(host_regs, 0, sizeof(host_regs));
    CHECK_RC(weft_va_list_x64_init(&ap_host, host_regs, 48, 48,
                                   host_overflow, err, sizeof(err)), WEFT_OK);
    memset(&mem, 0, sizeof(mem));
    fake_add_region(&mem, (uint64_t)(uintptr_t)stack_buf, stack_buf, 8192);

    memset(&in, 0, sizeof(in));
    memset(&out, 0, sizeof(out));
    in.regs.rdi = 0x12345678ULL; /* fixed p arg (ctx) */
    in.regs.rsi = (uint64_t)(uintptr_t)&ap_host; /* A-tail va_list pointer */
    in.regs.rsp = (uint64_t)(uintptr_t)stack_buf - 8u;
    fake_attach(&in, &mem);
    g_tagged_va_calls = 0;
    err[0] = '\0';
    /* Expected after 4.4: decoding the guest va_list goes through mem.read,
     * which rejects the out-of-region pointer; host must not be called. */
    CHECK(weft_bridge_vaargs_dispatch_frame(reg, token, &in, &out, err,
                                            sizeof(err)) != WEFT_OK);
    CHECK(g_tagged_va_calls == 0);
    CHECK(mem.rejected_reads > 0);

    free(stack_buf);
    weft_registry_destroy(reg);
}

/* (b) The va_list structure itself is inside the mapped region, but its
 * overflow_arg_area points outside the mapped region to valid host memory.
 * Old code reads that pointer directly; fixed code must route every slot read
 * through mem.read and fail safely. */
static void test_a_tail_forged_overflow_rejected(void)
{
    weft_registry *reg = NULL;
    const weft_reg_entry *ent = NULL;
    uint32_t token = 0;
    unsigned char *stack_buf;
    weft_bridge_frame in;
    weft_bridge_frame out;
    char err[256];
    weft_va_list_x64 guest_va;
    unsigned char guest_regs[WEFT_X64_VA_REG_SAVE_SIZE];
    uint64_t host_overflow[2] = { 7, 9 };
    fake_mem mem;

    CHECK_RC(weft_registry_create(&reg), WEFT_OK);
    if (reg == NULL)
        return;
    if (register_tagged_a_tail(reg, &ent, &token) != WEFT_OK) {
        weft_registry_destroy(reg);
        return;
    }
    stack_buf = (unsigned char *)calloc(1, 8192);
    CHECK(stack_buf != NULL);
    if (stack_buf == NULL) {
        weft_registry_destroy(reg);
        return;
    }
    memset(guest_regs, 0, sizeof(guest_regs));
    CHECK_RC(weft_va_list_x64_init(&guest_va, guest_regs, 48, 48,
                                   host_overflow, err, sizeof(err)), WEFT_OK);
    memset(&mem, 0, sizeof(mem));
    fake_add_region(&mem, (uint64_t)(uintptr_t)stack_buf, stack_buf, 8192);
    fake_add_region(&mem, (uint64_t)(uintptr_t)&guest_va, &guest_va,
                    sizeof(guest_va));
    fake_add_region(&mem, (uint64_t)(uintptr_t)guest_regs, guest_regs,
                    sizeof(guest_regs));
    /* host_overflow is intentionally NOT registered: hook must reject it. */

    memset(&in, 0, sizeof(in));
    memset(&out, 0, sizeof(out));
    in.regs.rdi = 0x12345678ULL;
    in.regs.rsi = (uint64_t)(uintptr_t)&guest_va;
    in.regs.rsp = (uint64_t)(uintptr_t)stack_buf - 8u;
    fake_attach(&in, &mem);
    g_tagged_va_calls = 0;
    err[0] = '\0';
    CHECK(weft_bridge_vaargs_dispatch_frame(reg, token, &in, &out, err,
                                            sizeof(err)) != WEFT_OK);
    CHECK(g_tagged_va_calls == 0);
    CHECK(mem.rejected_reads > 0);

    /* Corrupted gp_offset (not a multiple of 8) must fail safely too. */
    guest_va.gp_offset = 4;
    memset(&mem, 0, sizeof(mem));
    fake_add_region(&mem, (uint64_t)(uintptr_t)stack_buf, stack_buf, 8192);
    fake_add_region(&mem, (uint64_t)(uintptr_t)&guest_va, &guest_va,
                    sizeof(guest_va));
    fake_add_region(&mem, (uint64_t)(uintptr_t)guest_regs, guest_regs,
                    sizeof(guest_regs));
    g_tagged_va_calls = 0;
    err[0] = '\0';
    CHECK(weft_bridge_vaargs_dispatch_frame(reg, token, &in, &out, err,
                                            sizeof(err)) != WEFT_OK);
    CHECK(g_tagged_va_calls == 0);

    free(stack_buf);
    weft_registry_destroy(reg);
}

/* (c) prepare_x64_frame currently requires/reads a full 4096-byte stack
 * window whenever in->mem.read is installed.  A callback call whose arguments
 * all fit in registers must succeed even when only a tiny stack region is
 * mapped. */
static int g_ctx_ii_calls;

static int host_ctx_ii(const void *ctx, int a, int b)
{
    (void)ctx;
    g_ctx_ii_calls++;
    return a * 100 + b;
}

static void test_small_mem_region_no_4096_window(void)
{
    weft_registry *reg = NULL;
    const weft_reg_entry *ent = NULL;
    uint32_t token = 0;
    unsigned char small_stack[8] __attribute__((aligned(16)));
    weft_bridge_frame in;
    weft_bridge_frame out;
    fake_mem mem;
    char err[256];
    int rc;

    CHECK_RC(weft_registry_create(&reg), WEFT_OK);
    if (reg == NULL)
        return;
    rc = weft_hostfunc_register_with_callback(
        reg, (const void *)&host_ctx_ii, "ctx_ii_43", "iFpV",
        (const void *)&cb_runtime_iFii, "vFpp", &ent);
    CHECK_RC(rc, WEFT_OK);
    if (rc != WEFT_OK || ent == NULL) {
        weft_registry_destroy(reg);
        return;
    }
    token = atomic_load(&ent->token);

    memset(&small_stack, 0, sizeof(small_stack));
    memset(&mem, 0, sizeof(mem));
    fake_add_region(&mem, (uint64_t)(uintptr_t)small_stack, small_stack,
                    sizeof(small_stack));
    memset(&in, 0, sizeof(in));
    memset(&out, 0, sizeof(out));
    in.regs.rdi = 0x1234ULL; /* fixed p arg */
    in.regs.rsi = 11;        /* runtime int 1 */
    in.regs.rdx = 22;        /* runtime int 2 */
    in.regs.rsp = (uint64_t)(uintptr_t)small_stack - 8u;
    fake_attach(&in, &mem);
    g_ctx_ii_calls = 0;
    err[0] = '\0';
    rc = weft_bridge_vaargs_dispatch_frame(reg, token, &in, &out, err,
                                           sizeof(err));
    CHECK_RC(rc, WEFT_OK);
    CHECK(g_ctx_ii_calls == 1);
    CHECK((int32_t)out.regs.rax == 1122);

    weft_registry_destroy(reg);
}

/* (d) MEMORY >16B via A-tail overflow must be copied through mem_ops into an
 * owned host buffer, not returned as a naked guest pointer. */
static void test_large_overflow_memory_memops_copy(void)
{
    unsigned char dummy_regs[WEFT_X64_VA_REG_SAVE_SIZE];
    unsigned char overflow_data[24];
    weft_va_list_x64 guest_va;
    weft_frame_view view;
    fake_mem mem;
    weft_sig_parsed *p = NULL;
    weft_va_list_x64 ap;
    weft_abi_value out;
    char err[256];
    int i;

    memset(dummy_regs, 0, sizeof(dummy_regs));
    for (i = 0; i < (int)sizeof(overflow_data); i++)
        overflow_data[i] = (unsigned char)(0x40 + i);
    memset(&guest_va, 0, sizeof(guest_va));
    guest_va.gp_offset = 48; /* force overflow_arg_area */
    guest_va.fp_offset = 48;
    guest_va.reg_save_area = dummy_regs;
    guest_va.overflow_arg_area = overflow_data;

    memset(&mem, 0, sizeof(mem));
    fake_add_region(&mem, (uint64_t)(uintptr_t)&guest_va, &guest_va,
                    sizeof(guest_va));
    fake_add_region(&mem, (uint64_t)(uintptr_t)overflow_data, overflow_data,
                    sizeof(overflow_data));

    memset(&view, 0, sizeof(view));
    view.mem.user = &mem;
    view.mem.read = fake_mem_read;
    view.mem.write = fake_mem_write;
    err[0] = '\0';
    CHECK_RC(weft_frame_va_read(&view, (uint64_t)(uintptr_t)&guest_va, &ap,
                                err, sizeof(err)), WEFT_OK);
    if (parse_ok("vFH{lll}", &p) == WEFT_OK) {
        memset(&out, 0, sizeof(out));
        err[0] = '\0';
        CHECK_RC(weft_frame_va_arg(&view, &ap, &p->args[0], &out, 1, err,
                                   sizeof(err)), WEFT_OK);
        CHECK(out.kind == WEFT_ABI_VALUE_MEMORY);
        CHECK(out.size == sizeof(overflow_data));
        CHECK(out.ptr != NULL);
        CHECK(out.ptr != (const void *)(uintptr_t)overflow_data);
        if (out.ptr != NULL)
            CHECK(memcmp(out.ptr, overflow_data, sizeof(overflow_data)) == 0);
        CHECK(mem.read_calls > 0);
        weft_frame_values_free(&out, 1);
        weft_sig_free(p);
    }
}

/* ASan regression: failure after an owned MEMORY buffer was assigned must
 * clear ptr/size so callers' weft_frame_values_free does not double-free.
 * Reproduces vFH{b17} + gp_offset=48 + overflow_arg_area near UINT64_MAX. */
static void test_overflow_slot_failure_clears_owned_ptr(void)
{
    unsigned char overflow_data[17];
    uint64_t base = UINT64_MAX - 23u;
    weft_va_list_x64 guest_va;
    weft_frame_view view;
    fake_mem mem;
    weft_sig_parsed *p = NULL;
    weft_va_list_x64 ap;
    weft_abi_value out;
    char err[256];

    memset(overflow_data, 0x11, sizeof(overflow_data));
    memset(&guest_va, 0, sizeof(guest_va));
    guest_va.gp_offset = 48;
    guest_va.fp_offset = 48;
    guest_va.reg_save_area = (void *)(uintptr_t)0x10000ULL;
    guest_va.overflow_arg_area = (void *)(uintptr_t)base;
    memset(&mem, 0, sizeof(mem));
    fake_add_region(&mem, (uint64_t)(uintptr_t)&guest_va, &guest_va,
                    sizeof(guest_va));
    fake_add_region(&mem, base, overflow_data, sizeof(overflow_data));
    memset(&view, 0, sizeof(view));
    view.mem.user = &mem;
    view.mem.read = fake_mem_read;
    view.mem.write = fake_mem_write;

    if (parse_ok("vFH{b17}", &p) == WEFT_OK) {
        err[0] = '\0';
        CHECK_RC(weft_frame_va_read(&view, (uint64_t)(uintptr_t)&guest_va,
                                    &ap, err, sizeof(err)), WEFT_OK);
        memset(&out, 0, sizeof(out));
        err[0] = '\0';
        CHECK(weft_frame_va_arg(&view, &ap, &p->args[0], &out, 1, err,
                                sizeof(err)) == WEFT_ERR_INVALID);
        CHECK(out.ptr == NULL);
        CHECK(out.size == 0);
        /* Must be safe after the failed call (ASan would catch a double-free
         * if the failure path left the freed buffer in out.ptr). */
        weft_frame_values_free(&out, 1);
        weft_sig_free(p);
    }
}

/* No mem hooks + stack_lo/hi: direct A-tail va_list/reg_save/overflow reads
 * outside the supplied stack window must be rejected (not raw host reads). */
static void test_direct_bounds_reject_va_list_outside(void)
{
    unsigned char region[256] __attribute__((aligned(16)));
    unsigned char external[128] __attribute__((aligned(16)));
    weft_va_list_x64 *inside = (weft_va_list_x64 *)region;
    weft_va_list_x64 *outside = (weft_va_list_x64 *)external;
    weft_frame_view view;
    weft_va_list_x64 ap;
    weft_abi_value out;
    weft_sig_type int_type = mk_type(WEFT_SIG_I32);
    char err[256];
    weft_registry *reg = NULL;
    const weft_reg_entry *ent = NULL;
    uint32_t token = 0;

    memset(region, 0, sizeof(region));
    memset(external, 0, sizeof(external));
    memset(&view, 0, sizeof(view));
    view.stack_lo = (uint64_t)(uintptr_t)region;
    view.stack_hi = (uint64_t)(uintptr_t)region + sizeof(region);

    /* (i) va_list structure itself outside the allowed stack window. */
    outside->gp_offset = 48;
    outside->fp_offset = 48;
    outside->reg_save_area = (void *)(uintptr_t)(region + 128);
    outside->overflow_arg_area = (void *)(uintptr_t)(region + 128);
    err[0] = '\0';
    CHECK_RC(weft_frame_va_read(&view, (uint64_t)(uintptr_t)outside, &ap, err,
                                sizeof(err)), WEFT_ERR_INVALID);

    /* (ii) structure inside, overflow_arg_area outside. */
    inside->gp_offset = 48;
    inside->fp_offset = 48;
    inside->reg_save_area = (void *)(uintptr_t)(region + 128);
    inside->overflow_arg_area = (void *)(uintptr_t)external;
    err[0] = '\0';
    CHECK_RC(weft_frame_va_read(&view, (uint64_t)(uintptr_t)inside, &ap, err,
                                sizeof(err)), WEFT_OK);
    memset(&out, 0, sizeof(out));
    err[0] = '\0';
    CHECK_RC(weft_frame_va_arg(&view, &ap, &int_type, &out, 1, err,
                               sizeof(err)), WEFT_ERR_INVALID);

    /* (iii) structure inside, reg_save_area outside. */
    inside->gp_offset = 0;
    inside->fp_offset = 48;
    inside->reg_save_area = (void *)(uintptr_t)external;
    inside->overflow_arg_area = (void *)(uintptr_t)(region + 128);
    err[0] = '\0';
    CHECK_RC(weft_frame_va_read(&view, (uint64_t)(uintptr_t)inside, &ap, err,
                                sizeof(err)), WEFT_OK);
    memset(&out, 0, sizeof(out));
    err[0] = '\0';
    CHECK_RC(weft_frame_va_arg(&view, &ap, &int_type, &out, 1, err,
                               sizeof(err)), WEFT_ERR_INVALID);

    /* Bridge dispatch direct path with the same stack bounds rejects an
     * out-of-window guest va_list pointer without calling host. */
    CHECK_RC(weft_registry_create(&reg), WEFT_OK);
    if (reg != NULL && register_tagged_a_tail(reg, &ent, &token) == WEFT_OK) {
        weft_bridge_frame in;
        weft_bridge_frame bout;
        memset(&in, 0, sizeof(in));
        memset(&bout, 0, sizeof(bout));
        in.regs.rdi = 0x12345678ULL;
        in.regs.rsi = (uint64_t)(uintptr_t)outside;
        in.stack_lo = view.stack_lo;
        in.stack_hi = view.stack_hi;
        g_tagged_va_calls = 0;
        err[0] = '\0';
        CHECK(weft_bridge_vaargs_dispatch_frame(reg, token, &in, &bout, err,
                                                sizeof(err)) != WEFT_OK);
        CHECK(g_tagged_va_calls == 0);
    }
    if (reg != NULL)
        weft_registry_destroy(reg);
}

/* Direct sret/pointer writes cannot be judged by stack bounds alone; the
 * explicit guest_lo/guest_hi window is enforced for no-hook writes, while
 * hooks remain the strict boundary mechanism. */
static void test_direct_write_guest_bounds(void)
{
    unsigned char allowed[64];
    unsigned char outside[64];
    unsigned char src[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
    weft_frame_view view;
    char err[256];

    memset(allowed, 0, sizeof(allowed));
    memset(outside, 0, sizeof(outside));
    memset(&view, 0, sizeof(view));
    view.guest_lo = (uint64_t)(uintptr_t)allowed;
    view.guest_hi = (uint64_t)(uintptr_t)allowed + sizeof(allowed);
    err[0] = '\0';
    CHECK_RC(weft_frame_write_mem(&view, (uint64_t)(uintptr_t)allowed + 8,
                                  src, sizeof(src), err, sizeof(err)),
             WEFT_OK);
    CHECK(memcmp(allowed + 8, src, sizeof(src)) == 0);
    err[0] = '\0';
    CHECK_RC(weft_frame_write_mem(&view, (uint64_t)(uintptr_t)outside, src,
                                  sizeof(src), err, sizeof(err)),
             WEFT_ERR_INVALID);
}

/* Optional fork-isolated fake pointer crash check: old code dereferences the
 * unmapped guest va_list pointer and dies by SIGSEGV; fixed code returns a
 * safe error.  Running in a child keeps the test binary alive. */
static void test_unmapped_va_list_pointer_fork(void)
{
    weft_registry *reg = NULL;
    const weft_reg_entry *ent = NULL;
    uint32_t token = 0;
    unsigned char *stack_buf;
    pid_t pid;
    int status = 0;

    CHECK_RC(weft_registry_create(&reg), WEFT_OK);
    if (reg == NULL)
        return;
    if (register_tagged_a_tail(reg, &ent, &token) != WEFT_OK) {
        weft_registry_destroy(reg);
        return;
    }
    stack_buf = (unsigned char *)calloc(1, 8192);
    CHECK(stack_buf != NULL);
    if (stack_buf == NULL) {
        weft_registry_destroy(reg);
        return;
    }

    pid = fork();
    if (pid == 0) {
        weft_bridge_frame in;
        weft_bridge_frame out;
        fake_mem mem;
        char err[256];
        int rc;
        memset(&mem, 0, sizeof(mem));
        fake_add_region(&mem, (uint64_t)(uintptr_t)stack_buf, stack_buf,
                        8192);
        memset(&in, 0, sizeof(in));
        memset(&out, 0, sizeof(out));
        in.regs.rdi = 0x12345678ULL;
        in.regs.rsi = 0x10ULL; /* unmapped guest va_list pointer */
        in.regs.rsp = (uint64_t)(uintptr_t)stack_buf - 8u;
        fake_attach(&in, &mem);
        g_tagged_va_calls = 0;
        err[0] = '\0';
        rc = weft_bridge_vaargs_dispatch_frame(reg, token, &in, &out, err,
                                               sizeof(err));
        if (rc == WEFT_OK || g_tagged_va_calls != 0)
            _exit(3);
        _exit(0);
    }
    CHECK(pid >= 0);
    if (pid > 0) {
        CHECK(waitpid(pid, &status, 0) == pid);
        if (WIFSIGNALED(status)) {
            fprintf(stderr,
                    "RED 4.3: unmapped va_list pointer crashed child by "
                    "signal %d (expected safe error)\n",
                    WTERMSIG(status));
            CHECK(0);
        } else {
            CHECK(WIFEXITED(status));
            CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
        }
    }

    free(stack_buf);
    weft_registry_destroy(reg);
}

int main(void)
{
    test_integer_normalization_matrix();
    test_ffi_return_normalization();
    test_struct_return_regression();
    test_closure_vs_call_cross_path();
    test_a_tail_pointer_bypasses_mem_ops();
    test_a_tail_forged_overflow_rejected();
    test_small_mem_region_no_4096_window();
    test_large_overflow_memory_memops_copy();
    test_overflow_slot_failure_clears_owned_ptr();
    test_direct_bounds_reject_va_list_outside();
    test_direct_write_guest_bounds();
    test_unmapped_va_list_pointer_fork();

    if (g_fail != 0) {
        fprintf(stderr,
                "abi consistency 4.3 tests: %d passed, %d failed\n", g_pass,
                g_fail);
        return 1;
    }
    printf("abi consistency 4.3 tests: %d passed, %d failed\n", g_pass,
           g_fail);
    return 0;
}
