/* Unit tests for the Weft signature parser (task 3.1, TDD).
 *
 * Covers the NBL-style signature grammar:
 *   <signature> ::= <ret_type> "F" <arg_type>*
 * including primitives, struct/union nesting, array counts, V/A/D and
 * explicit rejection of unsupported/invalid signatures without aborting.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

static int parse_ok(const char *sig, weft_sig_parsed **out)
{
    char err[256];
    int rc;

    err[0] = '\0';
    *out = NULL;
    rc = weft_sig_parse(sig, out, err, sizeof(err));
    if (rc != WEFT_OK) {
        g_fail++;
        fprintf(stderr, "FAIL parse expected OK for \"%s\", rc=%d err=\"%s\"\n",
                sig ? sig : "(null)", rc, err);
    } else if (*out == NULL) {
        g_fail++;
        fprintf(stderr, "FAIL parse succeeded but out is NULL for \"%s\"\n",
                sig ? sig : "(null)");
    } else {
        g_pass++;
    }
    return rc;
}

static void expect_fail(const char *sig, const char *label)
{
    char err[256];
    weft_sig_parsed *out = NULL;
    int rc;

    err[0] = '\0';
    rc = weft_sig_parse(sig, &out, err, sizeof(err));
    CHECK(rc < 0);
    CHECK(out == NULL);
    CHECK(err[0] != '\0');
    if (rc >= 0) {
        fprintf(stderr, "FAIL expected rejection (%s) for \"%s\"\n",
                label, sig ? sig : "(null)");
    }
    if (out != NULL)
        weft_sig_free(out);
}

static void expect_fail_rc(const char *sig, const char *label, int expected_rc)
{
    char err[256];
    weft_sig_parsed *out = NULL;
    int rc;

    err[0] = '\0';
    rc = weft_sig_parse(sig, &out, err, sizeof(err));
    CHECK(rc == expected_rc);
    CHECK(out == NULL);
    CHECK(err[0] != '\0');
    if (rc != expected_rc) {
        fprintf(stderr,
                "FAIL expected rc=%d for (%s) \"%s\", got %d err=\"%s\"\n",
                expected_rc, label, sig ? sig : "(null)", rc, err);
    }
    if (out != NULL)
        weft_sig_free(out);
}

static void test_primitives(void)
{
    static const struct {
        const char *sig;
        weft_sig_kind kind;
    } cases[] = {
        { "vFv", WEFT_SIG_VOID },
        { "BFi", WEFT_SIG_U8 },
        { "bFi", WEFT_SIG_I8 },
        { "SFi", WEFT_SIG_U16 },
        { "sFi", WEFT_SIG_I16 },
        { "IFi", WEFT_SIG_U32 },
        { "iFi", WEFT_SIG_I32 },
        { "LFi", WEFT_SIG_U64 },
        { "lFi", WEFT_SIG_I64 },
        { "pFi", WEFT_SIG_PTR },
        { "fFi", WEFT_SIG_F32 },
        { "dFi", WEFT_SIG_F64 },
        { "DFi", WEFT_SIG_LONG_DOUBLE },
        { "iFA", WEFT_SIG_I32 },
    };
    size_t i;

    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        weft_sig_parsed *p = NULL;
        if (parse_ok(cases[i].sig, &p) == WEFT_OK) {
            CHECK(p->ret.kind == cases[i].kind);
            CHECK(p->ret.array_count == 1);
            if (strcmp(cases[i].sig, "vFv") == 0) {
                CHECK(p->ret.kind == WEFT_SIG_VOID);
                CHECK(p->arg_count == 0);
            } else if (strcmp(cases[i].sig, "iFA") == 0) {
                CHECK(p->arg_count == 1);
                CHECK(p->args[0].kind == WEFT_SIG_VA_LIST);
            } else {
                CHECK(p->arg_count == 1);
                CHECK(p->args[0].kind == WEFT_SIG_I32);
            }
            weft_sig_free(p);
        }
    }

    /* Every primitive as an argument type. */
    {
        weft_sig_parsed *p = NULL;
        if (parse_ok("vFBbSsIiLlpfdD", &p) == WEFT_OK) {
            static const weft_sig_kind expected[] = {
                WEFT_SIG_U8, WEFT_SIG_I8, WEFT_SIG_U16, WEFT_SIG_I16,
                WEFT_SIG_U32, WEFT_SIG_I32, WEFT_SIG_U64, WEFT_SIG_I64,
                WEFT_SIG_PTR, WEFT_SIG_F32, WEFT_SIG_F64,
                WEFT_SIG_LONG_DOUBLE
            };
            size_t j;
            CHECK(p->arg_count == sizeof(expected) / sizeof(expected[0]));
            for (j = 0; j < p->arg_count && j < sizeof(expected) / sizeof(expected[0]); j++)
                CHECK(p->args[j].kind == expected[j]);
            weft_sig_free(p);
        }
    }
}

