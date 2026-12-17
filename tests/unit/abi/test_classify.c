/* Unit tests for Weft x86_64 SysV classification, argument packing and
 * return unpacking (task 3.3, TDD).
 */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "abi/classify.h"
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
    return x;
}

static void frame_init(weft_x64_call_frame *f, unsigned char *stack,
                       size_t stack_size)
{
    memset(f, 0, sizeof(*f));
    f->stack = stack;
    f->stack_size = stack_size;
}

static uint64_t read_le64(const unsigned char *p)
{
    uint64_t v = 0;
    int i;
    for (i = 7; i >= 0; i--)
        v = (v << 8) | p[i];
    return v;
}

static int classify_sig_type(const char *type_sig, weft_x64_type_class *out)
{
    char full[256];
    char err[256];
    weft_sig_parsed *p = NULL;
    int rc;
    snprintf(full, sizeof(full), "vF%s", type_sig);
    if (parse_ok(full, &p) != WEFT_OK)
        return -100;
    err[0] = '\0';
    rc = weft_x64_classify_type(&p->args[0], out, err, sizeof(err));
    if (rc != WEFT_OK) {
        g_fail++;
        fprintf(stderr, "FAIL classify(\"%s\") rc=%d err=\"%s\"\n",
                type_sig, rc, err);
    }
    weft_sig_free(p);
    return rc;
}

static int classify_ret_sig(const char *type_sig, weft_x64_type_class *out)
{
    char full[256];
    char err[256];
    weft_sig_parsed *p = NULL;
    int rc;
    snprintf(full, sizeof(full), "%sFv", type_sig);
    if (parse_ok(full, &p) != WEFT_OK)
        return -100;
    err[0] = '\0';
    rc = weft_x64_classify_type(&p->ret, out, err, sizeof(err));
    if (rc != WEFT_OK) {
        g_fail++;
        fprintf(stderr, "FAIL classify_ret(\"%s\") rc=%d err=\"%s\"\n",
                type_sig, rc, err);
    }
    weft_sig_free(p);
    return rc;
}

/* ---- classification tests ---- */

static void test_classify_primitive(void)
{
    weft_x64_type_class c;
    char err[128];
    weft_sig_type bad;
    weft_sig_type empty;

    memset(&c, 0, sizeof(c));
    CHECK(classify_ret_sig("v", &c) == WEFT_OK);
    CHECK(c.is_void == 1);
    CHECK(c.is_memory == 0);
    CHECK(c.num_eightbytes == 0);
    CHECK(c.size == 0);

    CHECK(classify_ret_sig("i", &c) == WEFT_OK);
    CHECK(c.cls[0] == WEFT_X64_CLASS_INTEGER);
    CHECK(c.num_eightbytes == 1);
    CHECK(c.size == 4 && c.align == 4);
    CHECK(c.is_memory == 0 && c.is_void == 0);

    CHECK(classify_ret_sig("p", &c) == WEFT_OK);
    CHECK(c.cls[0] == WEFT_X64_CLASS_INTEGER);
    CHECK(c.size == 8 && c.align == 8);

    CHECK(classify_ret_sig("B", &c) == WEFT_OK);
    CHECK(c.cls[0] == WEFT_X64_CLASS_INTEGER && c.size == 1);
    CHECK(classify_ret_sig("b", &c) == WEFT_OK);
    CHECK(c.cls[0] == WEFT_X64_CLASS_INTEGER && c.size == 1);
    CHECK(classify_ret_sig("S", &c) == WEFT_OK);
    CHECK(c.cls[0] == WEFT_X64_CLASS_INTEGER && c.size == 2);
    CHECK(classify_ret_sig("s", &c) == WEFT_OK);
    CHECK(c.cls[0] == WEFT_X64_CLASS_INTEGER && c.size == 2);
    CHECK(classify_ret_sig("I", &c) == WEFT_OK);
    CHECK(c.cls[0] == WEFT_X64_CLASS_INTEGER && c.size == 4);
    CHECK(classify_ret_sig("L", &c) == WEFT_OK);
    CHECK(c.cls[0] == WEFT_X64_CLASS_INTEGER && c.size == 8);
    CHECK(classify_ret_sig("l", &c) == WEFT_OK);
    CHECK(c.cls[0] == WEFT_X64_CLASS_INTEGER && c.size == 8);

    CHECK(classify_ret_sig("f", &c) == WEFT_OK);
    CHECK(c.cls[0] == WEFT_X64_CLASS_SSE);
    CHECK(c.size == 4 && c.align == 4);
    CHECK(classify_ret_sig("d", &c) == WEFT_OK);
    CHECK(c.cls[0] == WEFT_X64_CLASS_SSE);
    CHECK(c.size == 8 && c.align == 8);

    CHECK(classify_ret_sig("D", &c) == WEFT_OK);
    CHECK(c.size == 16 && c.align == 16);
    CHECK(c.num_eightbytes == 2);
    CHECK(c.cls[0] == WEFT_X64_CLASS_X87);
    CHECK(c.cls[1] == WEFT_X64_CLASS_X87UP);
    CHECK(c.is_memory == 0); /* returns in x87 st0, not sret */
    CHECK(weft_x64_class_passed_in_memory(&c) == 1);

    /* 'A' is not a valid signature return type, but the type classifier
     * still describes a va_list value as a 24-byte MEMORY object. */
    {
        weft_sig_type va_type;
        memset(&va_type, 0, sizeof(va_type));
        va_type.kind = WEFT_SIG_VA_LIST;
        va_type.array_count = 1;
        err[0] = '\0';
        CHECK(weft_x64_classify_type(&va_type, &c, err, sizeof(err)) ==
              WEFT_OK);
        CHECK(c.is_memory == 1);
        CHECK(c.size == 24 && c.align == 8);
    }

    /* Unsupported variadic marker. */
    memset(&bad, 0, sizeof(bad));
    bad.kind = WEFT_SIG_VAARGS;
    bad.array_count = 1;
    err[0] = '\0';
    CHECK(weft_x64_classify_type(&bad, &c, err, sizeof(err)) < 0);
    CHECK(err[0] != '\0');
    CHECK(weft_x64_classify_type(NULL, &c, err, sizeof(err)) < 0);
    CHECK(weft_x64_classify_type(&bad, NULL, err, sizeof(err)) < 0);

    /* Manually constructed empty struct is a reasonable no-op type. */
    memset(&empty, 0, sizeof(empty));
    empty.kind = WEFT_SIG_STRUCT;
    empty.array_count = 1;
    CHECK(weft_x64_classify_type(&empty, &c, err, sizeof(err)) == WEFT_OK);
    CHECK(c.size == 0);
    CHECK(c.is_memory == 0);
    CHECK(c.num_eightbytes == 0);
    CHECK(c.cls[0] == WEFT_X64_CLASS_NO_CLASS);
    CHECK(weft_x64_class_passed_in_memory(&c) == 0);

    CHECK(strcmp(weft_x64_class_name(WEFT_X64_CLASS_INTEGER), "INTEGER") == 0);
    CHECK(strcmp(weft_x64_class_name(WEFT_X64_CLASS_SSE), "SSE") == 0);
    CHECK(strcmp(weft_x64_class_name(WEFT_X64_CLASS_MEMORY), "MEMORY") == 0);
    CHECK(weft_x64_class_name((weft_x64_class)999) != NULL);
}

