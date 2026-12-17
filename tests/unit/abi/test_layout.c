/* Unit tests for Weft x86_64 SysV layout, bitfields, packed/alignment
 * attributes and long double (x87 extended <-> IEEE binary128) conversion.
 * Task 3.2 (TDD).
 */
#include <float.h>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

static weft_sig_type mk_type(weft_sig_kind kind, unsigned array_count)
{
    weft_sig_type t;
    memset(&t, 0, sizeof(t));
    t.kind = kind;
    t.array_count = array_count == 0 ? 1 : array_count;
    return t;
}

static int parse_sig_ok(const char *sig, weft_sig_parsed **out)
{
    char err[256];
    int rc;
    err[0] = '\0';
    *out = NULL;
    rc = weft_sig_parse(sig, out, err, sizeof(err));
    if (rc != WEFT_OK) {
        g_fail++;
        fprintf(stderr, "FAIL parse_sig_ok(\"%s\") rc=%d err=\"%s\"\n",
                sig, rc, err);
    }
    return rc;
}

static int check_type_sig(const char *sig, size_t exp_size, size_t exp_align,
                          int exp_agg)
{
    char full[512];
    char err[256];
    weft_sig_parsed *p = NULL;
    weft_abi_type_info info;
    int rc, ok = 1;

    snprintf(full, sizeof(full), "vF%s", sig);
    if (parse_sig_ok(full, &p) != WEFT_OK)
        return 0;
    memset(&info, 0x5a, sizeof(info));
    err[0] = '\0';
    rc = weft_abi_layout_type(&p->args[0], &info, err, sizeof(err));
    if (rc != WEFT_OK) {
        g_fail++;
        fprintf(stderr, "FAIL layout_type(\"%s\") rc=%d err=\"%s\"\n",
                sig, rc, err);
        ok = 0;
    } else {
        if (info.size != exp_size || info.align != exp_align ||
            info.is_aggregate != exp_agg) {
            g_fail++;
            fprintf(stderr,
                    "FAIL layout(\"%s\") got size=%zu align=%zu agg=%d, "
                    "want size=%zu align=%zu agg=%d\n",
                    sig, info.size, info.align, info.is_aggregate,
                    exp_size, exp_align, exp_agg);
            ok = 0;
        } else {
            g_pass++;
        }
    }
    weft_sig_free(p);
    return ok;
}

static void test_basic_types(void)
{
    static const struct {
        weft_sig_kind kind;
        size_t size, align;
    } cases[] = {
        { WEFT_SIG_VOID, 0, 1 },
        { WEFT_SIG_U8, 1, 1 },
        { WEFT_SIG_I8, 1, 1 },
        { WEFT_SIG_U16, 2, 2 },
        { WEFT_SIG_I16, 2, 2 },
        { WEFT_SIG_U32, 4, 4 },
        { WEFT_SIG_I32, 4, 4 },
        { WEFT_SIG_U64, 8, 8 },
        { WEFT_SIG_I64, 8, 8 },
        { WEFT_SIG_PTR, 8, 8 },
        { WEFT_SIG_F32, 4, 4 },
        { WEFT_SIG_F64, 8, 8 },
        { WEFT_SIG_LONG_DOUBLE, 16, 16 },
        { WEFT_SIG_VA_LIST, 24, 8 },
    };
    size_t i;

    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        weft_sig_type t = mk_type(cases[i].kind, 1);
        weft_abi_type_info info;
        char err[128];
        int rc;

        memset(&info, 0, sizeof(info));
        err[0] = '\0';
        rc = weft_abi_layout_type(&t, &info, err, sizeof(err));
        CHECK(rc == WEFT_OK);
        CHECK(info.size == cases[i].size);
        CHECK(info.align == cases[i].align);
        CHECK(info.is_aggregate == 0);
    }

    /* Arrays/repetition scale size, preserve element alignment. */
    {
        weft_sig_type t = mk_type(WEFT_SIG_I32, 3);
        weft_abi_type_info info;
        char err[128];
        CHECK(weft_abi_layout_type(&t, &info, err, sizeof(err)) == WEFT_OK);
        CHECK(info.size == 12);
        CHECK(info.align == 4);

        t = mk_type(WEFT_SIG_F64, 2);
        CHECK(weft_abi_layout_type(&t, &info, err, sizeof(err)) == WEFT_OK);
        CHECK(info.size == 16);
        CHECK(info.align == 8);

        t = mk_type(WEFT_SIG_LONG_DOUBLE, 2);
        CHECK(weft_abi_layout_type(&t, &info, err, sizeof(err)) == WEFT_OK);
        CHECK(info.size == 32);
        CHECK(info.align == 16);
    }

    /* Error cases. */
    {
        weft_abi_type_info info;
        char err[128];
        weft_sig_type t = mk_type(WEFT_SIG_I32, 1);
        weft_sig_type bad;

        err[0] = '\0';
        CHECK(weft_abi_layout_type(NULL, &info, err, sizeof(err)) < 0);
        CHECK(err[0] != '\0');
        CHECK(weft_abi_layout_type(&t, NULL, err, sizeof(err)) < 0);
        /* NULL errbuf is tolerated. */
        CHECK(weft_abi_layout_type(NULL, &info, NULL, 0) < 0);

        bad = mk_type(WEFT_SIG_VAARGS, 1);
        CHECK(weft_abi_layout_type(&bad, &info, err, sizeof(err)) ==
              WEFT_ERR_UNSUPPORTED);

        /* Nested repetition overflows size_t. */
        {
            weft_sig_field fld;
            weft_sig_type inner;
            memset(&fld, 0, sizeof(fld));
            fld.type = mk_type(WEFT_SIG_I64, 0xFFFFFFFFu);
            memset(&inner, 0, sizeof(inner));
            inner.kind = WEFT_SIG_STRUCT;
            inner.array_count = 0xFFFFFFFFu;
            inner.fields = &fld;
            inner.field_count = 1;
            err[0] = '\0';
            CHECK(weft_abi_layout_type(&inner, &info, err, sizeof(err)) < 0);
            CHECK(err[0] != '\0');
        }

        bad = mk_type(WEFT_SIG_I32, 1);
        bad.array_count = 0;
        CHECK(weft_abi_layout_type(&bad, &info, err, sizeof(err)) < 0);
    }
}