static void test_basic_calls(void)
{
    weft_sig_parsed *p = NULL;

    if (parse_ok("iFii", &p) == WEFT_OK) {
        CHECK(p->ret.kind == WEFT_SIG_I32);
        CHECK(p->arg_count == 2);
        CHECK(p->args[0].kind == WEFT_SIG_I32);
        CHECK(p->args[1].kind == WEFT_SIG_I32);
        CHECK(p->is_variadic == 0);
        weft_sig_free(p);
    }

    p = NULL;
    if (parse_ok("pFv", &p) == WEFT_OK) {
        CHECK(p->ret.kind == WEFT_SIG_PTR);
        CHECK(p->arg_count == 0);
        CHECK(p->is_variadic == 0);
        weft_sig_free(p);
    }

    p = NULL;
    if (parse_ok("vFv", &p) == WEFT_OK) {
        CHECK(p->ret.kind == WEFT_SIG_VOID);
        CHECK(p->arg_count == 0);
        weft_sig_free(p);
    }

    /* A void parameter alongside real parameters is not legal. */
    expect_fail("vFiv", "void arg after int");
    expect_fail("iFvi", "void arg before int");
}

static void test_structs_unions_arrays(void)
{
    weft_sig_parsed *p = NULL;

    if (parse_ok("iFH{ii}", &p) == WEFT_OK) {
        CHECK(p->ret.kind == WEFT_SIG_I32);
        CHECK(p->arg_count == 1);
        CHECK(p->args[0].kind == WEFT_SIG_STRUCT);
        CHECK(p->args[0].field_count == 2);
        CHECK(p->args[0].fields[0].type.kind == WEFT_SIG_I32);
        CHECK(p->args[0].fields[1].type.kind == WEFT_SIG_I32);
        CHECK(p->args[0].fields[0].type.array_count == 1);
        weft_sig_free(p);
    }

    p = NULL;
    if (parse_ok("iFH{i2}", &p) == WEFT_OK) {
        CHECK(p->arg_count == 1);
        CHECK(p->args[0].kind == WEFT_SIG_STRUCT);
        CHECK(p->args[0].field_count == 1);
        CHECK(p->args[0].fields[0].type.kind == WEFT_SIG_I32);
        CHECK(p->args[0].fields[0].type.array_count == 2);
        weft_sig_free(p);
    }

    p = NULL;
    if (parse_ok("iFH{i2i}", &p) == WEFT_OK) {
        CHECK(p->arg_count == 1);
        CHECK(p->args[0].field_count == 2);
        CHECK(p->args[0].fields[0].type.kind == WEFT_SIG_I32);
        CHECK(p->args[0].fields[0].type.array_count == 2);
        CHECK(p->args[0].fields[1].type.kind == WEFT_SIG_I32);
        CHECK(p->args[0].fields[1].type.array_count == 1);
        weft_sig_free(p);
    }

    p = NULL;
    if (parse_ok("iFH{iH{i}}", &p) == WEFT_OK) {
        CHECK(p->arg_count == 1);
        CHECK(p->args[0].kind == WEFT_SIG_STRUCT);
        CHECK(p->args[0].field_count == 2);
        CHECK(p->args[0].fields[0].type.kind == WEFT_SIG_I32);
        CHECK(p->args[0].fields[1].type.kind == WEFT_SIG_STRUCT);
        CHECK(p->args[0].fields[1].type.field_count == 1);
        CHECK(p->args[0].fields[1].type.fields[0].type.kind == WEFT_SIG_I32);
        weft_sig_free(p);
    }

    p = NULL;
    if (parse_ok("iFU{ii}", &p) == WEFT_OK) {
        CHECK(p->arg_count == 1);
        CHECK(p->args[0].kind == WEFT_SIG_UNION);
        CHECK(p->args[0].field_count == 2);
        CHECK(p->args[0].fields[0].type.kind == WEFT_SIG_I32);
        CHECK(p->args[0].fields[1].type.kind == WEFT_SIG_I32);
        weft_sig_free(p);
    }

    /* Array of structs and mixed nested fields. */
    p = NULL;
    if (parse_ok("iFH{H{id}2p}", &p) == WEFT_OK) {
        CHECK(p->arg_count == 1);
        CHECK(p->args[0].field_count == 2);
        CHECK(p->args[0].fields[0].type.kind == WEFT_SIG_STRUCT);
        CHECK(p->args[0].fields[0].type.array_count == 2);
        CHECK(p->args[0].fields[0].type.field_count == 2);
        CHECK(p->args[0].fields[0].type.fields[0].type.kind == WEFT_SIG_I32);
        CHECK(p->args[0].fields[0].type.fields[1].type.kind == WEFT_SIG_F64);
        CHECK(p->args[0].fields[1].type.kind == WEFT_SIG_PTR);
        weft_sig_free(p);
    }

    /* Top-level argument array counts are rejected: C array parameters
     * decay to pointers and NBL array counts are struct/union member syntax. */
    expect_fail_rc("iFi2", "top-level array count on int argument",
                   WEFT_ERR_SIGNATURE);
    expect_fail_rc("iFD2", "top-level array count on long double argument",
                   WEFT_ERR_SIGNATURE);
    expect_fail_rc("iFH{i}2", "top-level array count on struct argument",
                   WEFT_ERR_SIGNATURE);
    expect_fail_rc("i2Fi", "top-level array count on return type",
                   WEFT_ERR_SIGNATURE);
}