static void test_classify_aggregates(void)
{
    weft_x64_type_class c;

    /* 8/12/16-byte plain aggregates. */
    CHECK(classify_sig_type("H{ii}", &c) == WEFT_OK);
    CHECK(c.size == 8 && c.is_memory == 0 && c.num_eightbytes == 1);
    CHECK(c.cls[0] == WEFT_X64_CLASS_INTEGER);

    CHECK(classify_sig_type("H{iii}", &c) == WEFT_OK);
    CHECK(c.size == 12 && c.is_memory == 0 && c.num_eightbytes == 2);
    CHECK(c.cls[0] == WEFT_X64_CLASS_INTEGER);
    CHECK(c.cls[1] == WEFT_X64_CLASS_INTEGER);

    CHECK(classify_sig_type("H{dd}", &c) == WEFT_OK);
    CHECK(c.size == 16 && c.is_memory == 0 && c.num_eightbytes == 2);
    CHECK(c.cls[0] == WEFT_X64_CLASS_SSE);
    CHECK(c.cls[1] == WEFT_X64_CLASS_SSE);

    /* Mixed integer + SSE eightbytes. */
    CHECK(classify_sig_type("H{di}", &c) == WEFT_OK);
    CHECK(c.size == 16 && c.num_eightbytes == 2);
    CHECK(c.cls[0] == WEFT_X64_CLASS_SSE);
    CHECK(c.cls[1] == WEFT_X64_CLASS_INTEGER);

    CHECK(classify_sig_type("H{id}", &c) == WEFT_OK);
    CHECK(c.size == 16 && c.num_eightbytes == 2);
    CHECK(c.cls[0] == WEFT_X64_CLASS_INTEGER);
    CHECK(c.cls[1] == WEFT_X64_CLASS_SSE);

    /* Fields sharing an eightbyte merge; INTEGER dominates SSE. */
    CHECK(classify_sig_type("H{if}", &c) == WEFT_OK);
    CHECK(c.size == 8 && c.num_eightbytes == 1);
    CHECK(c.cls[0] == WEFT_X64_CLASS_INTEGER);

    CHECK(classify_sig_type("H{fi}", &c) == WEFT_OK);
    CHECK(c.size == 8 && c.num_eightbytes == 1);
    CHECK(c.cls[0] == WEFT_X64_CLASS_INTEGER);

    CHECK(classify_sig_type("H{df}", &c) == WEFT_OK);
    CHECK(c.size == 16 && c.num_eightbytes == 2);
    CHECK(c.cls[0] == WEFT_X64_CLASS_SSE);
    CHECK(c.cls[1] == WEFT_X64_CLASS_SSE);

    /* Nested struct and array. */
    CHECK(classify_sig_type("H{iH{i}}", &c) == WEFT_OK);
    CHECK(c.size == 8 && c.num_eightbytes == 1);
    CHECK(c.cls[0] == WEFT_X64_CLASS_INTEGER);

    CHECK(classify_sig_type("H{i2}", &c) == WEFT_OK);
    CHECK(c.size == 8 && c.num_eightbytes == 1);
    CHECK(c.cls[0] == WEFT_X64_CLASS_INTEGER);

    CHECK(classify_sig_type("H{d2}", &c) == WEFT_OK);
    CHECK(c.size == 16 && c.num_eightbytes == 2);
    CHECK(c.cls[0] == WEFT_X64_CLASS_SSE);
    CHECK(c.cls[1] == WEFT_X64_CLASS_SSE);

    /* Union: fields all at offset 0, INTEGER dominates SSE. */
    CHECK(classify_sig_type("U{id}", &c) == WEFT_OK);
    CHECK(c.size == 8 && c.num_eightbytes == 1);
    CHECK(c.cls[0] == WEFT_X64_CLASS_INTEGER);

    /* >16 bytes -> MEMORY for arguments and returns (hidden sret). */
    CHECK(classify_sig_type("H{i6}", &c) == WEFT_OK);
    CHECK(c.size == 24 && c.is_memory == 1);
    CHECK(weft_x64_class_passed_in_memory(&c) == 1);

    CHECK(classify_sig_type("H{d4}", &c) == WEFT_OK);
    CHECK(c.size == 32 && c.is_memory == 1);

    CHECK(classify_sig_type("H{d8}", &c) == WEFT_OK);
    CHECK(c.size == 64 && c.is_memory == 1);

    /* Struct containing a long double: 16 bytes, X87/X87UP classes. */
    CHECK(classify_sig_type("H{D}", &c) == WEFT_OK);
    CHECK(c.size == 16 && c.align == 16);
    CHECK(c.num_eightbytes == 2);
    CHECK(c.cls[0] == WEFT_X64_CLASS_X87);
    CHECK(c.cls[1] == WEFT_X64_CLASS_X87UP);
    CHECK(weft_x64_class_passed_in_memory(&c) == 1);
}