/* Native golden structs (host is LP64 SysV-like, same rules as x86_64). */
struct host8 { int a, b; };
struct host12 { int a, b, c; };
struct host16 { double a, b; };
struct host24 { double a, b, c; };
struct host32 { double a, b, c, d; };
struct host64 { double a[8]; };
struct host_nested { int a; struct { int b; } inner; };
struct host_arr { int a[2]; };
struct host_tail { int8_t b; uint16_t s; };
struct host_pad { int a; int8_t b; };

static void test_struct_layouts(void)
{
    /* Basic sizes. */
    CHECK(check_type_sig("H{ii}", sizeof(struct host8), 4, 1));
    CHECK(check_type_sig("H{iii}", sizeof(struct host12), 4, 1));
    CHECK(check_type_sig("H{dd}", sizeof(struct host16), 8, 1));
    CHECK(check_type_sig("H{ll}", sizeof(struct host16), 8, 1));
    CHECK(check_type_sig("H{ddd}", sizeof(struct host24), 8, 1));
    CHECK(check_type_sig("H{dddd}", sizeof(struct host32), 8, 1));
    CHECK(check_type_sig("H{d8}", sizeof(struct host64), 8, 1));
    CHECK(check_type_sig("H{iH{i}}", sizeof(struct host_nested), 4, 1));
    CHECK(check_type_sig("H{i2}", sizeof(struct host_arr), 4, 1));
    CHECK(check_type_sig("H{bS}", sizeof(struct host_tail), 2, 1));
    CHECK(check_type_sig("H{iB}", sizeof(struct host_pad), 4, 1));
    CHECK(check_type_sig("H{H{i}B}", 8, 4, 1)); /* tail padding */
    CHECK(check_type_sig("U{ii}", 4, 4, 1));
    CHECK(check_type_sig("U{di}", 8, 8, 1));
    CHECK(check_type_sig("U{bS}", 2, 2, 1));

    /* Detailed field offsets for H{iH{i}}. */
    {
        weft_sig_parsed *p = NULL;
        weft_abi_struct_layout lay;
        char err[128];
        int rc;

        CHECK(parse_sig_ok("vFH{iH{i}}", &p) == WEFT_OK);
        memset(&lay, 0, sizeof(lay));
        rc = weft_abi_layout_struct(&p->args[0], &lay, err, sizeof(err));
        CHECK(rc == WEFT_OK);
        CHECK(lay.size == sizeof(struct host_nested));
        CHECK(lay.align == 4);
        CHECK(lay.is_union == 0);
        CHECK(lay.packed == 0);
        CHECK(lay.field_count == 2);
        CHECK(lay.fields[0].offset == offsetof(struct host_nested, a));
        CHECK(lay.fields[0].size == 4);
        CHECK(lay.fields[0].align == 4);
        CHECK(lay.fields[0].type != NULL &&
              lay.fields[0].type->kind == WEFT_SIG_I32);
        CHECK(lay.fields[1].offset == 4);
        CHECK(lay.fields[1].size == 4);
        CHECK(lay.fields[1].type != NULL &&
              lay.fields[1].type->kind == WEFT_SIG_STRUCT);
        CHECK(lay.fields[1].type->field_count == 1);

        /* Nested layout query. */
        {
            weft_abi_struct_layout nested;
            memset(&nested, 0, sizeof(nested));
            CHECK(weft_abi_layout_struct(lay.fields[1].type, &nested, err,
                                         sizeof(err)) == WEFT_OK);
            CHECK(nested.size == 4);
            CHECK(nested.align == 4);
            CHECK(nested.field_count == 1);
            CHECK(nested.fields[0].offset == 0);
            CHECK(nested.fields[0].type != NULL &&
                  nested.fields[0].type->kind == WEFT_SIG_I32);
            weft_abi_struct_layout_free(&nested);
        }
        weft_abi_struct_layout_free(&lay);
        weft_sig_free(p);
    }

    /* Array field H{i2i}. */
    {
        weft_sig_parsed *p = NULL;
        weft_abi_struct_layout lay;
        char err[128];

        CHECK(parse_sig_ok("vFH{i2i}", &p) == WEFT_OK);
        memset(&lay, 0, sizeof(lay));
        CHECK(weft_abi_layout_struct(&p->args[0], &lay, err, sizeof(err)) ==
              WEFT_OK);
        CHECK(lay.size == sizeof(struct host_arr) + 4 /* third int */);
        CHECK(lay.align == 4);
        CHECK(lay.field_count == 2);
        CHECK(lay.fields[0].offset == 0);
        CHECK(lay.fields[0].size == 8);
        CHECK(lay.fields[0].align == 4);
        CHECK(lay.fields[0].type->array_count == 2);
        CHECK(lay.fields[1].offset == 8);
        CHECK(lay.fields[1].size == 4);
        CHECK(lay.fields[1].type->kind == WEFT_SIG_I32);
        weft_abi_struct_layout_free(&lay);
        weft_sig_free(p);
    }

    /* Union fields all at offset 0, size is max field rounded to align. */
    {
        weft_sig_parsed *p = NULL;
        weft_abi_struct_layout lay;
        char err[128];

        CHECK(parse_sig_ok("vFU{di}", &p) == WEFT_OK);
        memset(&lay, 0, sizeof(lay));
        CHECK(weft_abi_layout_struct(&p->args[0], &lay, err, sizeof(err)) ==
              WEFT_OK);
        CHECK(lay.is_union == 1);
        CHECK(lay.size == 8);
        CHECK(lay.align == 8);
        CHECK(lay.field_count == 2);
        CHECK(lay.fields[0].offset == 0);
        CHECK(lay.fields[1].offset == 0);
        CHECK(lay.fields[0].size == 8);
        CHECK(lay.fields[0].align == 8);
        CHECK(lay.fields[1].size == 4);
        weft_abi_struct_layout_free(&lay);
        weft_sig_free(p);
    }

    /* Tail padding offsets for H{H{i}B}: inner struct 4 bytes, then B at 4. */
    {
        weft_sig_parsed *p = NULL;
        weft_abi_struct_layout lay;
        char err[128];

        CHECK(parse_sig_ok("vFH{H{i}B}", &p) == WEFT_OK);
        memset(&lay, 0, sizeof(lay));
        CHECK(weft_abi_layout_struct(&p->args[0], &lay, err, sizeof(err)) ==
              WEFT_OK);
        CHECK(lay.size == 8);
        CHECK(lay.align == 4);
        CHECK(lay.field_count == 2);
        CHECK(lay.fields[0].offset == 0);
        CHECK(lay.fields[0].size == 4);
        CHECK(lay.fields[1].offset == 4);
        CHECK(lay.fields[1].size == 1);
        weft_abi_struct_layout_free(&lay);
        weft_sig_free(p);
    }

    /* layout_struct on non-aggregate must fail cleanly. */
    {
        weft_sig_type t = mk_type(WEFT_SIG_I32, 1);
        weft_abi_struct_layout lay;
        char err[128];
        err[0] = '\0';
        CHECK(weft_abi_layout_struct(&t, &lay, err, sizeof(err)) < 0);
        CHECK(err[0] != '\0');
    }
}