static void test_variadic_va_list_long_double(void)
{
    weft_sig_parsed *p = NULL;

    if (parse_ok("iFpV", &p) == WEFT_OK) {
        CHECK(p->ret.kind == WEFT_SIG_I32);
        CHECK(p->arg_count == 1);
        CHECK(p->args[0].kind == WEFT_SIG_PTR);
        CHECK(p->is_variadic == 1);
        weft_sig_free(p);
    }

    p = NULL;
    if (parse_ok("iFiV", &p) == WEFT_OK) {
        CHECK(p->arg_count == 1);
        CHECK(p->is_variadic == 1);
        weft_sig_free(p);
    }

    p = NULL;
    if (parse_ok("iFV", &p) == WEFT_OK) {
        CHECK(p->arg_count == 0);
        CHECK(p->is_variadic == 1);
        weft_sig_free(p);
    }

    p = NULL;
    if (parse_ok("iFppppA", &p) == WEFT_OK) {
        CHECK(p->arg_count == 5);
        CHECK(p->args[4].kind == WEFT_SIG_VA_LIST);
        CHECK(p->is_variadic == 0);
        weft_sig_free(p);
    }

    p = NULL;
    if (parse_ok("DFD", &p) == WEFT_OK) {
        CHECK(p->ret.kind == WEFT_SIG_LONG_DOUBLE);
        CHECK(p->arg_count == 1);
        CHECK(p->args[0].kind == WEFT_SIG_LONG_DOUBLE);
        weft_sig_free(p);
    }
}