static void test_classify_layout_bitfields(void)
{
    /* Build a layout with bitfields via 3.2 descriptor API. */
    weft_abi_field_desc f[2];
    weft_abi_desc d;
    weft_abi_struct_layout lay;
    weft_x64_type_class c;
    char err[256];

    /* struct { int a:30; int b:4; } -> 8 bytes, INTEGER in both eightbytes. */
    memset(f, 0, sizeof(f));
    memset(&f[0].type, 0, sizeof(f[0].type));
    f[0].type.kind = WEFT_SIG_I32;
    f[0].type.array_count = 1;
    f[0].is_bitfield = 1;
    f[0].bit_width = 30;
    memset(&f[1].type, 0, sizeof(f[1].type));
    f[1].type.kind = WEFT_SIG_I32;
    f[1].type.array_count = 1;
    f[1].is_bitfield = 1;
    f[1].bit_width = 4;
    memset(&d, 0, sizeof(d));
    d.fields = f;
    d.field_count = 2;
    memset(&lay, 0, sizeof(lay));
    err[0] = '\0';
    CHECK(weft_abi_layout_desc(&d, &lay, err, sizeof(err)) == WEFT_OK);
    CHECK(lay.size == 8);
    CHECK(weft_x64_classify_layout(&lay, &c, err, sizeof(err)) == WEFT_OK);
    /* 8 bytes = one eightbyte (64 bits) containing both bitfield storage units. */
    CHECK(c.size == 8 && c.num_eightbytes == 1);
    CHECK(c.cls[0] == WEFT_X64_CLASS_INTEGER);
    weft_abi_struct_layout_free(&lay);

    /* struct { char c; int a:3; } -> 4 bytes, single INTEGER eightbyte. */
    memset(f, 0, sizeof(f));
    memset(&f[0].type, 0, sizeof(f[0].type));
    f[0].type.kind = WEFT_SIG_I8;
    f[0].type.array_count = 1;
    memset(&f[1].type, 0, sizeof(f[1].type));
    f[1].type.kind = WEFT_SIG_I32;
    f[1].type.array_count = 1;
    f[1].is_bitfield = 1;
    f[1].bit_width = 3;
    d.fields = f;
    d.field_count = 2;
    memset(&lay, 0, sizeof(lay));
    CHECK(weft_abi_layout_desc(&d, &lay, err, sizeof(err)) == WEFT_OK);
    CHECK(weft_x64_classify_layout(&lay, &c, err, sizeof(err)) == WEFT_OK);
    CHECK(c.size == 4 && c.num_eightbytes == 1);
    CHECK(c.cls[0] == WEFT_X64_CLASS_INTEGER);
    weft_abi_struct_layout_free(&lay);

    /* Packed unaligned field forces MEMORY classification. */
    memset(f, 0, sizeof(f));
    f[0].type.kind = WEFT_SIG_I8;
    f[0].type.array_count = 1;
    f[1].type.kind = WEFT_SIG_I32;
    f[1].type.array_count = 1;
    memset(&d, 0, sizeof(d));
    d.packed = 1;
    d.fields = f;
    d.field_count = 2;
    memset(&lay, 0, sizeof(lay));
    CHECK(weft_abi_layout_desc(&d, &lay, err, sizeof(err)) == WEFT_OK);
    CHECK(weft_x64_classify_layout(&lay, &c, err, sizeof(err)) == WEFT_OK);
    CHECK(c.size == 5);
    CHECK(c.is_memory == 1);
    weft_abi_struct_layout_free(&lay);
}

/* ---- packing tests ---- */

static void test_pack_integer_registers_and_stack(void)
{
    unsigned char stack[256];
    weft_x64_call_frame frame;
    weft_sig_parsed *p = NULL;
    weft_abi_value args[10];
    char err[256];
    int i;

    /* 8 ints: first 6 regs, 7th/8th stack (offset 0/8), RSP 16 aligned. */
    CHECK(parse_ok("iFiiiiiiii", &p) == WEFT_OK);
    for (i = 0; i < 8; i++)
        args[i] = val_int((uint64_t)(i + 1));
    frame_init(&frame, stack, sizeof(stack));
    err[0] = '\0';
    CHECK(weft_x64_pack_call(p, args, NULL, 0, &frame, err,
                             sizeof(err)) == WEFT_OK);
    for (i = 0; i < 6; i++)
        CHECK(frame.iregs[i] == (uint64_t)(i + 1));
    CHECK(frame.sse_regs_used == 0);
    CHECK(frame.stack_used == 16);
    CHECK(read_le64(stack + 0) == 7);
    CHECK(read_le64(stack + 8) == 8);
    CHECK(weft_x64_stack_alloc_size(&frame) == 16);
    weft_sig_free(p);

    /* 7 ints: one stack slot; allocation rounded to 16 for RSP alignment. */
    CHECK(parse_ok("iFiiiiiii", &p) == WEFT_OK);
    for (i = 0; i < 7; i++)
        args[i] = val_int((uint64_t)(i + 1));
    frame_init(&frame, stack, sizeof(stack));
    CHECK(weft_x64_pack_call(p, args, NULL, 0, &frame, err,
                             sizeof(err)) == WEFT_OK);
    CHECK(frame.stack_used == 8);
    CHECK(read_le64(stack) == 7);
    CHECK(weft_x64_stack_alloc_size(&frame) == 16);
    weft_sig_free(p);

    /* Small integer argument normalization matches x86_64 compiler golden:
     * B -> zero-extended 32-bit, b/s -> sign-extended 32-bit,
     * I/i -> 32-bit value (upper 32 zero from movl), l -> full 64. */
    CHECK(parse_ok("vFBbSsIil", &p) == WEFT_OK);
    args[0] = val_int(0xFF);
    args[1] = val_int((uint64_t)-1);
    args[2] = val_int(0x1234);
    args[3] = val_int((uint64_t)-2);
    args[4] = val_int(0x80000000u);
    args[5] = val_int((uint64_t)-1);
    args[6] = val_int(0xFFFFFFFFFFFFFFFFULL);
    frame_init(&frame, stack, sizeof(stack));
    CHECK(weft_x64_pack_call(p, args, NULL, 0, &frame, err,
                             sizeof(err)) == WEFT_OK);
    CHECK(frame.iregs[0] == 0x00000000000000FFULL);
    CHECK(frame.iregs[1] == 0x00000000FFFFFFFFULL);
    CHECK(frame.iregs[2] == 0x0000000000001234ULL);
    CHECK(frame.iregs[3] == 0x00000000FFFFFFFEULL);
    CHECK(frame.iregs[4] == 0x0000000080000000ULL);
    CHECK(frame.iregs[5] == 0x00000000FFFFFFFFULL);
    CHECK(frame.iregs[0] == (uint64_t)0xFF); /* sanity */
    weft_sig_free(p);

    /* l is the 7th arg -> stack slot 0 carries full 64-bit value. */
    CHECK(parse_ok("vFiiiiiil", &p) == WEFT_OK);
    for (i = 0; i < 6; i++)
        args[i] = val_int((uint64_t)i);
    args[6] = val_int(0x1122334455667788ULL);
    frame_init(&frame, stack, sizeof(stack));
    CHECK(weft_x64_pack_call(p, args, NULL, 0, &frame, err,
                             sizeof(err)) == WEFT_OK);
    CHECK(frame.iregs[5] == 5);
    CHECK(frame.stack_used == 8);
    CHECK(read_le64(stack) == 0x1122334455667788ULL);
    weft_sig_free(p);
}