static void test_packed_and_explicit_align(void)
{
    weft_abi_field_desc fields[3];
    weft_abi_desc desc;
    weft_abi_struct_layout lay;
    char err[256];

    memset(fields, 0, sizeof(fields));
    fields[0].type = mk_type(WEFT_SIG_U8, 1); /* char a */
    fields[1].type = mk_type(WEFT_SIG_I32, 1); /* int b */
    fields[2].type = mk_type(WEFT_SIG_U16, 1); /* short c */

    /* Packed: offsets 0,1,5, size 7 align 1. */
    memset(&desc, 0, sizeof(desc));
    desc.packed = 1;
    desc.fields = fields;
    desc.field_count = 3;
    memset(&lay, 0, sizeof(lay));
    err[0] = '\0';
    CHECK(weft_abi_layout_desc(&desc, &lay, err, sizeof(err)) == WEFT_OK);
    CHECK(lay.packed == 1);
    CHECK(lay.size == 7);
    CHECK(lay.align == 1);
    CHECK(lay.field_count == 3);
    CHECK(lay.fields[0].offset == 0);
    CHECK(lay.fields[1].offset == 1);
    CHECK(lay.fields[2].offset == 5);
    CHECK(lay.fields[1].size == 4);
    CHECK(lay.fields[1].align == 1);
    weft_abi_struct_layout_free(&lay);

    /* Non-packed natural layout: offsets 0,4,8 size 12 align 4. */
    desc.packed = 0;
    memset(&lay, 0, sizeof(lay));
    CHECK(weft_abi_layout_desc(&desc, &lay, err, sizeof(err)) == WEFT_OK);
    CHECK(lay.size == 12);
    CHECK(lay.align == 4);
    CHECK(lay.fields[0].offset == 0);
    CHECK(lay.fields[1].offset == 4);
    CHECK(lay.fields[2].offset == 8);
    CHECK(lay.fields[1].align == 4);
    weft_abi_struct_layout_free(&lay);

    /* Explicit alignment pads the whole struct. */
    {
        weft_abi_field_desc one = { mk_type(WEFT_SIG_U8, 1), 0, 0 };
        weft_abi_desc od;
        memset(&od, 0, sizeof(od));
        od.fields = &one;
        od.field_count = 1;
        od.explicit_align = 8;
        memset(&lay, 0, sizeof(lay));
        CHECK(weft_abi_layout_desc(&od, &lay, err, sizeof(err)) == WEFT_OK);
        CHECK(lay.size == 8);
        CHECK(lay.align == 8);
        CHECK(lay.fields[0].offset == 0);
        weft_abi_struct_layout_free(&lay);

        od.explicit_align = 16;
        memset(&lay, 0, sizeof(lay));
        CHECK(weft_abi_layout_desc(&od, &lay, err, sizeof(err)) == WEFT_OK);
        CHECK(lay.size == 16);
        CHECK(lay.align == 16);
        weft_abi_struct_layout_free(&lay);

        /* packed + explicit align: fields packed, whole struct padded. */
        od.packed = 1;
        od.explicit_align = 4;
        od.fields = fields;
        od.field_count = 3;
        memset(&lay, 0, sizeof(lay));
        CHECK(weft_abi_layout_desc(&od, &lay, err, sizeof(err)) == WEFT_OK);
        CHECK(lay.size == 8);
        CHECK(lay.align == 4);
        CHECK(lay.fields[0].offset == 0);
        CHECK(lay.fields[1].offset == 1);
        CHECK(lay.fields[2].offset == 5);
        weft_abi_struct_layout_free(&lay);

        /* Explicit alignment must be a power of two. */
        od.explicit_align = 3;
        err[0] = '\0';
        CHECK(weft_abi_layout_desc(&od, &lay, err, sizeof(err)) < 0);
        CHECK(err[0] != '\0');
    }

    /* Unsupported field types. */
    {
        weft_abi_field_desc bad_field = { mk_type(WEFT_SIG_VOID, 1), 0, 0 };
        weft_abi_desc bd;
        memset(&bd, 0, sizeof(bd));
        bd.fields = &bad_field;
        bd.field_count = 1;
        err[0] = '\0';
        CHECK(weft_abi_layout_desc(&bd, &lay, err, sizeof(err)) ==
              WEFT_ERR_UNSUPPORTED);
        CHECK(err[0] != '\0');
    }
}

