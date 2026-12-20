/* Unit tests for Weft x86_64 SysV variadic/va_list marshalling and runtime
 * hostfunc vararg models (task 3.5, TDD).
 */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "abi/classify.h"
#include "abi/vaargs.h"
#include "abi/weft_abi.h"
#include "sig/weft_sig.h"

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

static weft_abi_value val_mem(const void *p, size_t n)
{
    weft_abi_value x;
    memset(&x, 0, sizeof(x));
    x.kind = WEFT_ABI_VALUE_MEMORY;
    x.ptr = p;
    x.size = n;
    if (p != NULL && n > 0) {
        size_t c = n < 16 ? n : 16;
        memcpy(x.bytes, p, c);
    }
    return x;
}

static weft_sig_type mk_type(weft_sig_kind kind, unsigned array_count)
{
    weft_sig_type t;
    memset(&t, 0, sizeof(t));
    t.kind = kind;
    t.array_count = array_count == 0 ? 1 : array_count;
    return t;
}

static void frame_init(weft_x64_call_frame *f, unsigned char *stack,
                       size_t stack_size)
{
    memset(f, 0, sizeof(*f));
    f->stack = stack;
    f->stack_size = stack_size;
}

static uint64_t read_slot(const unsigned char *p)
{
    uint64_t v = 0;
    int i;
    for (i = 7; i >= 0; --i)
        v = (v << 8) | p[i];
    return v;
}

/* ---- va_list layout ---- */

static void test_va_list_layout(void)
{
    weft_va_list_x64 ap;
    unsigned char regs[WEFT_X64_VA_REG_SAVE_SIZE];
    unsigned char stack[32];
    char err[128];

    CHECK(sizeof(weft_va_list_x64) == 24);
    CHECK(offsetof(weft_va_list_x64, gp_offset) == 0);
    CHECK(offsetof(weft_va_list_x64, fp_offset) == 4);
    CHECK(offsetof(weft_va_list_x64, overflow_arg_area) == 8);
    CHECK(offsetof(weft_va_list_x64, reg_save_area) == 16);
    CHECK(WEFT_X64_VA_REG_SAVE_SIZE == 176);

    memset(&ap, 0, sizeof(ap));
    err[0] = '\0';
    CHECK(weft_va_list_x64_init(&ap, regs, 8, 64, stack, err,
                                sizeof(err)) == WEFT_OK);
    CHECK(ap.gp_offset == 8 && ap.fp_offset == 64);
    CHECK(ap.reg_save_area == regs && ap.overflow_arg_area == stack);
    CHECK(err[0] == '\0');

    /* invalid offsets are rejected */
    CHECK(weft_va_list_x64_init(&ap, regs, 64, 48, stack, err,
                                sizeof(err)) < 0);
    CHECK(weft_va_list_x64_init(&ap, regs, 8, 40, stack, err,
                                sizeof(err)) < 0);
    CHECK(weft_va_list_x64_init(&ap, regs, 8, 192, stack, err,
                                sizeof(err)) < 0);
    CHECK(weft_va_list_x64_init(&ap, regs, 4, 48, stack, err,
                                sizeof(err)) < 0);
    CHECK(weft_va_list_x64_init(NULL, regs, 0, 48, stack, err,
                                sizeof(err)) < 0);

    /* copy makes independent cursor */
    CHECK(weft_va_list_x64_init(&ap, regs, 0, 48, stack, err,
                                sizeof(err)) == WEFT_OK);
    {
        weft_va_list_x64 cp;
        memset(&cp, 0, sizeof(cp));
        CHECK(weft_va_list_x64_copy(&ap, &cp, err, sizeof(err)) == WEFT_OK);
        CHECK(cp.gp_offset == 0 && cp.fp_offset == 48 &&
              cp.reg_save_area == regs && cp.overflow_arg_area == stack);
        cp.gp_offset = 8;
        CHECK(ap.gp_offset == 0);
        CHECK(weft_va_list_x64_copy(NULL, &cp, err, sizeof(err)) < 0);
        CHECK(weft_va_list_x64_copy(&ap, NULL, err, sizeof(err)) < 0);
    }
}

/* ---- default promotions and runtime signature parsing ---- */

static void test_promotions_and_runtime_signature(void)
{
    char err[256];
    weft_sig_parsed *p = NULL;

    err[0] = '\0';
    CHECK(weft_va_parse_runtime_signature("iFiii", &p, err,
                                          sizeof(err)) == WEFT_OK);
    CHECK(p != NULL && p->arg_count == 3);
    if (p != NULL) {
        CHECK(p->args[0].kind == WEFT_SIG_I32);
        CHECK(p->args[1].kind == WEFT_SIG_I32);
        CHECK(p->args[2].kind == WEFT_SIG_I32);
    }
    weft_sig_free(p);
    p = NULL;

    CHECK(weft_va_parse_runtime_signature("vFpidD", &p, err,
                                          sizeof(err)) == WEFT_OK);
    CHECK(p != NULL && p->arg_count == 4);
    if (p != NULL) {
        CHECK(p->args[0].kind == WEFT_SIG_PTR);
        CHECK(p->args[1].kind == WEFT_SIG_I32);
        CHECK(p->args[2].kind == WEFT_SIG_F64);
        CHECK(p->args[3].kind == WEFT_SIG_LONG_DOUBLE);
    }
    weft_sig_free(p);
    p = NULL;

    /* invalid runtime signature: bare type list / bad syntax */
    err[0] = '\0';
    CHECK(weft_va_parse_runtime_signature("iii", &p, err,
                                          sizeof(err)) < 0);
    CHECK(p == NULL && err[0] != '\0');
    /* Runtime signatures are complete signatures and must not retain a
     * trailing variadic marker; fixed hostfunc signatures such as "iFiiV"
     * remain legal in weft_sig_parse() itself. */
    err[0] = '\0';
    CHECK(weft_va_parse_runtime_signature("iFiiV", &p, err,
                                          sizeof(err)) == WEFT_ERR_SIGNATURE);
    CHECK(p == NULL && err[0] != '\0');
    CHECK(strstr(err, "V") != NULL || strstr(err, "trailing") != NULL ||
          strstr(err, "variadic") != NULL);
    err[0] = '\0';
    CHECK(weft_va_parse_runtime_signature("iFpV", &p, err,
                                          sizeof(err)) == WEFT_ERR_SIGNATURE);
    CHECK(p == NULL && err[0] != '\0');
    CHECK(weft_va_parse_runtime_signature(NULL, &p, err, sizeof(err)) < 0);
    CHECK(weft_va_parse_runtime_signature("iFv", NULL, err,
                                          sizeof(err)) < 0);

    /* type promotions */
    {
        weft_sig_type in, out;
        memset(&out, 0, sizeof(out));
        in = mk_type(WEFT_SIG_F32, 1);
        err[0] = '\0';
        CHECK(weft_va_promote_type(&in, &out, err, sizeof(err)) == WEFT_OK);
        CHECK(out.kind == WEFT_SIG_F64);

        in = mk_type(WEFT_SIG_I8, 1);
        CHECK(weft_va_promote_type(&in, &out, err, sizeof(err)) == WEFT_OK);
        CHECK(out.kind == WEFT_SIG_I32);

        in = mk_type(WEFT_SIG_U16, 1);
        CHECK(weft_va_promote_type(&in, &out, err, sizeof(err)) == WEFT_OK);
        CHECK(out.kind == WEFT_SIG_I32);

        in = mk_type(WEFT_SIG_PTR, 1);
        CHECK(weft_va_promote_type(&in, &out, err, sizeof(err)) == WEFT_OK);
        CHECK(out.kind == WEFT_SIG_PTR);

        in = mk_type(WEFT_SIG_VAARGS, 1);
        CHECK(weft_va_promote_type(&in, &out, err, sizeof(err)) < 0);
    }

    /* value promotions */
    {
        weft_sig_type raw, promoted;
        weft_abi_value in, out;

        raw = mk_type(WEFT_SIG_F32, 1);
        in = val_f32(1.25f);
        memset(&out, 0, sizeof(out));
        CHECK(weft_va_promote_value(&raw, &in, &promoted, &out, err,
                                    sizeof(err)) == WEFT_OK);
        CHECK(promoted.kind == WEFT_SIG_F64);
        CHECK(out.kind == WEFT_ABI_VALUE_F64);
        CHECK(bits_f64(out.u64) == 1.25);

        raw = mk_type(WEFT_SIG_I8, 1);
        in = val_int((uint64_t)(int64_t)-3);
        CHECK(weft_va_promote_value(&raw, &in, &promoted, &out, err,
                                    sizeof(err)) == WEFT_OK);
        CHECK(promoted.kind == WEFT_SIG_I32);
        CHECK(out.kind == WEFT_ABI_VALUE_INT);
        CHECK((uint32_t)out.u64 == 0xfffffffdU);
        CHECK((int32_t)out.u64 == -3);

        raw = mk_type(WEFT_SIG_U8, 1);
        in = val_int(0xfa);
        CHECK(weft_va_promote_value(&raw, &in, &promoted, &out, err,
                                    sizeof(err)) == WEFT_OK);
        CHECK((uint32_t)out.u64 == 0xfaU);

        raw = mk_type(WEFT_SIG_F32, 1);
        in = val_f64(1.0); /* wrong kind for raw f */
        CHECK(weft_va_promote_value(&raw, &in, &promoted, &out, err,
                                    sizeof(err)) < 0);
        CHECK(weft_va_promote_value(NULL, &in, &promoted, &out, err,
                                    sizeof(err)) < 0);
    }
}