static void test_pack_float_registers_and_stack(void)
{
    unsigned char stack[256];
    weft_x64_call_frame frame;
    weft_sig_parsed *p = NULL;
    weft_abi_value args[10];
    char err[256];
    int i;

    /* 10 doubles: first 8 xmm, 9th/10th stack. */
    CHECK(parse_ok("dFdddddddddd", &p) == WEFT_OK);
    for (i = 0; i < 10; i++)
        args[i] = val_f64((double)(i + 1));
    frame_init(&frame, stack, sizeof(stack));
    CHECK(weft_x64_pack_call(p, args, NULL, 0, &frame, err,
                             sizeof(err)) == WEFT_OK);
    for (i = 0; i < 8; i++) {
        CHECK(frame.xmm[i][0] == f64_bits((double)(i + 1)));
        CHECK(frame.xmm[i][1] == 0);
    }
    CHECK(frame.sse_regs_used == 8);
    CHECK(frame.stack_used == 16);
    CHECK(read_le64(stack + 0) == f64_bits(9.0));
    CHECK(read_le64(stack + 8) == f64_bits(10.0));
    for (i = 0; i < 6; i++)
        CHECK(frame.iregs[i] == 0);
    weft_sig_free(p);

    /* 9 floats: one stack float in 8-byte slot, upper padding zero. */
    CHECK(parse_ok("fFfffffffff", &p) == WEFT_OK);
    for (i = 0; i < 9; i++)
        args[i] = val_f32((float)(i + 1) + 0.5f);
    frame_init(&frame, stack, sizeof(stack));
    CHECK(weft_x64_pack_call(p, args, NULL, 0, &frame, err,
                             sizeof(err)) == WEFT_OK);
    for (i = 0; i < 8; i++) {
        CHECK((uint32_t)frame.xmm[i][0] == f32_bits((float)(i + 1) + 0.5f));
        CHECK((frame.xmm[i][0] >> 32) == 0);
    }
    CHECK(frame.stack_used == 8);
    CHECK((uint32_t)read_le64(stack) == f32_bits(9.5f));
    CHECK((read_le64(stack) >> 32) == 0);
    weft_sig_free(p);

    /* Mixed int/float args use independent register banks. */
    CHECK(parse_ok("vFldfd", &p) == WEFT_OK);
    args[0] = val_int(0x1122334455667788ULL);
    args[1] = val_f64(1.5);
    args[2] = val_f32(2.5f);
    args[3] = val_f64(3.5);
    frame_init(&frame, stack, sizeof(stack));
    CHECK(weft_x64_pack_call(p, args, NULL, 0, &frame, err,
                             sizeof(err)) == WEFT_OK);
    CHECK(frame.iregs[0] == 0x1122334455667788ULL);
    CHECK(frame.iregs[1] == 0);
    CHECK(frame.xmm[0][0] == f64_bits(1.5));
    CHECK((uint32_t)frame.xmm[1][0] == f32_bits(2.5f));
    CHECK(frame.xmm[2][0] == f64_bits(3.5));
    CHECK(frame.sse_regs_used == 3);
    CHECK(frame.stack_used == 0);
    weft_sig_free(p);
}

static void test_pack_variadic_al(void)
{
    unsigned char stack[128];
    weft_x64_call_frame frame;
    weft_sig_parsed *p = NULL;
    weft_abi_value args[4];
    char err[128];

    CHECK(parse_ok("iFifV", &p) == WEFT_OK);
    args[0] = val_int(7);
    args[1] = val_f32(1.25f);
    frame_init(&frame, stack, sizeof(stack));
    CHECK(weft_x64_pack_call(p, args, NULL, 0, &frame, err,
                             sizeof(err)) == WEFT_OK);
    CHECK(p->is_variadic == 1);
    CHECK(frame.sse_regs_used == 1);
    CHECK((frame.rax & 0xFF) == 1);
    CHECK(frame.iregs[0] == 7);
    CHECK((uint32_t)frame.xmm[0][0] == f32_bits(1.25f));
    weft_sig_free(p);

    CHECK(parse_ok("iFdfV", &p) == WEFT_OK);
    args[0] = val_f64(1.0);
    args[1] = val_f32(2.0f);
    frame_init(&frame, stack, sizeof(stack));
    CHECK(weft_x64_pack_call(p, args, NULL, 0, &frame, err,
                             sizeof(err)) == WEFT_OK);
    CHECK(frame.sse_regs_used == 2);
    CHECK((frame.rax & 0xFF) == 2);
    weft_sig_free(p);

    CHECK(parse_ok("iFiV", &p) == WEFT_OK);
    args[0] = val_int(3);
    frame_init(&frame, stack, sizeof(stack));
    CHECK(weft_x64_pack_call(p, args, NULL, 0, &frame, err,
                             sizeof(err)) == WEFT_OK);
    CHECK(frame.sse_regs_used == 0);
    CHECK((frame.rax & 0xFF) == 0);
    weft_sig_free(p);
}