static void test_bitfield_layouts(void)
{
    weft_abi_field_desc f[4];
    weft_abi_desc d;
    weft_abi_struct_layout lay;
    char err[256];

    /* A: char c; int b:32; -> size 8 align 4, b at bit 32 / offset 4. */
    memset(f, 0, sizeof(f));
    f[0].type = mk_type(WEFT_SIG_I8, 1);
    f[1].type = mk_type(WEFT_SIG_I32, 1);
    f[1].is_bitfield = 1;
    f[1].bit_width = 32;
    memset(&d, 0, sizeof(d));
    d.fields = f;
    d.field_count = 2;
    memset(&lay, 0, sizeof(lay));
    CHECK(weft_abi_layout_desc(&d, &lay, err, sizeof(err)) == WEFT_OK);
    CHECK(lay.size == 8);
    CHECK(lay.align == 4);
    CHECK(lay.fields[0].offset == 0);
    CHECK(lay.fields[0].is_bitfield == 0);
    CHECK(lay.fields[1].is_bitfield == 1);
    CHECK(lay.fields[1].bit_offset == 32);
    CHECK(lay.fields[1].bit_width == 32);
    CHECK(lay.fields[1].offset == 4);
    CHECK(lay.fields[1].size == 4);
    CHECK(lay.fields[1].storage_offset == 4);
    CHECK(lay.fields[1].storage_size == 4);
    weft_abi_struct_layout_free(&lay);

    /* B: int a:3; char b:5; int c:6; -> a@0, b@3, c@8; size 4 align 4. */
    memset(f, 0, sizeof(f));
    f[0].type = mk_type(WEFT_SIG_I32, 1);
    f[0].is_bitfield = 1;
    f[0].bit_width = 3;
    f[1].type = mk_type(WEFT_SIG_U8, 1);
    f[1].is_bitfield = 1;
    f[1].bit_width = 5;
    f[2].type = mk_type(WEFT_SIG_I32, 1);
    f[2].is_bitfield = 1;
    f[2].bit_width = 6;
    d.field_count = 3;
    memset(&lay, 0, sizeof(lay));
    CHECK(weft_abi_layout_desc(&d, &lay, err, sizeof(err)) == WEFT_OK);
    CHECK(lay.size == 4);
    CHECK(lay.align == 4);
    CHECK(lay.fields[0].bit_offset == 0);
    CHECK(lay.fields[0].bit_width == 3);
    CHECK(lay.fields[0].storage_offset == 0);
    CHECK(lay.fields[0].storage_size == 4);
    CHECK(lay.fields[1].bit_offset == 3);
    CHECK(lay.fields[1].bit_width == 5);
    CHECK(lay.fields[1].storage_offset == 0);
    CHECK(lay.fields[1].storage_size == 1);
    CHECK(lay.fields[2].bit_offset == 8);
    CHECK(lay.fields[2].bit_width == 6);
    CHECK(lay.fields[2].storage_offset == 0);
    CHECK(lay.fields[2].storage_size == 4);
    weft_abi_struct_layout_free(&lay);

    /* C: int a:30; int b:4; -> b crosses 32-bit unit, placed at bit 32. */
    memset(f, 0, sizeof(f));
    f[0].type = mk_type(WEFT_SIG_I32, 1);
    f[0].is_bitfield = 1;
    f[0].bit_width = 30;
    f[1].type = mk_type(WEFT_SIG_I32, 1);
    f[1].is_bitfield = 1;
    f[1].bit_width = 4;
    d.field_count = 2;
    memset(&lay, 0, sizeof(lay));
    CHECK(weft_abi_layout_desc(&d, &lay, err, sizeof(err)) == WEFT_OK);
    CHECK(lay.size == 8);
    CHECK(lay.align == 4);
    CHECK(lay.fields[0].bit_offset == 0);
    CHECK(lay.fields[1].bit_offset == 32);
    CHECK(lay.fields[1].storage_offset == 4);
    weft_abi_struct_layout_free(&lay);

    /* D: char a:4; int :0; char b:4; -> zero-width forces bit 32,
     * struct size 5 align 1 (zero-width does not raise alignment). */
    memset(f, 0, sizeof(f));
    f[0].type = mk_type(WEFT_SIG_I8, 1);
    f[0].is_bitfield = 1;
    f[0].bit_width = 4;
    f[1].type = mk_type(WEFT_SIG_I32, 1);
    f[1].is_bitfield = 1;
    f[1].bit_width = 0;
    f[2].type = mk_type(WEFT_SIG_I8, 1);
    f[2].is_bitfield = 1;
    f[2].bit_width = 4;
    d.field_count = 3;
    memset(&lay, 0, sizeof(lay));
    CHECK(weft_abi_layout_desc(&d, &lay, err, sizeof(err)) == WEFT_OK);
    CHECK(lay.size == 5);
    CHECK(lay.align == 1);
    CHECK(lay.fields[0].bit_offset == 0);
    CHECK(lay.fields[1].is_bitfield == 1);
    CHECK(lay.fields[1].bit_width == 0);
    CHECK(lay.fields[1].bit_offset == 32);
    CHECK(lay.fields[2].bit_offset == 32);
    CHECK(lay.fields[2].offset == 4);
    CHECK(lay.fields[2].size == 1);
    weft_abi_struct_layout_free(&lay);

    /* E: packed char a:4; int b:28; -> b at bit 4, size 4 align 1. */
    memset(f, 0, sizeof(f));
    f[0].type = mk_type(WEFT_SIG_I8, 1);
    f[0].is_bitfield = 1;
    f[0].bit_width = 4;
    f[1].type = mk_type(WEFT_SIG_I32, 1);
    f[1].is_bitfield = 1;
    f[1].bit_width = 28;
    d.field_count = 2;
    d.packed = 1;
    memset(&lay, 0, sizeof(lay));
    CHECK(weft_abi_layout_desc(&d, &lay, err, sizeof(err)) == WEFT_OK);
    CHECK(lay.size == 4);
    CHECK(lay.align == 1);
    CHECK(lay.fields[0].bit_offset == 0);
    CHECK(lay.fields[1].bit_offset == 4);
    CHECK(lay.fields[1].bit_width == 28);
    CHECK(lay.fields[1].offset == 0);
    CHECK(lay.fields[1].size == 4);
    CHECK(lay.fields[1].storage_offset == 0);
    CHECK(lay.fields[1].storage_size == 4);
    weft_abi_struct_layout_free(&lay);

    /* F: non-packed char a:4; int b:28; -> b fits in same 32-bit unit @4. */
    d.packed = 0;
    memset(&lay, 0, sizeof(lay));
    CHECK(weft_abi_layout_desc(&d, &lay, err, sizeof(err)) == WEFT_OK);
    CHECK(lay.size == 4);
    CHECK(lay.align == 4);
    CHECK(lay.fields[0].bit_offset == 0);
    CHECK(lay.fields[1].bit_offset == 4);
    CHECK(lay.fields[1].storage_offset == 0);
    CHECK(lay.fields[1].storage_size == 4);
    weft_abi_struct_layout_free(&lay);

    /* G: char a:4; unsigned short b:12; -> b @bit4 spans 2 bytes. */
    memset(f, 0, sizeof(f));
    f[0].type = mk_type(WEFT_SIG_I8, 1);
    f[0].is_bitfield = 1;
    f[0].bit_width = 4;
    f[1].type = mk_type(WEFT_SIG_U16, 1);
    f[1].is_bitfield = 1;
    f[1].bit_width = 12;
    d.field_count = 2;
    memset(&lay, 0, sizeof(lay));
    CHECK(weft_abi_layout_desc(&d, &lay, err, sizeof(err)) == WEFT_OK);
    CHECK(lay.size == 2);
    CHECK(lay.align == 2);
    CHECK(lay.fields[1].bit_offset == 4);
    CHECK(lay.fields[1].offset == 0);
    CHECK(lay.fields[1].size == 2);
    CHECK(lay.fields[1].storage_size == 2);
    weft_abi_struct_layout_free(&lay);

    /* H: packed union { unsigned x:3; } -> size 1 align 1 (not unit size 4). */
    memset(f, 0, sizeof(f));
    f[0].type = mk_type(WEFT_SIG_I32, 1);
    f[0].is_bitfield = 1;
    f[0].bit_width = 3;
    memset(&d, 0, sizeof(d));
    d.is_union = 1;
    d.packed = 1;
    d.fields = f;
    d.field_count = 1;
    memset(&lay, 0, sizeof(lay));
    CHECK(weft_abi_layout_desc(&d, &lay, err, sizeof(err)) == WEFT_OK);
    CHECK(lay.size == 1);
    CHECK(lay.align == 1);
    CHECK(lay.is_union == 1);
    CHECK(lay.fields[0].size == 1);
    weft_abi_struct_layout_free(&lay);

    /* I: non-packed union { unsigned x:3; } -> size 4 align 4. */
    d.packed = 0;
    memset(&lay, 0, sizeof(lay));
    CHECK(weft_abi_layout_desc(&d, &lay, err, sizeof(err)) == WEFT_OK);
    CHECK(lay.size == 4);
    CHECK(lay.align == 4);
    weft_abi_struct_layout_free(&lay);

    /* Invalid bitfield cases. */
    memset(f, 0, sizeof(f));
    f[0].type = mk_type(WEFT_SIG_I32, 1);
    f[0].is_bitfield = 1;
    f[0].bit_width = 33; /* wider than underlying type */
    d.field_count = 1;
    d.packed = 0;
    err[0] = '\0';
    CHECK(weft_abi_layout_desc(&d, &lay, err, sizeof(err)) < 0);
    CHECK(err[0] != '\0');

    f[0].type = mk_type(WEFT_SIG_F32, 1);
    f[0].bit_width = 8;
    CHECK(weft_abi_layout_desc(&d, &lay, err, sizeof(err)) ==
          WEFT_ERR_UNSUPPORTED);

    f[0].type = mk_type(WEFT_SIG_I32, 2);
    f[0].bit_width = 8;
    CHECK(weft_abi_layout_desc(&d, &lay, err, sizeof(err)) ==
          WEFT_ERR_UNSUPPORTED);
}