/* ---- variadic call frame packing ---- */

static void test_build_call_frame_variadic(void)
{
    unsigned char stack[512];
    weft_x64_call_frame frame;
    weft_sig_parsed *fixed = NULL;
    char err[256];

    /* iFiiV fixed (1,2) + varargs (int 3, double 1.5, ptr 0xabc) */
    CHECK(parse_ok("iFiiV", &fixed) == WEFT_OK);
    {
        weft_abi_value fvals[2] = { val_int(1), val_int(2) };
        weft_sig_type vtypes[3] = {
            mk_type(WEFT_SIG_I32, 1), mk_type(WEFT_SIG_F64, 1),
            mk_type(WEFT_SIG_PTR, 1)
        };
        weft_abi_value vvals[3] = {
            val_int(3), val_f64(1.5), val_int(0xabc)
        };
        frame_init(&frame, stack, sizeof(stack));
        err[0] = '\0';
        CHECK(weft_va_build_call_frame(fixed, fvals, vtypes, vvals, 3,
                                       NULL, 0, &frame, err,
                                       sizeof(err)) == WEFT_OK);
        CHECK(frame.iregs[0] == 1);
        CHECK(frame.iregs[1] == 2);
        CHECK(frame.iregs[2] == 3);
        CHECK(frame.iregs[3] == 0xabc);
        CHECK(frame.xmm[0][0] == f64_bits(1.5));
        CHECK(frame.sse_regs_used == 1);
        CHECK((frame.rax & 0xFF) == 1);
        CHECK(frame.stack_used == 0);
    }
    weft_sig_free(fixed);
    fixed = NULL;

    /* default promotions: i8 -5 -> int, f32 2.5f -> f64, u16 7 -> int */
    CHECK(parse_ok("iFV", &fixed) == WEFT_OK);
    {
        weft_sig_type vtypes[3] = {
            mk_type(WEFT_SIG_I8, 1), mk_type(WEFT_SIG_F32, 1),
            mk_type(WEFT_SIG_U16, 1)
        };
        weft_abi_value vvals[3] = {
            val_int((uint64_t)(int64_t)-5), val_f32(2.5f), val_int(7)
        };
        frame_init(&frame, stack, sizeof(stack));
        CHECK(weft_va_build_call_frame(fixed, NULL, vtypes, vvals, 3,
                                       NULL, 0, &frame, err,
                                       sizeof(err)) == WEFT_OK);
        CHECK((uint32_t)frame.iregs[0] == 0xfffffffbU);
        CHECK(frame.xmm[0][0] == f64_bits(2.5));
        CHECK(frame.iregs[1] == 7);
        CHECK(frame.sse_regs_used == 1);
        CHECK((frame.rax & 0xFF) == 1);
    }
    weft_sig_free(fixed);
    fixed = NULL;

    /* trailing V with no varargs still sets AL to SSE regs used by fixed */
    CHECK(parse_ok("iFifV", &fixed) == WEFT_OK);
    {
        weft_abi_value fvals[2] = { val_int(9), val_f32(3.25f) };
        frame_init(&frame, stack, sizeof(stack));
        CHECK(weft_va_build_call_frame(fixed, fvals, NULL, NULL, 0,
                                       NULL, 0, &frame, err,
                                       sizeof(err)) == WEFT_OK);
        CHECK(frame.iregs[0] == 9);
        CHECK((uint32_t)frame.xmm[0][0] == f32_bits(3.25f));
        CHECK(frame.sse_regs_used == 1);
        CHECK((frame.rax & 0xFF) == 1);
    }
    weft_sig_free(fixed);
    fixed = NULL;

    /* non-variadic signature does not require AL (remains 0 from zero init) */
    CHECK(parse_ok("iFii", &fixed) == WEFT_OK);
    {
        weft_abi_value fvals[2] = { val_int(4), val_int(5) };
        frame_init(&frame, stack, sizeof(stack));
        CHECK(weft_va_build_call_frame(fixed, fvals, NULL, NULL, 0,
                                       NULL, 0, &frame, err,
                                       sizeof(err)) == WEFT_OK);
        CHECK(frame.iregs[0] == 4 && frame.iregs[1] == 5);
        CHECK((frame.rax & 0xFF) == 0);
    }
    weft_sig_free(fixed);
    fixed = NULL;

    /* int overflow: fixed 5 ints + 4 var ints -> 1 var in reg, 3 on stack */
    CHECK(parse_ok("iFiiiiiV", &fixed) == WEFT_OK);
    {
        weft_abi_value fvals[5] = {
            val_int(1), val_int(2), val_int(3), val_int(4), val_int(5)
        };
        weft_sig_type vtypes[4] = {
            mk_type(WEFT_SIG_I32, 1), mk_type(WEFT_SIG_I32, 1),
            mk_type(WEFT_SIG_I32, 1), mk_type(WEFT_SIG_I32, 1)
        };
        weft_abi_value vvals[4] = {
            val_int(6), val_int(7), val_int(8), val_int(9)
        };
        frame_init(&frame, stack, sizeof(stack));
        CHECK(weft_va_build_call_frame(fixed, fvals, vtypes, vvals, 4,
                                       NULL, 0, &frame, err,
                                       sizeof(err)) == WEFT_OK);
        CHECK(frame.iregs[0] == 1 && frame.iregs[5] == 6);
        CHECK(frame.stack_used == 24);
        CHECK(read_slot(stack + 0) == 7);
        CHECK(read_slot(stack + 8) == 8);
        CHECK(read_slot(stack + 16) == 9);
        CHECK((frame.rax & 0xFF) == 0);
    }
    weft_sig_free(fixed);
    fixed = NULL;

    /* SSE overflow: fixed 6 doubles + 3 var doubles -> 2 var in xmm, 1 stack */
    CHECK(parse_ok("iFddddddV", &fixed) == WEFT_OK);
    {
        weft_abi_value fvals[6];
        weft_sig_type vtypes[3] = {
            mk_type(WEFT_SIG_F64, 1), mk_type(WEFT_SIG_F64, 1),
            mk_type(WEFT_SIG_F64, 1)
        };
        weft_abi_value vvals[3] = {
            val_f64(7.0), val_f64(8.0), val_f64(9.0)
        };
        int i;
        for (i = 0; i < 6; ++i)
            fvals[i] = val_f64((double)(i + 1));
        frame_init(&frame, stack, sizeof(stack));
        CHECK(weft_va_build_call_frame(fixed, fvals, vtypes, vvals, 3,
                                       NULL, 0, &frame, err,
                                       sizeof(err)) == WEFT_OK);
        CHECK(frame.xmm[6][0] == f64_bits(7.0));
        CHECK(frame.xmm[7][0] == f64_bits(8.0));
        CHECK(frame.stack_used == 8);
        CHECK(read_slot(stack) == f64_bits(9.0));
        CHECK(frame.sse_regs_used == 8);
        CHECK((frame.rax & 0xFF) == 8);
    }
    weft_sig_free(fixed);
    fixed = NULL;

    /* long double alignment in overflow stack: 6 fixed ints fill GP;
     * varargs (int64 0x11, long double 2.5, int64 0x22) => stack offsets
     * 0, align16->16, 32 */
    CHECK(parse_ok("iFiiiiiiV", &fixed) == WEFT_OK);
    {
        weft_abi_value fvals[6];
        weft_sig_type vtypes[3] = {
            mk_type(WEFT_SIG_I64, 1), mk_type(WEFT_SIG_LONG_DOUBLE, 1),
            mk_type(WEFT_SIG_I64, 1)
        };
        weft_abi_value vvals[3];
        int i;
        for (i = 0; i < 6; ++i)
            fvals[i] = val_int((uint64_t)(i + 1));
        vvals[0] = val_int(0x11);
        vvals[1] = val_ld(2.5L);
        vvals[2] = val_int(0x22);
        frame_init(&frame, stack, sizeof(stack));
        CHECK(weft_va_build_call_frame(fixed, fvals, vtypes, vvals, 3,
                                       NULL, 0, &frame, err,
                                       sizeof(err)) == WEFT_OK);
        CHECK(frame.stack_used == 40);
        CHECK(read_slot(stack + 0) == 0x11);
        CHECK(memcmp(stack + 16, vvals[1].bytes, 16) == 0);
        CHECK(read_slot(stack + 32) == 0x22);
    }
    weft_sig_free(fixed);
    fixed = NULL;

    /* error: wrong value kind for vararg / wrong sret */
    CHECK(parse_ok("iFiV", &fixed) == WEFT_OK);
    {
        weft_abi_value fvals[1] = { val_int(1) };
        weft_sig_type vt = mk_type(WEFT_SIG_I32, 1);
        weft_abi_value vv = val_f64(1.0);
        frame_init(&frame, stack, sizeof(stack));
        err[0] = '\0';
        CHECK(weft_va_build_call_frame(fixed, fvals, &vt, &vv, 1,
                                       NULL, 0, &frame, err,
                                       sizeof(err)) < 0);
        CHECK(err[0] != '\0');
        CHECK(weft_va_build_call_frame(NULL, fvals, &vt, &vv, 1,
                                       NULL, 0, &frame, err,
                                       sizeof(err)) < 0);
    }
    weft_sig_free(fixed);
}