static void test_pack_structs_mixed_and_overflow(void)
{
    unsigned char stack[256];
    weft_x64_call_frame frame;
    weft_sig_parsed *p = NULL;
    weft_abi_value args[10];
    char err[256];

    /* 8-byte struct H{ii} goes in one integer register. */
    {
        struct { int a, b; } s = { 0x11223344, 0x55667788 };
        CHECK(parse_ok("vFH{ii}", &p) == WEFT_OK);
        args[0] = val_mem(&s, sizeof(s));
        frame_init(&frame, stack, sizeof(stack));
        CHECK(weft_x64_pack_call(p, args, NULL, 0, &frame, err,
                                 sizeof(err)) == WEFT_OK);
        CHECK(frame.iregs[0] == 0x5566778811223344ULL);
        CHECK(frame.sse_regs_used == 0);
        weft_sig_free(p);
    }

    /* 12-byte struct H{iii}: two integer registers (rdi, rsi). */
    {
        struct { int a, b, c; } s = { 1, 2, 3 };
        CHECK(parse_ok("vFH{iii}", &p) == WEFT_OK);
        args[0] = val_mem(&s, sizeof(s));
        frame_init(&frame, stack, sizeof(stack));
        CHECK(weft_x64_pack_call(p, args, NULL, 0, &frame, err,
                                 sizeof(err)) == WEFT_OK);
        CHECK(frame.iregs[0] == 0x0000000200000001ULL);
        CHECK(frame.iregs[1] == 0x0000000000000003ULL);
        CHECK(frame.sse_regs_used == 0);
        weft_sig_free(p);
    }

    /* 16-byte struct H{dd}: xmm0, xmm1. */
    {
        struct { double a, b; } s = { 1.5, 2.5 };
        CHECK(parse_ok("vFH{dd}", &p) == WEFT_OK);
        args[0] = val_mem(&s, sizeof(s));
        frame_init(&frame, stack, sizeof(stack));
        CHECK(weft_x64_pack_call(p, args, NULL, 0, &frame, err,
                                 sizeof(err)) == WEFT_OK);
        CHECK(frame.xmm[0][0] == f64_bits(1.5));
        CHECK(frame.xmm[1][0] == f64_bits(2.5));
        CHECK(frame.iregs[0] == 0);
        CHECK(frame.sse_regs_used == 2);
        weft_sig_free(p);
    }

    /* Mixed structs matching zig golden:
     * H{di}: eightbyte0 SSE -> xmm0, eightbyte1 INTEGER -> rdi.
     * H{id}: eightbyte0 INTEGER -> rdi, eightbyte1 SSE -> xmm0. */
    {
        struct { double d; int i; } sdi;
        struct { int i; double d; } sid;
        memset(&sdi, 0, sizeof(sdi));
        memset(&sid, 0, sizeof(sid));
        sdi.d = 1.5;
        sdi.i = 7;
        sid.i = 7;
        sid.d = 1.5;

        CHECK(parse_ok("vFH{di}", &p) == WEFT_OK);
        args[0] = val_mem(&sdi, sizeof(sdi));
        frame_init(&frame, stack, sizeof(stack));
        CHECK(weft_x64_pack_call(p, args, NULL, 0, &frame, err,
                                 sizeof(err)) == WEFT_OK);
        CHECK(frame.xmm[0][0] == f64_bits(1.5));
        CHECK(frame.iregs[0] == 7);
        CHECK(frame.sse_regs_used == 1);
        weft_sig_free(p);

        CHECK(parse_ok("vFH{id}", &p) == WEFT_OK);
        args[0] = val_mem(&sid, sizeof(sid));
        frame_init(&frame, stack, sizeof(stack));
        CHECK(weft_x64_pack_call(p, args, NULL, 0, &frame, err,
                                 sizeof(err)) == WEFT_OK);
        CHECK(frame.xmm[0][0] == f64_bits(1.5));
        CHECK(frame.iregs[0] == 7);
        CHECK((frame.iregs[0] >> 32) == 0);
        CHECK(frame.sse_regs_used == 1);
        weft_sig_free(p);
    }

    /* Mixed struct needs both banks; if one bank is exhausted the whole
     * argument goes to the stack without consuming the other bank. */
    {
        struct { double d; int i; } s1;
        struct { double d; int i; } s2;
        int i;
        memset(&s1, 0, sizeof(s1));
        memset(&s2, 0, sizeof(s2));
        s1.d = 1.5;
        s1.i = 11;
        s2.d = 2.5;
        s2.i = 22;

        CHECK(parse_ok("vFiiiiiH{di}H{di}", &p) == WEFT_OK);
        for (i = 0; i < 5; i++)
            args[i] = val_int((uint64_t)(10 + i));
        args[5] = val_mem(&s1, sizeof(s1));
        args[6] = val_mem(&s2, sizeof(s2));
        frame_init(&frame, stack, sizeof(stack));
        CHECK(weft_x64_pack_call(p, args, NULL, 0, &frame, err,
                                 sizeof(err)) == WEFT_OK);
        /* five ints use iregs[0..4]; s1 uses iregs[5] (r9) + xmm0 */
        for (i = 0; i < 5; i++)
            CHECK(frame.iregs[i] == (uint64_t)(10 + i));
        CHECK(frame.iregs[5] == 11);
        CHECK(frame.xmm[0][0] == f64_bits(1.5));
        /* s2: no int regs left, so whole struct on stack; xmm1 untouched */
        CHECK(frame.xmm[1][0] == 0);
        CHECK(frame.xmm[2][0] == 0);
        CHECK(frame.sse_regs_used == 1);
        CHECK(frame.stack_used == 16);
        CHECK(read_le64(stack + 0) == f64_bits(2.5));
        CHECK((uint32_t)read_le64(stack + 8) == 22);
        weft_sig_free(p);
    }

    /* Two int regs needed but only one left -> whole struct on stack. */
    {
        struct { int a, b, c; } s = { 0x11111111, 0x22222222, 0x33333333 };
        int i;
        CHECK(parse_ok("vFiiiiiH{iii}", &p) == WEFT_OK);
        for (i = 0; i < 5; i++)
            args[i] = val_int((uint64_t)(i + 1));
        args[5] = val_mem(&s, sizeof(s));
        frame_init(&frame, stack, sizeof(stack));
        CHECK(weft_x64_pack_call(p, args, NULL, 0, &frame, err,
                                 sizeof(err)) == WEFT_OK);
        CHECK(frame.iregs[5] == 0); /* r9 unused by struct */
        CHECK(frame.stack_used == 16); /* 12 bytes rounded to 8-byte slot */
        CHECK((uint32_t)read_le64(stack + 0) == 0x11111111u);
        CHECK((uint32_t)read_le64(stack + 8) == 0x33333333u);
        weft_sig_free(p);
    }

    /* 24/32/64-byte structs pass entirely in memory, in order. */
    {
        int s24[6] = { 1, 2, 3, 4, 5, 6 };
        double s32[4] = { 1.0, 2.0, 3.0, 4.0 };
        double s64[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
        CHECK(parse_ok("vFH{i6}H{d4}", &p) == WEFT_OK);
        args[0] = val_mem(s24, sizeof(s24));
        args[1] = val_mem(s32, sizeof(s32));
        frame_init(&frame, stack, sizeof(stack));
        CHECK(weft_x64_pack_call(p, args, NULL, 0, &frame, err,
                                 sizeof(err)) == WEFT_OK);
        CHECK(frame.stack_used == 56);
        CHECK(weft_x64_stack_alloc_size(&frame) == 64);
        CHECK((uint32_t)read_le64(stack + 0) == 1);
        CHECK((uint32_t)read_le64(stack + 8) == 3);
        CHECK((uint32_t)read_le64(stack + 16) == 5);
        CHECK(read_le64(stack + 24) == f64_bits(1.0));
        CHECK(read_le64(stack + 48) == f64_bits(4.0));
        weft_sig_free(p);

        CHECK(parse_ok("vFH{d8}", &p) == WEFT_OK);
        args[0] = val_mem(s64, sizeof(s64));
        frame_init(&frame, stack, sizeof(stack));
        CHECK(weft_x64_pack_call(p, args, NULL, 0, &frame, err,
                                 sizeof(err)) == WEFT_OK);
        CHECK(frame.stack_used == 64);
        CHECK(read_le64(stack + 56) == f64_bits(8.0));
        weft_sig_free(p);
    }

    /* 7 ints + 24-byte struct: int slot first, then aligned struct. */
    {
        int s24[6] = { 10, 20, 30, 40, 50, 60 };
        int i;
        CHECK(parse_ok("vFiiiiiiiH{i6}", &p) == WEFT_OK);
        for (i = 0; i < 7; i++)
            args[i] = val_int((uint64_t)(i + 1));
        args[7] = val_mem(s24, sizeof(s24));
        frame_init(&frame, stack, sizeof(stack));
        CHECK(weft_x64_pack_call(p, args, NULL, 0, &frame, err,
                                 sizeof(err)) == WEFT_OK);
        CHECK(frame.stack_used == 32);
        CHECK(read_le64(stack + 0) == 7);
        CHECK((uint32_t)read_le64(stack + 8) == 10);
        CHECK((uint32_t)read_le64(stack + 24) == 50);
        weft_sig_free(p);
    }

    /* Packing errors. */
    {
        struct { int a, b; } s = { 1, 2 };
        CHECK(parse_ok("vFH{ii}", &p) == WEFT_OK);
        args[0] = val_int(123); /* wrong kind for struct */
        frame_init(&frame, stack, sizeof(stack));
        err[0] = '\0';
        CHECK(weft_x64_pack_call(p, args, NULL, 0, &frame, err,
                                 sizeof(err)) < 0);
        CHECK(err[0] != '\0');
        args[0] = val_mem(&s, sizeof(s));
        frame_init(&frame, stack, sizeof(stack));
        CHECK(weft_x64_pack_call(NULL, args, NULL, 0, &frame, err,
                                 sizeof(err)) < 0);
        CHECK(weft_x64_pack_call(p, NULL, NULL, 0, &frame, err,
                                 sizeof(err)) < 0);
        CHECK(weft_x64_pack_call(p, args, NULL, 0, NULL, err,
                                 sizeof(err)) < 0);
        weft_sig_free(p);

        /* Stack buffer too small for the 7th integer argument. */
        {
            int i;
            CHECK(parse_ok("vFiiiiiii", &p) == WEFT_OK);
            for (i = 0; i < 7; i++)
                args[i] = val_int((uint64_t)(i + 1));
            frame_init(&frame, stack, 4);
            err[0] = '\0';
            CHECK(weft_x64_pack_call(p, args, NULL, 0, &frame, err,
                                     sizeof(err)) < 0);
            CHECK(err[0] != '\0');
            weft_sig_free(p);
        }
    }
}

static void test_pack_long_double_and_sret(void)
{
    unsigned char stack[256];
    unsigned char sret[64];
    weft_x64_call_frame frame;
    weft_sig_parsed *p = NULL;
    weft_abi_value args[16];
    char err[256];

    /* Long double argument is passed on stack, 16-byte aligned, and does
     * not consume integer/SSE registers for following args. */
    {
        weft_abi_value vld = val_ld(1.5L);
        CHECK(parse_ok("vFDi", &p) == WEFT_OK);
        args[0] = vld;
        args[1] = val_int(42);
        frame_init(&frame, stack, sizeof(stack));
        CHECK(weft_x64_pack_call(p, args, NULL, 0, &frame, err,
                                 sizeof(err)) == WEFT_OK);
        CHECK(frame.iregs[0] == 42);
        CHECK(frame.sse_regs_used == 0);
        CHECK(frame.stack_used == 16);
        CHECK(memcmp(stack, vld.bytes, 16) == 0);
        weft_sig_free(p);
    }

    /* 8 ints put two stack slots (0,8), then long double aligns to 16. */
    {
        int i;
        weft_abi_value vld = val_ld(-2.25L);
        CHECK(parse_ok("vFiiiiiiiiD", &p) == WEFT_OK);
        for (i = 0; i < 8; i++)
            args[i] = val_int((uint64_t)(i + 1));
        args[8] = vld;
        frame_init(&frame, stack, sizeof(stack));
        CHECK(weft_x64_pack_call(p, args, NULL, 0, &frame, err,
                                 sizeof(err)) == WEFT_OK);
        CHECK(frame.stack_used == 32);
        CHECK(read_le64(stack + 0) == 7);
        CHECK(read_le64(stack + 8) == 8);
        CHECK(memcmp(stack + 16, vld.bytes, 16) == 0);
        CHECK(weft_x64_stack_alloc_size(&frame) == 32);
        weft_sig_free(p);
    }

    /* Hidden sret pointer is the first integer argument (rdi). */
    CHECK(parse_ok("H{ddd}Fii", &p) == WEFT_OK);
    args[0] = val_int(11);
    args[1] = val_int(22);
    frame_init(&frame, stack, sizeof(stack));
    err[0] = '\0';
    CHECK(weft_x64_pack_call(p, args, sret, sizeof(sret), &frame, err,
                             sizeof(err)) == WEFT_OK);
    CHECK(frame.sret_used == 1);
    CHECK(frame.sret == sret);
    CHECK(frame.iregs[0] == (uint64_t)(uintptr_t)sret);
    CHECK(frame.iregs[1] == 11);
    CHECK(frame.iregs[2] == 22);
    CHECK(frame.stack_used == 0);
    CHECK(weft_x64_stack_alloc_size(&frame) == 0);
    weft_sig_free(p);

    /* sret consumes an int register, so 6 int args push the 6th to stack. */
    {
        int i;
        CHECK(parse_ok("H{d4}Fiiiiii", &p) == WEFT_OK);
        for (i = 0; i < 6; i++)
            args[i] = val_int((uint64_t)(100 + i));
        frame_init(&frame, stack, sizeof(stack));
        CHECK(weft_x64_pack_call(p, args, sret, sizeof(sret), &frame, err,
                                 sizeof(err)) == WEFT_OK);
        CHECK(frame.iregs[0] == (uint64_t)(uintptr_t)sret);
        for (i = 0; i < 5; i++)
            CHECK(frame.iregs[i + 1] == (uint64_t)(100 + i));
        CHECK(frame.stack_used == 8);
        CHECK(read_le64(stack) == 105);
        weft_sig_free(p);
    }

    /* Missing/too-small sret buffer is an error for MEMORY returns. */
    {
        CHECK(parse_ok("H{d4}Fv", &p) == WEFT_OK);
        args[0] = val_int(0);
        frame_init(&frame, stack, sizeof(stack));
        err[0] = '\0';
        CHECK(weft_x64_pack_call(p, args, NULL, 0, &frame, err,
                                 sizeof(err)) < 0);
        CHECK(err[0] != '\0');
        err[0] = '\0';
        CHECK(weft_x64_pack_call(p, args, sret, 16, &frame, err,
                                 sizeof(err)) < 0);
        CHECK(err[0] != '\0');
        weft_sig_free(p);
    }

    /* Non-memory returns ignore sret. */
    {
        CHECK(parse_ok("iFi", &p) == WEFT_OK);
        args[0] = val_int(5);
        frame_init(&frame, stack, sizeof(stack));
        CHECK(weft_x64_pack_call(p, args, NULL, 0, &frame, err,
                                 sizeof(err)) == WEFT_OK);
        CHECK(frame.sret_used == 0);
        CHECK(frame.iregs[0] == 5);
        weft_sig_free(p);
    }
}

/* ---- return unpacking tests ---- */

static void test_unpack_scalar_returns(void)
{
    weft_x64_call_frame frame;
    weft_sig_parsed *p = NULL;
    weft_abi_value out;
    char err[256];

    /* Signed int32 sign-extends from low 32 bits. */
    CHECK(parse_ok("iFv", &p) == WEFT_OK);
    memset(&frame, 0, sizeof(frame));
    frame.rax = 0xDEADBEEF80000001ULL;
    CHECK(weft_x64_unpack_return(&p->ret, &frame, &out, err,
                                 sizeof(err)) == WEFT_OK);
    CHECK(out.kind == WEFT_ABI_VALUE_INT);
    CHECK(out.u64 == 0xFFFFFFFF80000001ULL);
    weft_sig_free(p);

    /* Unsigned int32 keeps low 32 bits zero-extended. */
    CHECK(parse_ok("IFv", &p) == WEFT_OK);
    memset(&frame, 0, sizeof(frame));
    frame.rax = 0xDEADBEEF80000001ULL;
    CHECK(weft_x64_unpack_return(&p->ret, &frame, &out, err,
                                 sizeof(err)) == WEFT_OK);
    CHECK(out.u64 == 0x0000000080000001ULL);
    weft_sig_free(p);

    /* int8 / uint8 / int16 / uint16 extension rules. */
    CHECK(parse_ok("bFv", &p) == WEFT_OK);
    memset(&frame, 0, sizeof(frame));
    frame.rax = 0xDEADBEEF12345680ULL;
    CHECK(weft_x64_unpack_return(&p->ret, &frame, &out, err,
                                 sizeof(err)) == WEFT_OK);
    CHECK(out.u64 == 0xFFFFFFFFFFFFFF80ULL);
    weft_sig_free(p);

    CHECK(parse_ok("BFv", &p) == WEFT_OK);
    memset(&frame, 0, sizeof(frame));
    frame.rax = 0xDEADBEEF123456FFULL;
    CHECK(weft_x64_unpack_return(&p->ret, &frame, &out, err,
                                 sizeof(err)) == WEFT_OK);
    CHECK(out.u64 == 0x00000000000000FFULL);
    weft_sig_free(p);

    CHECK(parse_ok("sFv", &p) == WEFT_OK);
    memset(&frame, 0, sizeof(frame));
    frame.rax = 0xDEADBEEF12348000ULL;
    CHECK(weft_x64_unpack_return(&p->ret, &frame, &out, err,
                                 sizeof(err)) == WEFT_OK);
    CHECK(out.u64 == 0xFFFFFFFFFFFF8000ULL);
    weft_sig_free(p);

    CHECK(parse_ok("SFv", &p) == WEFT_OK);
    memset(&frame, 0, sizeof(frame));
    frame.rax = 0xDEADBEEF12348000ULL;
    CHECK(weft_x64_unpack_return(&p->ret, &frame, &out, err,
                                 sizeof(err)) == WEFT_OK);
    CHECK(out.u64 == 0x0000000000008000ULL);
    weft_sig_free(p);

    CHECK(parse_ok("lFv", &p) == WEFT_OK);
    memset(&frame, 0, sizeof(frame));
    frame.rax = 0x8000000000000000ULL;
    CHECK(weft_x64_unpack_return(&p->ret, &frame, &out, err,
                                 sizeof(err)) == WEFT_OK);
    CHECK(out.u64 == 0x8000000000000000ULL);
    weft_sig_free(p);

    CHECK(parse_ok("pFv", &p) == WEFT_OK);
    memset(&frame, 0, sizeof(frame));
    frame.rax = 0x7FFF123456789ABCULL;
    CHECK(weft_x64_unpack_return(&p->ret, &frame, &out, err,
                                 sizeof(err)) == WEFT_OK);
    CHECK(out.u64 == 0x7FFF123456789ABCULL);
    weft_sig_free(p);

    /* Void. */
    CHECK(parse_ok("vFv", &p) == WEFT_OK);
    memset(&frame, 0, sizeof(frame));
    CHECK(weft_x64_unpack_return(&p->ret, &frame, &out, err,
                                 sizeof(err)) == WEFT_OK);
    CHECK(out.kind == WEFT_ABI_VALUE_VOID);
    weft_sig_free(p);
}

static void test_unpack_float_and_long_double_returns(void)
{
    weft_x64_call_frame frame;
    weft_sig_parsed *p = NULL;
    weft_abi_value out;
    char err[256];

    CHECK(parse_ok("fFv", &p) == WEFT_OK);
    memset(&frame, 0, sizeof(frame));
    frame.xmm_ret[0][0] = 0xDEADBEEF00000000ULL | f32_bits(3.5f);
    CHECK(weft_x64_unpack_return(&p->ret, &frame, &out, err,
                                 sizeof(err)) == WEFT_OK);
    CHECK(out.kind == WEFT_ABI_VALUE_F32);
    CHECK((uint32_t)out.u64 == f32_bits(3.5f));
    CHECK(bits_f32((uint32_t)out.u64) == 3.5f);
    weft_sig_free(p);

    CHECK(parse_ok("dFv", &p) == WEFT_OK);
    memset(&frame, 0, sizeof(frame));
    frame.xmm_ret[0][0] = f64_bits(2.25);
    CHECK(weft_x64_unpack_return(&p->ret, &frame, &out, err,
                                 sizeof(err)) == WEFT_OK);
    CHECK(out.kind == WEFT_ABI_VALUE_F64);
    CHECK(out.u64 == f64_bits(2.25));
    CHECK(bits_f64(out.u64) == 2.25);
    weft_sig_free(p);

    CHECK(parse_ok("DFv", &p) == WEFT_OK);
    memset(&frame, 0, sizeof(frame));
    {
        weft_abi_value expected = val_ld(1.5L);
        unsigned char bin[16];
        long double ld;
        memcpy(frame.x87_ret, expected.bytes, 16);
        CHECK(weft_x64_unpack_return(&p->ret, &frame, &out, err,
                                     sizeof(err)) == WEFT_OK);
        CHECK(out.kind == WEFT_ABI_VALUE_LONG_DOUBLE);
        CHECK(memcmp(out.bytes, expected.bytes, 16) == 0);
        CHECK(weft_long_double_x87_to_binary128(out.bytes, bin, err,
                                                sizeof(err)) == WEFT_OK);
        memcpy(&ld, bin, 16);
        CHECK(ld == 1.5L);
    }
    weft_sig_free(p);
}

static void test_unpack_aggregate_returns(void)
{
    weft_x64_call_frame frame;
    weft_sig_parsed *p = NULL;
    weft_abi_value out;
    char err[256];
    unsigned char sret[64];

    /* H{di}: xmm0 for eightbyte0, rax for eightbyte1. */
    CHECK(parse_ok("H{di}Fv", &p) == WEFT_OK);
    memset(&frame, 0, sizeof(frame));
    frame.xmm_ret[0][0] = f64_bits(1.5);
    frame.rax = 0xDEADBEEF00000007ULL;
    CHECK(weft_x64_unpack_return(&p->ret, &frame, &out, err,
                                 sizeof(err)) == WEFT_OK);
    CHECK(out.kind == WEFT_ABI_VALUE_MEMORY);
    CHECK(out.size == 16);
    CHECK(read_le64(out.bytes + 0) == f64_bits(1.5));
    CHECK((uint32_t)read_le64(out.bytes + 8) == 7);
    weft_sig_free(p);

    /* H{id}: rax for eightbyte0, xmm0 for eightbyte1. */
    CHECK(parse_ok("H{id}Fv", &p) == WEFT_OK);
    memset(&frame, 0, sizeof(frame));
    frame.rax = 0x0000000000000007ULL;
    frame.xmm_ret[0][0] = f64_bits(1.5);
    CHECK(weft_x64_unpack_return(&p->ret, &frame, &out, err,
                                 sizeof(err)) == WEFT_OK);
    CHECK(out.kind == WEFT_ABI_VALUE_MEMORY);
    CHECK(out.size == 16);
    CHECK((uint32_t)read_le64(out.bytes + 0) == 7);
    CHECK((uint32_t)read_le64(out.bytes + 4) == 0);
    CHECK(read_le64(out.bytes + 8) == f64_bits(1.5));
    weft_sig_free(p);

    /* H{ii}: rax only. */
    CHECK(parse_ok("H{ii}Fv", &p) == WEFT_OK);
    memset(&frame, 0, sizeof(frame));
    frame.rax = 0x0000000200000001ULL;
    CHECK(weft_x64_unpack_return(&p->ret, &frame, &out, err,
                                 sizeof(err)) == WEFT_OK);
    CHECK(out.size == 8);
    CHECK((uint32_t)read_le64(out.bytes + 0) == 1);
    CHECK((uint32_t)read_le64(out.bytes + 4) == 2);
    weft_sig_free(p);

    /* H{iii}: rax first eightbyte, rdx second (matches zig golden). */
    CHECK(parse_ok("H{iii}Fv", &p) == WEFT_OK);
    memset(&frame, 0, sizeof(frame));
    frame.rax = 0x0000000200000001ULL;
    frame.rdx = 0xFFFFFFFF00000003ULL;
    CHECK(weft_x64_unpack_return(&p->ret, &frame, &out, err,
                                 sizeof(err)) == WEFT_OK);
    CHECK(out.size == 12);
    CHECK((uint32_t)read_le64(out.bytes + 0) == 1);
    CHECK((uint32_t)read_le64(out.bytes + 4) == 2);
    CHECK((uint32_t)read_le64(out.bytes + 8) == 3);
    weft_sig_free(p);

    /* H{dd}: xmm0 + xmm1. */
    CHECK(parse_ok("H{dd}Fv", &p) == WEFT_OK);
    memset(&frame, 0, sizeof(frame));
    frame.xmm_ret[0][0] = f64_bits(1.5);
    frame.xmm_ret[1][0] = f64_bits(2.5);
    CHECK(weft_x64_unpack_return(&p->ret, &frame, &out, err,
                                 sizeof(err)) == WEFT_OK);
    CHECK(out.size == 16);
    CHECK(read_le64(out.bytes + 0) == f64_bits(1.5));
    CHECK(read_le64(out.bytes + 8) == f64_bits(2.5));
    weft_sig_free(p);

    /* H{if}: merged INTEGER eightbyte uses rax (int in low32, float high32). */
    CHECK(parse_ok("H{if}Fv", &p) == WEFT_OK);
    memset(&frame, 0, sizeof(frame));
    frame.rax = ((uint64_t)f32_bits(2.5f) << 32) | 0x12345678u;
    CHECK(weft_x64_unpack_return(&p->ret, &frame, &out, err,
                                 sizeof(err)) == WEFT_OK);
    CHECK(out.size == 8);
    CHECK((uint32_t)read_le64(out.bytes + 0) == 0x12345678u);
    CHECK((uint32_t)read_le64(out.bytes + 4) == f32_bits(2.5f));
    weft_sig_free(p);

    /* >16B return uses hidden sret memory; unpack points at frame->sret. */
    CHECK(parse_ok("H{d8}Fv", &p) == WEFT_OK);
    memset(&frame, 0, sizeof(frame));
    memset(sret, 0, sizeof(sret));
    {
        int k;
        for (k = 0; k < 8; k++) {
            uint64_t bits = f64_bits((double)(k + 1));
            memcpy(sret + k * 8, &bits, 8);
        }
    }
    frame.sret = sret;
    frame.sret_size = sizeof(sret);
    frame.sret_used = 1;
    CHECK(weft_x64_unpack_return(&p->ret, &frame, &out, err,
                                 sizeof(err)) == WEFT_OK);
    CHECK(out.kind == WEFT_ABI_VALUE_MEMORY);
    CHECK(out.size == 64);
    CHECK(out.ptr == sret);
    CHECK(memcmp(out.ptr, sret, 64) == 0);
    /* Missing sret is an error. */
    memset(&frame, 0, sizeof(frame));
    err[0] = '\0';
    CHECK(weft_x64_unpack_return(&p->ret, &frame, &out, err,
                                 sizeof(err)) < 0);
    CHECK(err[0] != '\0');
    weft_sig_free(p);

    /* 24B memory return. */
    CHECK(parse_ok("H{i6}Fv", &p) == WEFT_OK);
    memset(&frame, 0, sizeof(frame));
    memset(sret, 0, sizeof(sret));
    {
        int k;
        for (k = 0; k < 6; k++) {
            uint32_t v = (uint32_t)(k + 10);
            memcpy(sret + k * 4, &v, 4);
        }
    }
    frame.sret = sret;
    frame.sret_size = 24;
    frame.sret_used = 1;
    CHECK(weft_x64_unpack_return(&p->ret, &frame, &out, err,
                                 sizeof(err)) == WEFT_OK);
    CHECK(out.size == 24 && out.ptr == sret);
    weft_sig_free(p);

    /* Empty struct return: no registers, no sret required. */
    {
        weft_sig_type empty;
        memset(&empty, 0, sizeof(empty));
        empty.kind = WEFT_SIG_STRUCT;
        empty.array_count = 1;
        memset(&frame, 0, sizeof(frame));
        CHECK(weft_x64_unpack_return(&empty, &frame, &out, err,
                                     sizeof(err)) == WEFT_OK);
        CHECK(out.kind == WEFT_ABI_VALUE_MEMORY);
        CHECK(out.size == 0);
        CHECK(out.ptr == NULL);
    }

    /* Error paths. */
    CHECK(parse_ok("iFv", &p) == WEFT_OK);
    err[0] = '\0';
    CHECK(weft_x64_unpack_return(NULL, &frame, &out, err,
                                 sizeof(err)) < 0);
    CHECK(err[0] != '\0');
    CHECK(weft_x64_unpack_return(&p->ret, NULL, &out, err,
                                 sizeof(err)) < 0);
    CHECK(weft_x64_unpack_return(&p->ret, &frame, NULL, err,
                                 sizeof(err)) < 0);
    weft_sig_free(p);
}

int main(void)
{
    test_classify_primitive();
    test_classify_aggregates();
    test_classify_layout_bitfields();
    test_pack_integer_registers_and_stack();
    test_pack_float_registers_and_stack();
    test_pack_variadic_al();
    test_pack_structs_mixed_and_overflow();
    test_pack_long_double_and_sret();
    test_unpack_scalar_returns();
    test_unpack_float_and_long_double_returns();
    test_unpack_aggregate_returns();

    printf("abi_classify tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