static void test_bitfield_rw(void)
{
    weft_abi_field_desc f[3];
    weft_abi_desc d;
    weft_abi_struct_layout lay;
    unsigned char buf[4];
    char err[256];
    uint64_t val = 0;

    memset(f, 0, sizeof(f));
    f[0].type = mk_type(WEFT_SIG_I32, 1); /* signed 3 bits */
    f[0].is_bitfield = 1;
    f[0].bit_width = 3;
    f[1].type = mk_type(WEFT_SIG_U8, 1);  /* unsigned 5 bits */
    f[1].is_bitfield = 1;
    f[1].bit_width = 5;
    f[2].type = mk_type(WEFT_SIG_I32, 1); /* signed 6 bits */
    f[2].is_bitfield = 1;
    f[2].bit_width = 6;
    memset(&d, 0, sizeof(d));
    d.fields = f;
    d.field_count = 3;
    memset(&lay, 0, sizeof(lay));
    CHECK(weft_abi_layout_desc(&d, &lay, err, sizeof(err)) == WEFT_OK);
    CHECK(lay.size == 4);

    memset(buf, 0, sizeof(buf));
    CHECK(weft_abi_bitfield_write(buf, sizeof(buf), &lay.fields[0],
                                  (uint64_t)(int64_t)-3, err, sizeof(err)) ==
          WEFT_OK);
    CHECK(weft_abi_bitfield_write(buf, sizeof(buf), &lay.fields[1], 21,
                                  err, sizeof(err)) == WEFT_OK);
    CHECK(weft_abi_bitfield_write(buf, sizeof(buf), &lay.fields[2],
                                  (uint64_t)(int64_t)-20, err, sizeof(err)) ==
          WEFT_OK);
    CHECK(weft_abi_bitfield_read(buf, sizeof(buf), &lay.fields[0], &val, err,
                                 sizeof(err)) == WEFT_OK);
    CHECK((int64_t)val == -3);
    CHECK(weft_abi_bitfield_read(buf, sizeof(buf), &lay.fields[1], &val, err,
                                 sizeof(err)) == WEFT_OK);
    CHECK(val == 21);
    CHECK(weft_abi_bitfield_read(buf, sizeof(buf), &lay.fields[2], &val, err,
                                 sizeof(err)) == WEFT_OK);
    CHECK((int64_t)val == -20);

    /* Rewriting one field preserves the others. */
    CHECK(weft_abi_bitfield_write(buf, sizeof(buf), &lay.fields[0], 2, err,
                                  sizeof(err)) == WEFT_OK);
    CHECK(weft_abi_bitfield_read(buf, sizeof(buf), &lay.fields[0], &val, err,
                                 sizeof(err)) == WEFT_OK);
    CHECK((int64_t)val == 2);
    CHECK(weft_abi_bitfield_read(buf, sizeof(buf), &lay.fields[1], &val, err,
                                 sizeof(err)) == WEFT_OK);
    CHECK(val == 21);
    CHECK(weft_abi_bitfield_read(buf, sizeof(buf), &lay.fields[2], &val, err,
                                 sizeof(err)) == WEFT_OK);
    CHECK((int64_t)val == -20);

    /* Values are masked to the field width. */
    CHECK(weft_abi_bitfield_write(buf, sizeof(buf), &lay.fields[1], 0xFF, err,
                                  sizeof(err)) == WEFT_OK);
    CHECK(weft_abi_bitfield_read(buf, sizeof(buf), &lay.fields[1], &val, err,
                                 sizeof(err)) == WEFT_OK);
    CHECK(val == 31);
    CHECK(weft_abi_bitfield_write(buf, sizeof(buf), &lay.fields[2], 0x3F, err,
                                  sizeof(err)) == WEFT_OK);
    CHECK(weft_abi_bitfield_read(buf, sizeof(buf), &lay.fields[2], &val, err,
                                 sizeof(err)) == WEFT_OK);
    CHECK((int64_t)val == -1);

    /* Roundtrip all fields with buffer too small must fail cleanly. */
    err[0] = '\0';
    CHECK(weft_abi_bitfield_read(buf, 1, &lay.fields[2], &val, err,
                                 sizeof(err)) < 0);
    CHECK(err[0] != '\0');
    CHECK(weft_abi_bitfield_write(buf, 1, &lay.fields[2], 1, err,
                                  sizeof(err)) < 0);
    CHECK(weft_abi_bitfield_read(NULL, sizeof(buf), &lay.fields[0], &val, err,
                                 sizeof(err)) < 0);
    CHECK(weft_abi_bitfield_read(buf, sizeof(buf), NULL, &val, err,
                                 sizeof(err)) < 0);
    CHECK(weft_abi_bitfield_read(buf, sizeof(buf), &lay.fields[0], NULL, err,
                                 sizeof(err)) < 0);
    /* Non-bitfield cannot be read via bitfield helper. */
    {
        weft_abi_field_layout nonbf = lay.fields[0];
        nonbf.is_bitfield = 0;
        CHECK(weft_abi_bitfield_read(buf, sizeof(buf), &nonbf, &val, err,
                                     sizeof(err)) < 0);
    }
    weft_abi_struct_layout_free(&lay);

    /* Cross-byte bitfield: char a:4; unsigned short b:12; */
    memset(f, 0, sizeof(f));
    f[0].type = mk_type(WEFT_SIG_U8, 1);
    f[0].is_bitfield = 1;
    f[0].bit_width = 4;
    f[1].type = mk_type(WEFT_SIG_U16, 1);
    f[1].is_bitfield = 1;
    f[1].bit_width = 12;
    d.field_count = 2;
    memset(&lay, 0, sizeof(lay));
    CHECK(weft_abi_layout_desc(&d, &lay, err, sizeof(err)) == WEFT_OK);
    {
        unsigned char b2[2] = { 0, 0 };
        CHECK(weft_abi_bitfield_write(b2, sizeof(b2), &lay.fields[0], 0xA,
                                      err, sizeof(err)) == WEFT_OK);
        CHECK(weft_abi_bitfield_write(b2, sizeof(b2), &lay.fields[1], 0xABC,
                                      err, sizeof(err)) == WEFT_OK);
        CHECK(b2[0] == 0xCA);
        CHECK(b2[1] == 0xAB);
        CHECK(weft_abi_bitfield_read(b2, sizeof(b2), &lay.fields[0], &val,
                                     err, sizeof(err)) == WEFT_OK);
        CHECK(val == 0xA);
        CHECK(weft_abi_bitfield_read(b2, sizeof(b2), &lay.fields[1], &val,
                                     err, sizeof(err)) == WEFT_OK);
        CHECK(val == 0xABC);
    }
    weft_abi_struct_layout_free(&lay);

    /* Mask helper. */
    CHECK(weft_abi_bitfield_mask(0) == 0);
    CHECK(weft_abi_bitfield_mask(1) == 1);
    CHECK(weft_abi_bitfield_mask(5) == 0x1F);
    CHECK(weft_abi_bitfield_mask(32) == 0xFFFFFFFFULL);
    CHECK(weft_abi_bitfield_mask(64) == UINT64_MAX);
    CHECK(weft_abi_bitfield_mask(100) == UINT64_MAX);
}