/* ---- x86_64 va_list construction/traversal and A passing ---- */

static void test_va_list_build_and_arg(void)
{
    char err[256];

    /* Fixed int+double, varargs int, double, ptr, float(promoted). */
    {
        weft_sig_parsed *fixed = NULL;
        weft_va_list_builder b;
        weft_abi_value fvals[2] = { val_int(7), val_f64(1.5) };
        weft_sig_type vtypes[4] = {
            mk_type(WEFT_SIG_I32, 1), mk_type(WEFT_SIG_F64, 1),
            mk_type(WEFT_SIG_PTR, 1), mk_type(WEFT_SIG_F32, 1)
        };
        weft_abi_value vvals[4] = {
            val_int(42), val_f64(2.5), val_int(0x1234), val_f32(3.5f)
        };
        weft_sig_type t;
        weft_abi_value out;
        weft_va_list_x64 ap;

        CHECK(parse_ok("vFid", &fixed) == WEFT_OK);
        memset(&b, 0, sizeof(b));
        err[0] = '\0';
        CHECK(weft_va_list_x64_build(fixed, fvals, vtypes, vvals, 4, &b,
                                     err, sizeof(err)) == WEFT_OK);
        CHECK(b.list.gp_offset == 8);
        CHECK(b.list.fp_offset == 48 + 16);
        CHECK(b.list.reg_save_area == b.reg_save_area);
        CHECK(b.list.overflow_arg_area == b.stack);
        CHECK(read_slot(b.reg_save_area + 0) == 7);
        CHECK(read_slot(b.reg_save_area + 8) == 42);
        CHECK(read_slot(b.reg_save_area + 16) == 0x1234);
        CHECK(read_slot(b.reg_save_area + 48) == f64_bits(1.5));
        CHECK(read_slot(b.reg_save_area + 64) == f64_bits(2.5));
        CHECK(read_slot(b.reg_save_area + 80) == f64_bits(3.5));

        ap = b.list;
        memset(&out, 0, sizeof(out));
        t = mk_type(WEFT_SIG_I32, 1);
        CHECK(weft_va_list_x64_arg(&ap, &t, &out, err, sizeof(err)) == WEFT_OK);
        CHECK(out.kind == WEFT_ABI_VALUE_INT && (int32_t)out.u64 == 42);
        CHECK(ap.gp_offset == 16);
        t = mk_type(WEFT_SIG_F64, 1);
        CHECK(weft_va_list_x64_arg(&ap, &t, &out, err, sizeof(err)) == WEFT_OK);
        CHECK(out.kind == WEFT_ABI_VALUE_F64 && bits_f64(out.u64) == 2.5);
        CHECK(ap.fp_offset == 48 + 32);
        t = mk_type(WEFT_SIG_PTR, 1);
        CHECK(weft_va_list_x64_arg(&ap, &t, &out, err, sizeof(err)) == WEFT_OK);
        CHECK(out.kind == WEFT_ABI_VALUE_INT && out.u64 == 0x1234);
        t = mk_type(WEFT_SIG_F64, 1); /* promoted float stored as double */
        CHECK(weft_va_list_x64_arg(&ap, &t, &out, err, sizeof(err)) == WEFT_OK);
        CHECK(out.kind == WEFT_ABI_VALUE_F64 && bits_f64(out.u64) == 3.5);
        CHECK(ap.fp_offset == 48 + 48);

        /* first does not advance original */
        {
            weft_va_list_x64 fap = b.list;
            t = mk_type(WEFT_SIG_I32, 1);
            CHECK(weft_va_list_x64_first(&fap, &t, &out, err,
                                         sizeof(err)) == WEFT_OK);
            CHECK((int32_t)out.u64 == 42 && fap.gp_offset == 8);
            CHECK(weft_va_list_x64_copy(&b.list, &fap, err,
                                        sizeof(err)) == WEFT_OK);
            CHECK(fap.gp_offset == 8);
        }

        weft_va_list_builder_destroy(&b);
        weft_sig_free(fixed);
    }

    /* Mixed register/overflow: fixed 6 ints; varargs (int 7, double 1.25,
     * long double 2.5, pointer 0x99). GP exhausted -> overflow slots. */
    {
        weft_sig_parsed *fixed = NULL;
        weft_va_list_builder b;
        weft_abi_value fvals[6];
        weft_sig_type vtypes[4] = {
            mk_type(WEFT_SIG_I32, 1), mk_type(WEFT_SIG_F64, 1),
            mk_type(WEFT_SIG_LONG_DOUBLE, 1), mk_type(WEFT_SIG_PTR, 1)
        };
        weft_abi_value vvals[4];
        weft_abi_value out;
        weft_va_list_x64 ap;
        weft_sig_type t;
        int i;

        for (i = 0; i < 6; ++i)
            fvals[i] = val_int((uint64_t)(i + 1));
        vvals[0] = val_int(7);
        vvals[1] = val_f64(1.25);
        vvals[2] = val_ld(2.5L);
        vvals[3] = val_int(0x99);

        CHECK(parse_ok("vFiiiiii", &fixed) == WEFT_OK);
        memset(&b, 0, sizeof(b));
        CHECK(weft_va_list_x64_build(fixed, fvals, vtypes, vvals, 4, &b,
                                     err, sizeof(err)) == WEFT_OK);
        CHECK(b.list.gp_offset == 48);
        CHECK(b.list.fp_offset == 48);
        CHECK(read_slot(b.reg_save_area + 48) == f64_bits(1.25));
        CHECK(read_slot(b.stack + 0) == 7);
        CHECK(memcmp(b.stack + 16, vvals[2].bytes, 16) == 0);
        CHECK(read_slot(b.stack + 32) == 0x99);

        ap = b.list;
        t = mk_type(WEFT_SIG_I32, 1);
        CHECK(weft_va_list_x64_arg(&ap, &t, &out, err, sizeof(err)) == WEFT_OK);
        CHECK((int32_t)out.u64 == 7);
        t = mk_type(WEFT_SIG_F64, 1);
        CHECK(weft_va_list_x64_arg(&ap, &t, &out, err, sizeof(err)) == WEFT_OK);
        CHECK(bits_f64(out.u64) == 1.25);
        t = mk_type(WEFT_SIG_LONG_DOUBLE, 1);
        CHECK(weft_va_list_x64_arg(&ap, &t, &out, err, sizeof(err)) == WEFT_OK);
        CHECK(out.kind == WEFT_ABI_VALUE_LONG_DOUBLE);
        CHECK(memcmp(out.bytes, vvals[2].bytes, 16) == 0);
        t = mk_type(WEFT_SIG_PTR, 1);
        CHECK(weft_va_list_x64_arg(&ap, &t, &out, err, sizeof(err)) == WEFT_OK);
        CHECK(out.u64 == 0x99);

        weft_va_list_builder_destroy(&b);
        weft_sig_free(fixed);
    }

    /* Struct in va_list: memory struct >16B and register struct <=16B. */
    {
        weft_sig_parsed *fixed = NULL;
        weft_va_list_builder b;
        struct { int v[6]; } big = { { 1, 2, 3, 4, 5, 6 } };
        struct { int a, b; } small = { 11, 22 };
        weft_sig_parsed *vt = NULL;
        weft_abi_value out;
        weft_va_list_x64 ap;
        weft_sig_type t;

        /* memory struct H{i6} (24B) + int 42 + double 0.5 */
        CHECK(parse_ok("vFH{i6}id", &vt) == WEFT_OK);
        {
            weft_abi_value vvals[3] = {
                val_mem(&big, sizeof(big)), val_int(42), val_f64(0.5)
            };
            CHECK(parse_ok("vFv", &fixed) == WEFT_OK);
            memset(&b, 0, sizeof(b));
            err[0] = '\0';
            CHECK(weft_va_list_x64_build(fixed, NULL, vt->args, vvals, 3,
                                         &b, err, sizeof(err)) == WEFT_OK);
            ap = b.list;
            t = vt->args[0];
            memset(&out, 0, sizeof(out));
            CHECK(weft_va_list_x64_arg(&ap, &t, &out, err,
                                       sizeof(err)) == WEFT_OK);
            CHECK(out.kind == WEFT_ABI_VALUE_MEMORY);
            CHECK(out.size == 24 && out.ptr != NULL);
            if (out.ptr != NULL)
                CHECK(memcmp(out.ptr, &big, sizeof(big)) == 0);
            t = mk_type(WEFT_SIG_I32, 1);
            CHECK(weft_va_list_x64_arg(&ap, &t, &out, err,
                                       sizeof(err)) == WEFT_OK);
            CHECK((int32_t)out.u64 == 42);
            t = mk_type(WEFT_SIG_F64, 1);
            CHECK(weft_va_list_x64_arg(&ap, &t, &out, err,
                                       sizeof(err)) == WEFT_OK);
            CHECK(bits_f64(out.u64) == 0.5);
            weft_va_list_builder_destroy(&b);
        }
        weft_sig_free(fixed);
        fixed = NULL;
        weft_sig_free(vt);
        vt = NULL;

        /* register struct H{ii} (8B INTEGER) read from GP save area */
        CHECK(parse_ok("vFH{ii}", &vt) == WEFT_OK);
        {
            weft_abi_value vv = val_mem(&small, sizeof(small));
            CHECK(parse_ok("vFv", &fixed) == WEFT_OK);
            memset(&b, 0, sizeof(b));
            CHECK(weft_va_list_x64_build(fixed, NULL, vt->args, &vv, 1,
                                         &b, err, sizeof(err)) == WEFT_OK);
            ap = b.list;
            t = vt->args[0];
            memset(&out, 0, sizeof(out));
            CHECK(weft_va_list_x64_arg(&ap, &t, &out, err,
                                       sizeof(err)) == WEFT_OK);
            CHECK(out.kind == WEFT_ABI_VALUE_MEMORY);
            CHECK(out.size == 8 && out.ptr == NULL);
            CHECK(memcmp(out.bytes, &small, sizeof(small)) == 0);
            CHECK(ap.gp_offset == 8);
            weft_va_list_builder_destroy(&b);
        }
        weft_sig_free(vt);
        weft_sig_free(fixed);
    }

    /* Host-provided raw x86_64 va_list parsing + copy/read semantics. */
    {
        unsigned char regs[WEFT_X64_VA_REG_SAVE_SIZE];
        unsigned char stack[64];
        weft_abi_value out;
        weft_va_list_x64 ap;
        weft_sig_type t;

        memset(regs, 0, sizeof(regs));
        memset(stack, 0, sizeof(stack));
        /* GP regs exhausted (gp_offset=48); FP slot 0 = 6.25; overflow
         * slots: int 1234, pointer 0x5678, struct H{ll} (16B). */
        {
            uint64_t v = f64_bits(6.25);
            memcpy(regs + 48, &v, 8);
            v = 1234;
            memcpy(stack + 0, &v, 8);
            v = 0x5678;
            memcpy(stack + 8, &v, 8);
            v = 0x1111222233334444ULL;
            memcpy(stack + 16, &v, 8);
            v = 0x5555666677778888ULL;
            memcpy(stack + 24, &v, 8);
        }
        CHECK(weft_va_list_x64_init(&ap, regs, 48, 48, stack, err,
                                    sizeof(err)) == WEFT_OK);
        t = mk_type(WEFT_SIG_I32, 1);
        CHECK(weft_va_list_x64_arg(&ap, &t, &out, err, sizeof(err)) == WEFT_OK);
        CHECK((int32_t)out.u64 == 1234);
        t = mk_type(WEFT_SIG_F64, 1);
        CHECK(weft_va_list_x64_arg(&ap, &t, &out, err, sizeof(err)) == WEFT_OK);
        CHECK(bits_f64(out.u64) == 6.25);
        t = mk_type(WEFT_SIG_PTR, 1);
        CHECK(weft_va_list_x64_arg(&ap, &t, &out, err, sizeof(err)) == WEFT_OK);
        CHECK(out.u64 == 0x5678);
        /* struct H{ll} (16B) from overflow memory */
        {
            weft_sig_parsed *sp = NULL;
            CHECK(parse_ok("vFH{ll}", &sp) == WEFT_OK);
            CHECK(weft_va_list_x64_arg(&ap, &sp->args[0], &out, err,
                                       sizeof(err)) == WEFT_OK);
            CHECK(out.kind == WEFT_ABI_VALUE_MEMORY);
            CHECK(out.size == 16 && out.ptr == NULL);
            CHECK(read_slot(out.bytes) == 0x1111222233334444ULL);
            CHECK(read_slot(out.bytes + 8) == 0x5555666677778888ULL);
            weft_sig_free(sp);
        }
        CHECK(ap.gp_offset == 48);
        CHECK(ap.fp_offset == 64);
    }

    /* A tail signature and pointer mapping: build va_list then pass pointer
     * as the A argument of an iFpA call frame. */
    {
        weft_sig_parsed *fixed = NULL;
        weft_sig_parsed *asig = NULL;
        weft_va_list_builder b;
        weft_x64_call_frame frame;
        unsigned char stack[64];
        weft_abi_value fvals[2];
        weft_sig_type vtypes[2] = {
            mk_type(WEFT_SIG_I32, 1), mk_type(WEFT_SIG_F32, 1)
        };
        weft_abi_value vvals[2] = { val_int(10), val_f32(2.5f) };

        CHECK(parse_ok("vFv", &fixed) == WEFT_OK);
        memset(&b, 0, sizeof(b));
        CHECK(weft_va_list_x64_build(fixed, NULL, vtypes, vvals, 2, &b,
                                     err, sizeof(err)) == WEFT_OK);
        fvals[0] = val_int(0x1000); /* fmt pointer */
        fvals[1] = val_int((uint64_t)(uintptr_t)&b.list); /* A: va_list* */
        CHECK(parse_ok("iFpA", &asig) == WEFT_OK);
        frame_init(&frame, stack, sizeof(stack));
        err[0] = '\0';
        CHECK(weft_va_build_call_frame(asig, fvals, NULL, NULL, 0,
                                       NULL, 0, &frame, err,
                                       sizeof(err)) == WEFT_OK);
        CHECK(frame.iregs[0] == 0x1000);
        CHECK(frame.iregs[1] == (uint64_t)(uintptr_t)&b.list);
        CHECK((frame.rax & 0xFF) == 0);
        /* A with extra frame varargs is rejected */
        CHECK(weft_va_build_call_frame(asig, fvals, vtypes, vvals, 2,
                                       NULL, 0, &frame, err,
                                       sizeof(err)) < 0);

        /* decode via callback A plan using this frame */
        {
            weft_vaargs_plan plan;
            weft_abi_value out[4];
            size_t n = 0;
            const weft_abi_value *ctx = NULL;
            weft_abi_value fixed_for_ctx[2] = { fvals[0], fvals[1] };
            CHECK(weft_vaargs_plan_parse("iFpA", "iFif", 0, &plan,
                                         err, sizeof(err)) == WEFT_OK);
            CHECK(plan.tail_is_va_list == 1);
            CHECK(plan.named_count == 1);
            CHECK(plan.frame_fixed_count == 2);
            CHECK(weft_vaargs_plan_callback_arg(&plan, fixed_for_ctx,
                                                &ctx, err,
                                                sizeof(err)) == WEFT_OK);
            CHECK(ctx == &fixed_for_ctx[0]);
            memset(out, 0, sizeof(out));
            CHECK(weft_vaargs_decode_plan(&plan, &frame, out, 4, &n, err,
                                          sizeof(err)) == WEFT_OK);
            CHECK(n == 4);
            CHECK(out[0].kind == WEFT_ABI_VALUE_INT &&
                  out[0].u64 == 0x1000);
            CHECK(out[1].kind == WEFT_ABI_VALUE_INT &&
                  out[1].u64 == (uint64_t)(uintptr_t)&b.list);
            CHECK(out[2].kind == WEFT_ABI_VALUE_INT &&
                  (int32_t)out[2].u64 == 10);
            /* runtime "f" promoted to double reading va_list content */
            CHECK(out[3].kind == WEFT_ABI_VALUE_F64 &&
                  bits_f64(out[3].u64) == 2.5);
            weft_vaargs_plan_destroy(&plan);
        }

        weft_va_list_builder_destroy(&b);
        weft_sig_free(fixed);
        weft_sig_free(asig);
    }
}