static void test_invalid(void)
{
    weft_sig_parsed *out = NULL;
    char err[128];
    int rc;

    expect_fail_rc(NULL, "NULL signature", WEFT_ERR_INVALID);
    expect_fail_rc("", "empty signature", WEFT_ERR_SIGNATURE);
    expect_fail_rc("F", "missing return type", WEFT_ERR_SIGNATURE);
    expect_fail_rc("qFi", "unknown return type", WEFT_ERR_SIGNATURE);
    expect_fail_rc("iFq", "unknown argument type", WEFT_ERR_SIGNATURE);
    expect_fail_rc("iiFii", "missing F after return type",
                   WEFT_ERR_SIGNATURE);
    expect_fail_rc("iFiiq", "unknown trailing arg", WEFT_ERR_SIGNATURE);
    expect_fail("iFH{ii", "unclosed struct");
    expect_fail("iFU{ii", "unclosed union");
    expect_fail("iFH{ii}}", "extra closing brace");
    expect_fail("iF}", "stray closing brace");
    expect_fail("iFH{}", "empty struct");
    expect_fail("iFU{}", "empty union");
    expect_fail("vFiv", "void followed by other arg");
    expect_fail("iFvV", "void in variadic signature");
    expect_fail("vV", "missing F");
    expect_fail("iFiVx", "args after V");
    expect_fail("iFVi", "V not last");
    expect_fail("iFVV", "duplicate V");
    expect_fail("VFv", "V as return type");
    expect_fail("iFi0", "zero array count");
    expect_fail("iFH{i0}", "zero field array count");
    expect_fail("iFiX", "non-digit array count");
    expect_fail("iFi99999999999999999999", "overflow array count");
    expect_fail("iFi100000000", "huge array count");
    expect_fail("iFH{i2", "unclosed brace after array");
    expect_fail("iFH{V}", "V inside struct");
    expect_fail("iFH{A}", "va_list inside struct");
    expect_fail("iFp2F", "F inside args");
    expect_fail("iFv2", "array count on void");
    /* A (va_list) constraints: single trailing argument only, never return,
     * never mixed with V, never repeated, never an array. */
    expect_fail_rc("iFAA", "multiple va_list arguments", WEFT_ERR_SIGNATURE);
    expect_fail_rc("iFAV", "va_list mixed with variadic V",
                   WEFT_ERR_SIGNATURE);
    expect_fail_rc("iFAi", "va_list not last", WEFT_ERR_SIGNATURE);
    expect_fail_rc("AFv", "va_list as return type", WEFT_ERR_SIGNATURE);
    expect_fail_rc("iFA2", "array count on va_list", WEFT_ERR_SIGNATURE);
    /* deeply nested struct exceeds the depth limit */
    {
        char deep[512];
        size_t n = 0;
        int d;
        for (d = 0; d < 64; d++) {
            deep[n++] = 'H';
            deep[n++] = '{';
        }
        deep[n++] = 'i';
        for (d = 0; d < 64; d++)
            deep[n++] = '}';
        deep[n] = '\0';
        /* prefix return type + F */
        {
            char full[600];
            snprintf(full, sizeof(full), "iF%s", deep);
            expect_fail(full, "nesting depth limit");
        }
    }

    /* NULL errbuf must not crash either. */
    out = NULL;
    rc = weft_sig_parse("qFi", &out, NULL, 0);
    CHECK(rc < 0);
    CHECK(out == NULL);
    rc = weft_sig_parse(NULL, &out, err, sizeof(err));
    CHECK(rc < 0);
    rc = weft_sig_parse("iFi", NULL, err, sizeof(err));
    CHECK(rc < 0);
}

static void test_void_arguments(void)
{
    /* "v" is only allowed as a return type or as the only parameter. */
    weft_sig_parsed *p = NULL;
    if (parse_ok("iFv", &p) == WEFT_OK) {
        CHECK(p->arg_count == 0);
        weft_sig_free(p);
    }

    p = NULL;
    if (parse_ok("vF", &p) == WEFT_OK) {
        CHECK(p->ret.kind == WEFT_SIG_VOID);
        CHECK(p->arg_count == 0);
        weft_sig_free(p);
    }
}