/* ---- long double conversion helpers ---- */

static uint64_t read_le64(const unsigned char *b)
{
    uint64_t v = 0;
    int i;
    for (i = 7; i >= 0; i--)
        v = (v << 8) | b[i];
    return v;
}

static void write_le64(unsigned char *b, uint64_t v)
{
    int i;
    for (i = 0; i < 8; i++) {
        b[i] = (unsigned char)(v & 0xFF);
        v >>= 8;
    }
}

static uint16_t x87_expword(const unsigned char x[16])
{
    return (uint16_t)(x[8] | ((uint16_t)x[9] << 8));
}

static void make_x87(unsigned char x[16], uint16_t expword, uint64_t sig)
{
    memset(x, 0, 16);
    write_le64(x, sig);
    x[8] = (unsigned char)(expword & 0xFF);
    x[9] = (unsigned char)(expword >> 8);
}

static long double ld_from_bin(const unsigned char b[16])
{
    long double x;
    memcpy(&x, b, 16);
    return x;
}

static void bin_from_ld(long double x, unsigned char b[16])
{
    memcpy(b, &x, 16);
}

static int bin_is_nan(const unsigned char b[16])
{
    uint16_t se = (uint16_t)(((uint16_t)b[15] << 8) | b[14]);
    uint64_t hi = read_le64(b + 8) & 0x0000FFFFFFFFFFFFULL;
    uint64_t lo = read_le64(b);
    return (se & 0x7FFF) == 0x7FFF && (hi != 0 || lo != 0);
}