/* ---- runtime signature callback model & NULL policy ---- */

static void test_runtime_plan_and_policy(void)
{
    char err[256];

    /* with_callback default: iFiV + runtime iFiii */
    {
        weft_vaargs_plan plan;
        weft_abi_value fixed[1] = { val_int(3) };
        const weft_abi_value *ctx = NULL;
        const weft_sig_type *types = NULL;
        size_t ntypes = 0;

        memset(&plan, 0, sizeof(plan));
        err[0] = '\0';
        CHECK(weft_vaargs_plan_parse("iFiV", "iFiii", -1, &plan, err,
                                     sizeof(err)) == WEFT_OK);
        CHECK(plan.source == WEFT_VAARGS_SOURCE_CALLBACK);
        CHECK(plan.named_count == 1);
        CHECK(plan.frame_fixed_count == 1);
        CHECK(plan.tail_is_va_list == 0);
        CHECK(weft_vaargs_plan_callback_arg(&plan, fixed, &ctx, err,
                                            sizeof(err)) == WEFT_OK);
        CHECK(ctx == &fixed[0]);
        CHECK(weft_vaargs_plan_var_types(&plan, &types, &ntypes, err,
                                         sizeof(err)) == WEFT_OK);
        CHECK(ntypes == 3);
        CHECK(types != NULL && types[0].kind == WEFT_SIG_I32 &&
              types[2].kind == WEFT_SIG_I32);
        weft_vaargs_plan_destroy(&plan);
    }

    /* with_callback default with two fixed args selects the last one */
    {
        weft_vaargs_plan plan;
        weft_abi_value fixed[2] = { val_int(11), val_int(22) };
        const weft_abi_value *ctx = NULL;
        CHECK(weft_vaargs_plan_parse("iFiiV", "iFp", -1, &plan, err,
                                     sizeof(err)) == WEFT_OK);
        CHECK(weft_vaargs_plan_callback_arg(&plan, fixed, &ctx, err,
                                            sizeof(err)) == WEFT_OK);
        CHECK(ctx == &fixed[1]);
        weft_vaargs_plan_destroy(&plan);
    }

    /* with_callback_arg: iFppppV runtime vFp index 2 */
    {
        weft_vaargs_plan plan;
        weft_abi_value fixed[4] = {
            val_int(0x10), val_int(0x20), val_int(0x30), val_int(0x40)
        };
        const weft_abi_value *ctx = NULL;
        const weft_sig_type *types = NULL;
        size_t ntypes = 0;

        CHECK(weft_vaargs_plan_parse("iFppppV", "vFp", 2, &plan, err,
                                     sizeof(err)) == WEFT_OK);
        CHECK(plan.source == WEFT_VAARGS_SOURCE_CALLBACK_ARG);
        CHECK(plan.callback_arg_index == 2);
        CHECK(weft_vaargs_plan_callback_arg(&plan, fixed, &ctx, err,
                                            sizeof(err)) == WEFT_OK);
        CHECK(ctx == &fixed[2]);
        CHECK(weft_vaargs_plan_var_types(&plan, &types, &ntypes, err,
                                         sizeof(err)) == WEFT_OK);
        CHECK(ntypes == 1 && types[0].kind == WEFT_SIG_PTR);
        weft_vaargs_plan_destroy(&plan);

        /* out of range index rejected */
        err[0] = '\0';
        CHECK(weft_vaargs_plan_parse("iFppppV", "vFp", 4, &plan, err,
                                     sizeof(err)) < 0);
        CHECK(err[0] != '\0');
        CHECK(weft_vaargs_plan_parse("iFppppV", "vFp", -2, &plan, err,
                                     sizeof(err)) < 0);
        /* fixed signature without V/A tail rejected */
        CHECK(weft_vaargs_plan_parse("iFii", "iFiii", -1, &plan, err,
                                     sizeof(err)) < 0);
        /* invalid runtime signature rejected */
        CHECK(weft_vaargs_plan_parse("iFiV", "iii", -1, &plan, err,
                                     sizeof(err)) < 0);
        /* runtime callback signature with trailing V is rejected (ABI-08) */
        err[0] = '\0';
        CHECK(weft_vaargs_plan_parse("iFiV", "iFiiV", -1, &plan, err,
                                     sizeof(err)) == WEFT_ERR_SIGNATURE);
        CHECK(err[0] != '\0');
        /* callback_arg plan callback_arg with no fixed args fails safely */
        CHECK(weft_vaargs_plan_parse("iFV", "vFp", -1, &plan, err,
                                     sizeof(err)) == WEFT_OK);
        err[0] = '\0';
        CHECK(weft_vaargs_plan_callback_arg(&plan, NULL, &ctx, err,
                                            sizeof(err)) < 0);
        weft_vaargs_plan_destroy(&plan);
    }

    /* policy parse validation */
    {
        weft_vaargs_plan plan;
        CHECK(weft_vaargs_plan_parse_policy("iFpV", WEFT_VAARGS_NULL_TERMINATED,
                                            'p', 1, &plan, err,
                                            sizeof(err)) == WEFT_OK);
        CHECK(plan.source == WEFT_VAARGS_SOURCE_NULL_TERMINATED);
        CHECK(plan.policy == WEFT_VAARGS_NULL_TERMINATED);
        CHECK(plan.vaargs_type == 'p');
        CHECK(plan.include_terminator == 1);
        CHECK(plan.named_count == 1);
        weft_vaargs_plan_destroy(&plan);

        /* NBL restriction: only pointer type supported for NULL terminated */
        err[0] = '\0';
        CHECK(weft_vaargs_plan_parse_policy("iFpV",
                                            WEFT_VAARGS_NULL_TERMINATED,
                                            'i', 0, &plan, err,
                                            sizeof(err)) ==
              WEFT_ERR_UNSUPPORTED);
        CHECK(err[0] != '\0');
        /* policy requires trailing V */
        CHECK(weft_vaargs_plan_parse_policy("iFp", WEFT_VAARGS_NULL_TERMINATED,
                                            'p', 0, &plan, err,
                                            sizeof(err)) < 0);
        /* unknown policy */
        CHECK(weft_vaargs_plan_parse_policy("iFpV",
                                            (weft_vaargs_policy)99,
                                            'p', 0, &plan, err,
                                            sizeof(err)) < 0);
        /* malformed policy/type values match registration-time validation */
        err[0] = '\0';
        CHECK(weft_vaargs_plan_parse_policy("iFpV",
                                            WEFT_VAARGS_NULL_TERMINATED,
                                            'Z', 0, &plan, err,
                                            sizeof(err)) == WEFT_ERR_INVALID);
        CHECK(err[0] != '\0');
        CHECK(weft_vaargs_plan_parse_policy("iFpV",
                                            WEFT_VAARGS_NULL_TERMINATED,
                                            0, 0, &plan, err,
                                            sizeof(err)) == WEFT_ERR_INVALID);
        CHECK(weft_vaargs_plan_parse_policy("iFpV",
                                            WEFT_VAARGS_NULL_TERMINATED,
                                            'p', 2, &plan, err,
                                            sizeof(err)) == WEFT_ERR_INVALID);
        CHECK(weft_vaargs_plan_parse_policy("iFpV", WEFT_VAARGS_NONE,
                                            'p', 0, &plan, err,
                                            sizeof(err)) == WEFT_ERR_INVALID);
        /* shared validator helper directly */
        CHECK(weft_vaargs_policy_validate(WEFT_VAARGS_NULL_TERMINATED, 'p', 1,
                                          err, sizeof(err)) == WEFT_OK);
        CHECK(weft_vaargs_policy_validate(WEFT_VAARGS_NULL_TERMINATED, 'i', 1,
                                          err, sizeof(err)) ==
              WEFT_ERR_UNSUPPORTED);
        CHECK(weft_vaargs_policy_validate(WEFT_VAARGS_NONE, 0, 0, err,
                                          sizeof(err)) == WEFT_OK);
    }

    /* policy scan: fixed tag + 2 pointers + NULL; both terminator modes */
    {
        weft_vaargs_plan plan;
        weft_x64_call_frame frame;
        unsigned char stack[64];
        weft_abi_value out[8];
        size_t n = 0;

        frame_init(&frame, stack, sizeof(stack));
        frame.iregs[0] = 0x1000; /* fixed tag */
        frame.iregs[1] = 0x2000;
        frame.iregs[2] = 0x3000;
        frame.iregs[3] = 0; /* NULL */
        CHECK(weft_vaargs_plan_parse_policy("iFpV", WEFT_VAARGS_NULL_TERMINATED,
                                            'p', 1, &plan, err,
                                            sizeof(err)) == WEFT_OK);
        memset(out, 0, sizeof(out));
        CHECK(weft_vaargs_apply_policy(&plan, &frame, out, 8, &n,
                                       err, sizeof(err)) == WEFT_OK);
        CHECK(n == 4);
        CHECK(out[0].u64 == 0x1000 && out[1].u64 == 0x2000 &&
              out[2].u64 == 0x3000 && out[3].u64 == 0);
        CHECK(out[0].kind == WEFT_ABI_VALUE_INT);
        weft_vaargs_plan_destroy(&plan);

        /* include_terminator=0 drops NULL */
        CHECK(weft_vaargs_plan_parse_policy("iFpV", WEFT_VAARGS_NULL_TERMINATED,
                                            'p', 0, &plan, err,
                                            sizeof(err)) == WEFT_OK);
        memset(out, 0, sizeof(out));
        CHECK(weft_vaargs_apply_policy(&plan, &frame, out, 8, &n,
                                       err, sizeof(err)) == WEFT_OK);
        CHECK(n == 3);
        CHECK(out[0].u64 == 0x1000 && out[1].u64 == 0x2000 &&
              out[2].u64 == 0x3000);
        weft_vaargs_plan_destroy(&plan);

        /* only terminator: include true -> fixed + NULL */
        frame.iregs[1] = 0;
        CHECK(weft_vaargs_plan_parse_policy("iFpV", WEFT_VAARGS_NULL_TERMINATED,
                                            'p', 1, &plan, err,
                                            sizeof(err)) == WEFT_OK);
        CHECK(weft_vaargs_apply_policy(&plan, &frame, out, 8, &n,
                                       err, sizeof(err)) == WEFT_OK);
        CHECK(n == 2 && out[0].u64 == 0x1000 && out[1].u64 == 0);
        weft_vaargs_plan_destroy(&plan);
    }

    /* policy scan with register/stack overflow and oversized capacity error */
    {
        weft_vaargs_plan plan;
        weft_x64_call_frame frame;
        unsigned char stack[64];
        weft_abi_value out[16];
        size_t n = 0;
        int i;

        frame_init(&frame, stack, sizeof(stack));
        memset(stack, 0, sizeof(stack));
        frame.iregs[0] = 0x1000; /* fixed tag */
        frame.iregs[1] = 0x11;
        frame.iregs[2] = 0x22;
        frame.iregs[3] = 0x33;
        frame.iregs[4] = 0x44;
        frame.iregs[5] = 0x55;
        /* 6th vararg (after 5 in GP regs) on stack slot0 */
        {
            uint64_t v = 0x66;
            memcpy(stack + 0, &v, 8);
            v = 0; /* terminator on stack slot1 */
            memcpy(stack + 8, &v, 8);
        }
        CHECK(weft_vaargs_plan_parse_policy("iFpV", WEFT_VAARGS_NULL_TERMINATED,
                                            'p', 1, &plan, err,
                                            sizeof(err)) == WEFT_OK);
        memset(out, 0, sizeof(out));
        CHECK(weft_vaargs_apply_policy(&plan, &frame, out, 16, &n,
                                       err, sizeof(err)) == WEFT_OK);
        CHECK(n == 8);
        for (i = 0; i < 6; ++i)
            CHECK(out[1 + i].u64 == (uint64_t)(0x11 * (i + 1)));
        CHECK(out[7].u64 == 0);
        weft_vaargs_plan_destroy(&plan);

        /* capacity too small -> explicit error, no crash */
        frame.iregs[1] = 0x11;
        frame.iregs[2] = 0x22;
        frame.iregs[3] = 0x33;
        frame.iregs[4] = 0x44;
        frame.iregs[5] = 0x55;
        memcpy(stack + 0, &frame.iregs[5], 8);
        {
            uint64_t v = 0x66;
            memcpy(stack + 0, &v, 8);
        }
        CHECK(weft_vaargs_plan_parse_policy("iFpV", WEFT_VAARGS_NULL_TERMINATED,
                                            'p', 0, &plan, err,
                                            sizeof(err)) == WEFT_OK);
        err[0] = '\0';
        CHECK(weft_vaargs_apply_policy(&plan, &frame, out, 4, &n,
                                       err, sizeof(err)) < 0);
        CHECK(err[0] != '\0');
        weft_vaargs_plan_destroy(&plan);

        /* no terminator and stack exhausted -> error, no OOB read */
        frame_init(&frame, stack, sizeof(stack));
        memset(stack, 0xff, sizeof(stack));
        frame.iregs[0] = 0x1000;
        for (i = 1; i < 6; ++i)
            frame.iregs[i] = (uint64_t)(0x100 + i);
        CHECK(weft_vaargs_plan_parse_policy("iFpV", WEFT_VAARGS_NULL_TERMINATED,
                                            'p', 1, &plan, err,
                                            sizeof(err)) == WEFT_OK);
        err[0] = '\0';
        CHECK(weft_vaargs_apply_policy(&plan, &frame, out, 16, &n,
                                       err, sizeof(err)) < 0);
        CHECK(err[0] != '\0');
        weft_vaargs_plan_destroy(&plan);
    }

    /* callback V plan decode from x86_64 frame + overflow roundtrip */
    {
        weft_sig_parsed *fixed = NULL;
        weft_sig_parsed *runtime = NULL;
        weft_vaargs_plan plan;
        weft_x64_call_frame frame;
        unsigned char stack[128];
        weft_abi_value fvals[1] = { val_int(1) };
        weft_sig_type vtypes[8];
        weft_abi_value vvals[8];
        weft_abi_value out[10];
        size_t n = 0;
        int i;

        CHECK(parse_ok("iFiV", &fixed) == WEFT_OK);
        CHECK(parse_ok("iFiiiiiiii", &runtime) == WEFT_OK);
        for (i = 0; i < 8; ++i) {
            vtypes[i] = mk_type(WEFT_SIG_I32, 1);
            vvals[i] = val_int((uint64_t)(i + 2));
        }
        frame_init(&frame, stack, sizeof(stack));
        err[0] = '\0';
        CHECK(weft_va_build_call_frame(fixed, fvals, vtypes, vvals, 8,
                                       NULL, 0, &frame, err,
                                       sizeof(err)) == WEFT_OK);
        /* fixed 1 + 8 varargs = 9 ints: 6 GP regs + 3 stack slots */
        CHECK(frame.stack_used == 24);
        CHECK(weft_vaargs_plan_parse("iFiV", "iFiiiiiiii", -1, &plan,
                                     err, sizeof(err)) == WEFT_OK);
        memset(out, 0, sizeof(out));
        CHECK(weft_vaargs_decode_plan(&plan, &frame, out, 10, &n,
                                      err, sizeof(err)) == WEFT_OK);
        CHECK(n == 9);
        CHECK((int32_t)out[0].u64 == 1);
        for (i = 0; i < 8; ++i)
            CHECK((int32_t)out[1 + i].u64 == i + 2);
        /* capacity too small rejected */
        err[0] = '\0';
        CHECK(weft_vaargs_decode_plan(&plan, &frame, out, 5, &n,
                                      err, sizeof(err)) < 0);
        CHECK(err[0] != '\0');
        weft_vaargs_plan_destroy(&plan);
        weft_sig_free(fixed);
        weft_sig_free(runtime);
    }

    /* callback decode default promotions: runtime iFifd (i,f,d) with frame
     * built from raw varargs i,-5 f32 2.5f -> promoted int,double */
    {
        weft_sig_parsed *fixed = NULL;
        weft_vaargs_plan plan;
        weft_x64_call_frame frame;
        unsigned char stack[64];
        weft_abi_value fvals[1] = { val_int(3) };
        weft_sig_type vtypes[2] = {
            mk_type(WEFT_SIG_I8, 1), mk_type(WEFT_SIG_F32, 1)
        };
        weft_abi_value vvals[2] = {
            val_int((uint64_t)(int64_t)-5), val_f32(2.5f)
        };
        weft_abi_value out[4];
        size_t n = 0;

        CHECK(parse_ok("iFiV", &fixed) == WEFT_OK);
        frame_init(&frame, stack, sizeof(stack));
        CHECK(weft_va_build_call_frame(fixed, fvals, vtypes, vvals, 2,
                                       NULL, 0, &frame, err,
                                       sizeof(err)) == WEFT_OK);
        CHECK(weft_vaargs_plan_parse("iFiV", "iFif", -1, &plan,
                                     err, sizeof(err)) == WEFT_OK);
        memset(out, 0, sizeof(out));
        CHECK(weft_vaargs_decode_plan(&plan, &frame, out, 4, &n,
                                      err, sizeof(err)) == WEFT_OK);
        CHECK(n == 3);
        CHECK((int32_t)out[1].u64 == -5);
        CHECK(out[2].kind == WEFT_ABI_VALUE_F64 &&
              bits_f64(out[2].u64) == 2.5);
        weft_vaargs_plan_destroy(&plan);
        weft_sig_free(fixed);
    }
}