static void test_complex_unsupported(void)
{
    static const char *complex_sigs[] = {
        "C1Fv", "C2Fv", "C3Fv", "iFC1", "iFC2", "iFC3",
        "C1FH{i}", "CFv", "iFH{C1}", "iFU{C2}"
    };
    size_t i;

    for (i = 0; i < sizeof(complex_sigs) / sizeof(complex_sigs[0]); i++) {
        char err[256];
        weft_sig_parsed *out = NULL;
        int rc;

        err[0] = '\0';
        rc = weft_sig_parse(complex_sigs[i], &out, err, sizeof(err));
        CHECK(rc == WEFT_ERR_UNSUPPORTED);
        CHECK(out == NULL);
        CHECK(err[0] != '\0');
        if (rc != WEFT_ERR_UNSUPPORTED) {
            fprintf(stderr,
                    "FAIL expected UNSUPPORTED for \"%s\", got %d err=\"%s\"\n",
                    complex_sigs[i], rc, err);
        }
        if (out != NULL)
            weft_sig_free(out);
    }
}

static void test_kind_names(void)
{
    static const struct {
        weft_sig_kind kind;
        const char *name;
    } names[] = {
        { WEFT_SIG_VOID, "void" },
        { WEFT_SIG_U8, "u8" },
        { WEFT_SIG_I8, "i8" },
        { WEFT_SIG_U16, "u16" },
        { WEFT_SIG_I16, "i16" },
        { WEFT_SIG_U32, "u32" },
        { WEFT_SIG_I32, "i32" },
        { WEFT_SIG_U64, "u64" },
        { WEFT_SIG_I64, "i64" },
        { WEFT_SIG_PTR, "ptr" },
        { WEFT_SIG_F32, "f32" },
        { WEFT_SIG_F64, "f64" },
        { WEFT_SIG_LONG_DOUBLE, "long_double" },
        { WEFT_SIG_STRUCT, "struct" },
        { WEFT_SIG_UNION, "union" },
        { WEFT_SIG_VAARGS, "vaargs" },
        { WEFT_SIG_VA_LIST, "va_list" },
    };
    size_t i;

    for (i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        const char *n = weft_sig_kind_name(names[i].kind);
        CHECK(n != NULL && strcmp(n, names[i].name) == 0);
    }
    CHECK(weft_sig_kind_name((weft_sig_kind)9999) != NULL);
}

static void test_nested_free_and_queries(void)
{
    /* Ensure repeated parse/free cycles are safe and fields are ordered. */
    int i;

    for (i = 0; i < 100; i++) {
        weft_sig_parsed *p = NULL;
        if (parse_ok("lFpDH{iB2U{sd}il}A", &p) == WEFT_OK) {
            CHECK(p->ret.kind == WEFT_SIG_I64);
            CHECK(p->arg_count == 4);
            CHECK(p->args[0].kind == WEFT_SIG_PTR);
            CHECK(p->args[1].kind == WEFT_SIG_LONG_DOUBLE);
            CHECK(p->args[2].kind == WEFT_SIG_STRUCT);
            CHECK(p->args[2].field_count == 5);
            CHECK(p->args[2].fields[0].type.kind == WEFT_SIG_I32);
            CHECK(p->args[2].fields[1].type.kind == WEFT_SIG_U8);
            CHECK(p->args[2].fields[1].type.array_count == 2);
            CHECK(p->args[2].fields[2].type.kind == WEFT_SIG_UNION);
            CHECK(p->args[2].fields[2].type.field_count == 2);
            CHECK(p->args[2].fields[2].type.fields[0].type.kind == WEFT_SIG_I16);
            CHECK(p->args[2].fields[2].type.fields[1].type.kind == WEFT_SIG_F64);
            CHECK(p->args[2].fields[3].type.kind == WEFT_SIG_I32);
            CHECK(p->args[2].fields[4].type.kind == WEFT_SIG_I64);
            CHECK(p->args[3].kind == WEFT_SIG_VA_LIST);
            weft_sig_free(p);
        }
    }
    weft_sig_free(NULL); /* must be safe */
}

int main(void)
{
    test_primitives();
    test_basic_calls();
    test_structs_unions_arrays();
    test_variadic_va_list_long_double();
    test_invalid();
    test_void_arguments();
    test_complex_unsupported();
    test_kind_names();
    test_nested_free_and_queries();

    printf("sig tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