static void test_long_double_conversion(void)
{
    unsigned char bin[16], x87[16], bin2[16], x87b[16];
    char err[256];

    CHECK(sizeof(long double) == 16);
    CHECK(LDBL_MANT_DIG == 113);

    /* 1.0L binary128 -> x87 canonical encoding. */
    memset(bin, 0, sizeof(bin));
    bin[14] = 0xFF;
    bin[15] = 0x3F; /* sign 0, exp 16383 */
    err[0] = '\0';
    CHECK(weft_long_double_binary128_to_x87(bin, x87, err, sizeof(err)) ==
          WEFT_OK);
    CHECK(x87_expword(x87) == 0x3FFF);
    CHECK(read_le64(x87) == 0x8000000000000000ULL);
    CHECK(x87[10] == 0 && x87[11] == 0 && x87[12] == 0 &&
          x87[13] == 0 && x87[14] == 0 && x87[15] == 0);
    CHECK(weft_long_double_x87_to_binary128(x87, bin2, err, sizeof(err)) ==
          WEFT_OK);
    CHECK(memcmp(bin, bin2, 16) == 0);
    CHECK(ld_from_bin(bin2) == 1.0L);

    /* Host-compiled long double bytes match the binary128 layout. */
    {
        unsigned char host[16];
        bin_from_ld(1.0L, host);
        CHECK(memcmp(host, bin, 16) == 0);
    }

    /* Known x87 bit patterns -> mathematical values on host. */
    {
        make_x87(x87, 0x3FFF, 0xC000000000000000ULL); /* 1.5 */
        CHECK(weft_long_double_x87_to_binary128(x87, bin, err, sizeof(err)) ==
              WEFT_OK);
        CHECK(ld_from_bin(bin) == 1.5L);

        make_x87(x87, 0xC000, 0x8000000000000000ULL); /* -2.0 */
        CHECK(weft_long_double_x87_to_binary128(x87, bin, err, sizeof(err)) ==
              WEFT_OK);
        CHECK(ld_from_bin(bin) == -2.0L);
        memcpy(bin2, bin, 16);
        bin_from_ld(-2.0L, bin);
        CHECK(memcmp(bin, bin2, 16) == 0);

        make_x87(x87, 0x0000, 0x0000000000000001ULL); /* 2^-16445 */
        CHECK(weft_long_double_x87_to_binary128(x87, bin, err, sizeof(err)) ==
              WEFT_OK);
        CHECK(ld_from_bin(bin) == ldexpl(1.0L, -16445));

        make_x87(x87, 0x0001, 0x8000000000000000ULL); /* min normal 2^-16382 */
        CHECK(weft_long_double_x87_to_binary128(x87, bin, err, sizeof(err)) ==
              WEFT_OK);
        CHECK(ld_from_bin(bin) == ldexpl(1.0L, -16382));

        /* Pseudo-denormal (exp=0, integer bit set) == 2^-16382. */
        make_x87(x87, 0x0000, 0x8000000000000000ULL);
        CHECK(weft_long_double_x87_to_binary128(x87, bin, err, sizeof(err)) ==
              WEFT_OK);
        CHECK(ld_from_bin(bin) == ldexpl(1.0L, -16382));

        /* Unnormal (exp=1, integer bit clear): 2^62 * 2^-16445 = 2^-16383. */
        make_x87(x87, 0x0001, 0x4000000000000000ULL);
        CHECK(weft_long_double_x87_to_binary128(x87, bin, err, sizeof(err)) ==
              WEFT_OK);
        CHECK(ld_from_bin(bin) == ldexpl(1.0L, -16383));

        /* Max finite x87: (2 - 2^-63) * 2^16383. */
        make_x87(x87, 0x7FFE, 0xFFFFFFFFFFFFFFFFULL);
        CHECK(weft_long_double_x87_to_binary128(x87, bin, err, sizeof(err)) ==
              WEFT_OK);
        CHECK(ld_from_bin(bin) ==
              ldexpl(2.0L - ldexpl(1.0L, -63), 16383));

        /* Input padding bytes are ignored. */
        memset(x87 + 10, 0xAA, 6);
        CHECK(weft_long_double_x87_to_binary128(x87, bin, err, sizeof(err)) ==
              WEFT_OK);
        CHECK(ld_from_bin(bin) ==
              ldexpl(2.0L - ldexpl(1.0L, -63), 16383));
    }

    /* Zero and signed zero. */
    {
        memset(bin, 0, sizeof(bin));
        CHECK(weft_long_double_binary128_to_x87(bin, x87, err, sizeof(err)) ==
              WEFT_OK);
        CHECK(x87_expword(x87) == 0x0000);
        CHECK(read_le64(x87) == 0);

        bin[15] = 0x80; /* -0.0 */
        CHECK(weft_long_double_binary128_to_x87(bin, x87, err, sizeof(err)) ==
              WEFT_OK);
        CHECK(x87_expword(x87) == 0x8000);
        CHECK(read_le64(x87) == 0);
        CHECK(weft_long_double_x87_to_binary128(x87, bin2, err, sizeof(err)) ==
              WEFT_OK);
        CHECK(memcmp(bin, bin2, 16) == 0);
        CHECK(signbit(ld_from_bin(bin2)));
    }

    /* Inf / NaN. */
    {
        unsigned char host[16];
        bin_from_ld(INFINITY, host);
        CHECK(weft_long_double_binary128_to_x87(host, x87, err, sizeof(err)) ==
              WEFT_OK);
        CHECK(x87_expword(x87) == 0x7FFF);
        CHECK(read_le64(x87) == 0x8000000000000000ULL);
        CHECK(weft_long_double_x87_to_binary128(x87, bin, err, sizeof(err)) ==
              WEFT_OK);
        CHECK(isinf(ld_from_bin(bin)) && !signbit(ld_from_bin(bin)));

        bin_from_ld(-INFINITY, host);
        CHECK(weft_long_double_binary128_to_x87(host, x87, err, sizeof(err)) ==
              WEFT_OK);
        CHECK(x87_expword(x87) == 0xFFFF);
        CHECK(read_le64(x87) == 0x8000000000000000ULL);
        CHECK(weft_long_double_x87_to_binary128(x87, bin, err, sizeof(err)) ==
              WEFT_OK);
        CHECK(isinf(ld_from_bin(bin)) && signbit(ld_from_bin(bin)));

        bin_from_ld(NAN, host);
        CHECK(weft_long_double_binary128_to_x87(host, x87, err, sizeof(err)) ==
              WEFT_OK);
        CHECK((x87_expword(x87) & 0x7FFF) == 0x7FFF);
        CHECK((read_le64(x87) & 0x7FFFFFFFFFFFFFFFULL) != 0);
        CHECK(weft_long_double_x87_to_binary128(x87, bin, err, sizeof(err)) ==
              WEFT_OK);
        CHECK(bin_is_nan(bin));

        /* x87 sNaN/NaN payload converts to binary128 NaN. */
        make_x87(x87, 0x7FFF, 0x8000000000000001ULL);
        CHECK(weft_long_double_x87_to_binary128(x87, bin, err, sizeof(err)) ==
              WEFT_OK);
        CHECK(bin_is_nan(bin));
    }

    /* Round-to-nearest-even and subnormal rounding. */
    {
        unsigned char host[16];

        /* 1 + 2^-64: exactly halfway between sig even (1.0) and odd. */
        bin_from_ld(1.0L + ldexpl(1.0L, -64), host);
        CHECK(weft_long_double_binary128_to_x87(host, x87, err, sizeof(err)) ==
              WEFT_OK);
        CHECK(x87_expword(x87) == 0x3FFF);
        CHECK(read_le64(x87) == 0x8000000000000000ULL);

        /* 1 + 2^-63 + 2^-64: tie between odd and even -> rounds up. */
        bin_from_ld(1.0L + ldexpl(1.0L, -63) + ldexpl(1.0L, -64), host);
        CHECK(weft_long_double_binary128_to_x87(host, x87, err, sizeof(err)) ==
              WEFT_OK);
        CHECK(x87_expword(x87) == 0x3FFF);
        CHECK(read_le64(x87) == 0x8000000000000002ULL);

        /* Min x87 subnormal exact. */
        bin_from_ld(ldexpl(1.0L, -16445), host);
        CHECK(weft_long_double_binary128_to_x87(host, x87, err, sizeof(err)) ==
              WEFT_OK);
        CHECK(x87_expword(x87) == 0x0000);
        CHECK(read_le64(x87) == 1);

        /* Half of min subnormal: tie to even (zero). */
        bin_from_ld(ldexpl(1.0L, -16446), host);
        CHECK(weft_long_double_binary128_to_x87(host, x87, err, sizeof(err)) ==
              WEFT_OK);
        CHECK(x87_expword(x87) == 0x0000);
        CHECK(read_le64(x87) == 0);

        /* Just above half min subnormal: rounds to min subnormal. */
        bin_from_ld(ldexpl(1.0L, -16445) + ldexpl(1.0L, -16494), host);
        CHECK(weft_long_double_binary128_to_x87(host, x87, err, sizeof(err)) ==
              WEFT_OK);
        CHECK(x87_expword(x87) == 0x0000);
        CHECK(read_le64(x87) == 1);

        /* 1.5 * min subnormal: tie between odd (1) and even (2) -> 2. */
        bin_from_ld(ldexpl(1.5L, -16445), host);
        CHECK(weft_long_double_binary128_to_x87(host, x87, err, sizeof(err)) ==
              WEFT_OK);
        CHECK(x87_expword(x87) == 0x0000);
        CHECK(read_le64(x87) == 2);

        /* Bin128 smallest subnormal rounds to zero in x87. */
        bin_from_ld(ldexpl(1.0L, -16494), host);
        CHECK(weft_long_double_binary128_to_x87(host, x87, err, sizeof(err)) ==
              WEFT_OK);
        CHECK(x87_expword(x87) == 0x0000);
        CHECK(read_le64(x87) == 0);

        /* Near top: LDBL_MAX rounds to overflow (x87 infinity). */
        bin_from_ld(LDBL_MAX, host);
        CHECK(weft_long_double_binary128_to_x87(host, x87, err, sizeof(err)) ==
              WEFT_OK);
        CHECK(x87_expword(x87) == 0x7FFF);
        CHECK(read_le64(x87) == 0x8000000000000000ULL);
    }

    /* Values exactly representable in x87 must round-trip bytes. */
    {
        bin_from_ld(2.5L, bin);
        CHECK(weft_long_double_binary128_to_x87(bin, x87, err, sizeof(err)) ==
              WEFT_OK);
        CHECK(weft_long_double_x87_to_binary128(x87, bin2, err, sizeof(err)) ==
              WEFT_OK);
        CHECK(memcmp(bin, bin2, 16) == 0);

        bin_from_ld(-0.125L, bin);
        CHECK(weft_long_double_binary128_to_x87(bin, x87, err, sizeof(err)) ==
              WEFT_OK);
        CHECK(weft_long_double_x87_to_binary128(x87, bin2, err, sizeof(err)) ==
              WEFT_OK);
        CHECK(memcmp(bin, bin2, 16) == 0);

        bin_from_ld(ldexpl(1.0L, -16382), bin);
        CHECK(weft_long_double_binary128_to_x87(bin, x87, err, sizeof(err)) ==
              WEFT_OK);
        CHECK(weft_long_double_x87_to_binary128(x87, bin2, err, sizeof(err)) ==
              WEFT_OK);
        CHECK(memcmp(bin, bin2, 16) == 0);
    }

    /* Canonical x87 encodings survive x87 -> binary128 -> x87. */
    {
        static const struct {
            uint16_t e;
            uint64_t sig;
        } cases[] = {
            { 0x0000, 0x0000000000000000ULL }, /* zero */
            { 0x0000, 0x0000000000000001ULL },
            { 0x0000, 0x0000000100000000ULL },
            { 0x0000, 0x7FFFFFFFFFFFFFFFULL },
            { 0x0001, 0x8000000000000000ULL },
            { 0x0002, 0x8000000000000001ULL },
            { 0x3FFF, 0x8000000000000000ULL },
            { 0x3FFF, 0xC000000000000000ULL },
            { 0x4000, 0xC000000000000000ULL },
            { 0x7FFE, 0x8000000000000000ULL },
            { 0x7FFE, 0xFFFFFFFFFFFFFFFFULL },
        };
        size_t i;
        for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
            make_x87(x87, cases[i].e, cases[i].sig);
            CHECK(weft_long_double_x87_to_binary128(x87, bin, err,
                                                     sizeof(err)) == WEFT_OK);
            CHECK(weft_long_double_binary128_to_x87(bin, x87b, err,
                                                     sizeof(err)) == WEFT_OK);
            CHECK(memcmp(x87, x87b, 10) == 0);
            CHECK(x87b[10] == 0 && x87b[15] == 0);
        }
    }

    /* Invalid arguments fail cleanly without touching buffers. */
    {
        memset(bin, 0, sizeof(bin));
        err[0] = '\0';
        CHECK(weft_long_double_x87_to_binary128(NULL, bin, err,
                                                sizeof(err)) < 0);
        CHECK(err[0] != '\0');
        CHECK(weft_long_double_x87_to_binary128(x87, NULL, err,
                                                sizeof(err)) < 0);
        CHECK(weft_long_double_binary128_to_x87(NULL, x87, err,
                                                sizeof(err)) < 0);
        CHECK(weft_long_double_binary128_to_x87(bin, NULL, err,
                                                sizeof(err)) < 0);
        /* NULL errbuf is tolerated. */
        CHECK(weft_long_double_x87_to_binary128(NULL, bin, NULL, 0) < 0);
    }
}

int main(void)
{
    test_basic_types();
    test_struct_layouts();
    test_packed_and_explicit_align();
    test_bitfield_layouts();
    test_bitfield_rw();
    test_long_double_conversion();

    printf("abi_layout tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