/* ---- unsupported / error paths for va_list traversal ---- */

static void test_va_list_errors(void)
{
    unsigned char regs[WEFT_X64_VA_REG_SAVE_SIZE];
    unsigned char stack[64];
    weft_va_list_x64 ap;
    weft_abi_value out;
    weft_sig_type t;
    char err[256];

    memset(regs, 0, sizeof(regs));
    memset(stack, 0, sizeof(stack));
    CHECK(weft_va_list_x64_init(&ap, regs, 0, 48, stack, err,
                                sizeof(err)) == WEFT_OK);
    err[0] = '\0';
    t = mk_type(WEFT_SIG_VAARGS, 1);
    CHECK(weft_va_list_x64_arg(&ap, &t, &out, err, sizeof(err)) ==
          WEFT_ERR_UNSUPPORTED);
    CHECK(err[0] != '\0');
    err[0] = '\0';
    t = mk_type(WEFT_SIG_VA_LIST, 1);
    CHECK(weft_va_list_x64_arg(&ap, &t, &out, err, sizeof(err)) ==
          WEFT_ERR_UNSUPPORTED);

    /* aggregate containing long double is explicitly unsupported */
    {
        weft_sig_parsed *p = NULL;
        CHECK(parse_ok("vFH{D}", &p) == WEFT_OK);
        err[0] = '\0';
        CHECK(weft_va_list_x64_arg(&ap, &p->args[0], &out, err,
                                   sizeof(err)) == WEFT_ERR_UNSUPPORTED);
        CHECK(err[0] != '\0');
        weft_sig_free(p);
    }

    CHECK(weft_va_list_x64_arg(NULL, &t, &out, err, sizeof(err)) < 0);
    CHECK(weft_va_list_x64_arg(&ap, NULL, &out, err, sizeof(err)) < 0);
    CHECK(weft_va_list_x64_arg(&ap, &t, NULL, err, sizeof(err)) < 0);

    /* corrupted offsets rejected before reading */
    ap.gp_offset = 44; /* not multiple of 8 */
    t = mk_type(WEFT_SIG_I32, 1);
    err[0] = '\0';
    CHECK(weft_va_list_x64_arg(&ap, &t, &out, err, sizeof(err)) < 0);
    ap.gp_offset = 0;
    ap.fp_offset = 200;
    t = mk_type(WEFT_SIG_F64, 1);
    err[0] = '\0';
    CHECK(weft_va_list_x64_arg(&ap, &t, &out, err, sizeof(err)) < 0);
}

int main(void)
{
    test_va_list_layout();
    test_promotions_and_runtime_signature();
    test_build_call_frame_variadic();
    test_va_list_build_and_arg();
    test_runtime_plan_and_policy();
    test_va_list_errors();

    printf("abi_vaargs tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
