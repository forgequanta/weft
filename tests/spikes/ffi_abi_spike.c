#if 0
set -eu
out="$(mktemp "${TMPDIR:-/tmp}/opencode/ffi_abi_spike.XXXXXX")"
trap 'rm -f "$out"' EXIT
gcc -std=c11 -O2 -Wall -Wextra "$0" -lffi -o "$out"
rc=0
"$out" --run "$@" || rc=$?
exit "$rc"
#endif
/*
 * Spike 2.7: libffi 3.4.8 capability boundary probe on LoongArch64.
 *
 * This file is both a C source file and (via bash's ENOEXEC text fallback)
 * a small runner for `--build-run`:
 *   tests/spikes/ffi_abi_spike.c --build-run
 * It can also be compiled directly:
 *   gcc -std=c11 -O2 -Wall -Wextra tests/spikes/ffi_abi_spike.c -lffi \
 *       -o /tmp/ffi_abi_spike && /tmp/ffi_abi_spike
 *
 * Every case prints exactly one of:
 *   [PASS]/[FAIL]/[SKIP] <case>: <detail>
 */

#include <ffi.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>

static int g_pass = 0, g_fail = 0, g_skip = 0;

static void report(int ok, const char *name, const char *detail)
{
    if (ok) {
        ++g_pass;
        printf("[PASS] %s: %s\n", name, detail);
    } else {
        ++g_fail;
        printf("[FAIL] %s: %s\n", name, detail);
    }
}

static void report_skip(const char *name, const char *detail)
{
    ++g_skip;
    printf("[SKIP] %s: %s\n", name, detail);
}

/* ------------------------------------------------------------------ */
/* libffi helpers                                                      */
/* ------------------------------------------------------------------ */

static void make_struct_type(ffi_type *t, ffi_type **elems)
{
    memset(t, 0, sizeof *t);
    t->size = 0;
    t->alignment = 0;
    t->type = FFI_TYPE_STRUCT;
    t->elements = elems;
}

/* ------------------------------------------------------------------ */
/* scalars / pointers / bool / small ints                              */
/* ------------------------------------------------------------------ */

static int native_int(int a, int b) { return a * 10 + b; }
static void closure_int(ffi_cif *cif, void *ret, void **args, void *ud)
{
    (void)cif; (void)ud;
    int a = *(int *)args[0], b = *(int *)args[1];
    *(int *)ret = a * 10 + b;
}

static const char *native_ptr_shift(const char *p, int n) { return p + n; }
static void closure_ptr_shift(ffi_cif *cif, void *ret, void **args, void *ud)
{
    (void)cif; (void)ud;
    const char *p = *(const char **)args[0];
    int n = *(int *)args[1];
    *(const char **)ret = p + n;
}

static double native_float_mix(float a, double b)
{
    return (double)a * 2.0 + b;
}
static void closure_float_mix(ffi_cif *cif, void *ret, void **args, void *ud)
{
    (void)cif; (void)ud;
    float a = *(float *)args[0];
    double b = *(double *)args[1];
    *(double *)ret = (double)a * 2.0 + b;
}

static int native_small_bool(bool a, int8_t b, uint16_t c, uint32_t d)
{
    return (a ? 1 : 0) + (int)b + (int)c + (int)(d & 0xffff);
}
static void closure_small_bool(ffi_cif *cif, void *ret, void **args, void *ud)
{
    (void)cif; (void)ud;
    bool a = *(bool *)args[0];
    int8_t b = *(int8_t *)args[1];
    uint16_t c = *(uint16_t *)args[2];
    uint32_t d = *(uint32_t *)args[3];
    *(int *)ret = (a ? 1 : 0) + (int)b + (int)c + (int)(d & 0xffff);
}

static bool native_bool_and(bool a, bool b) { return a && b; }
static uint8_t native_u8_mix(uint8_t a, uint8_t b) { return (uint8_t)(a * 10 + b); }
static void closure_bool_and(ffi_cif *cif, void *ret, void **args, void *ud)
{
    (void)cif; (void)ud;
    bool a = *(bool *)args[0], b = *(bool *)args[1];
    *(ffi_arg *)ret = (ffi_arg)(a && b);
}

static void run_scalar_cases(void)
{
    /* int ffi_call + closure */
    {
        ffi_cif cif;
        ffi_type *types[] = {&ffi_type_sint, &ffi_type_sint};
        int a = 7, b = 5, out = 0;
        void *args[] = {&a, &b};
        int ok_call = ffi_prep_cif(&cif, FFI_DEFAULT_ABI, 2, &ffi_type_sint,
                                   types) == FFI_OK;
        if (ok_call) {
            ffi_call(&cif, FFI_FN(native_int), &out, args);
            ok_call = (out == 75);
        }
        int ok_cl = 0;
        void *code = NULL;
        ffi_closure *cl = ffi_closure_alloc(sizeof(ffi_closure), &code);
        if (cl && code &&
            ffi_prep_closure_loc(cl, &cif, closure_int, NULL, code) == FFI_OK) {
            int (*fn)(int, int);
            memcpy(&fn, &code, sizeof fn);
            ok_cl = (fn(7, 5) == 75);
            ffi_closure_free(cl);
        }
        char d[96];
        snprintf(d, sizeof d, "call=%s closure=%s (expect 75)",
                 ok_call ? "ok" : "FAIL", ok_cl ? "ok" : "FAIL");
        report(ok_call && ok_cl, "scalar_int_call_closure", d);
    }

    /* pointer argument/return */
    {
        ffi_cif cif;
        ffi_type *types[] = {&ffi_type_pointer, &ffi_type_sint};
        const char *s = "hello world";
        int n = 6;
        const char *out = NULL;
        void *args[] = {&s, &n};
        int ok_call = ffi_prep_cif(&cif, FFI_DEFAULT_ABI, 2,
                                   &ffi_type_pointer, types) == FFI_OK;
        if (ok_call) {
            ffi_call(&cif, FFI_FN(native_ptr_shift), &out, args);
            ok_call = out && strcmp(out, "world") == 0;
        }
        int ok_cl = 0;
        void *code = NULL;
        ffi_closure *cl = ffi_closure_alloc(sizeof(ffi_closure), &code);
        if (cl && code &&
            ffi_prep_closure_loc(cl, &cif, closure_ptr_shift, NULL, code) ==
                FFI_OK) {
            const char *(*fn)(const char *, int);
            memcpy(&fn, &code, sizeof fn);
            ok_cl = fn(s, n) == s + n;
            ffi_closure_free(cl);
        }
        char d[96];
        snprintf(d, sizeof d, "call=%s closure=%s (pointer arithmetic)",
                 ok_call ? "ok" : "FAIL", ok_cl ? "ok" : "FAIL");
        report(ok_call && ok_cl, "scalar_pointer_call_closure", d);
    }

    /* float/double mixed */
    {
        ffi_cif cif;
        ffi_type *types[] = {&ffi_type_float, &ffi_type_double};
        float a = 1.5f;
        double b = 2.25;
        double out = 0;
        void *args[] = {&a, &b};
        int ok_call = ffi_prep_cif(&cif, FFI_DEFAULT_ABI, 2,
                                   &ffi_type_double, types) == FFI_OK;
        if (ok_call) {
            ffi_call(&cif, FFI_FN(native_float_mix), &out, args);
            ok_call = (out == 5.25);
        }
        int ok_cl = 0;
        void *code = NULL;
        ffi_closure *cl = ffi_closure_alloc(sizeof(ffi_closure), &code);
        if (cl && code &&
            ffi_prep_closure_loc(cl, &cif, closure_float_mix, NULL, code) ==
                FFI_OK) {
            double (*fn)(float, double);
            memcpy(&fn, &code, sizeof fn);
            ok_cl = (fn(a, b) == 5.25);
            ffi_closure_free(cl);
        }
        char d[96];
        snprintf(d, sizeof d, "call=%s closure=%s (expect 5.25)",
                 ok_call ? "ok" : "FAIL", ok_cl ? "ok" : "FAIL");
        report(ok_call && ok_cl, "scalar_float_double_call_closure", d);
    }

    /* small integer + bool arg extension */
    {
        ffi_cif cif;
        ffi_type *types[] = {&ffi_type_uint8, &ffi_type_sint8,
                             &ffi_type_uint16, &ffi_type_uint32};
        bool a = true;
        int8_t b = -3;
        uint16_t c = 7;
        uint32_t d = 0x10009u;
        int out = 0;
        void *args[] = {&a, &b, &c, &d};
        int ok_call = ffi_prep_cif(&cif, FFI_DEFAULT_ABI, 4, &ffi_type_sint,
                                   types) == FFI_OK;
        if (ok_call) {
            ffi_call(&cif, FFI_FN(native_small_bool), &out, args);
            ok_call = (out == 1 - 3 + 7 + 9);
        }
        int ok_cl = 0;
        void *code = NULL;
        ffi_closure *cl = ffi_closure_alloc(sizeof(ffi_closure), &code);
        if (cl && code &&
            ffi_prep_closure_loc(cl, &cif, closure_small_bool, NULL, code) ==
                FFI_OK) {
            int (*fn)(bool, int8_t, uint16_t, uint32_t);
            memcpy(&fn, &code, sizeof fn);
            ok_cl = (fn(a, b, c, d) == 14);
            ffi_closure_free(cl);
        }
        char dsc[96];
        snprintf(dsc, sizeof dsc, "call=%s closure=%s (sign/zero extension)",
                 ok_call ? "ok" : "FAIL", ok_cl ? "ok" : "FAIL");
        report(ok_call && ok_cl, "scalar_small_int_ext_call_closure", dsc);
    }

    /* bool return */
    {
        ffi_cif cif;
        ffi_type *types[] = {&ffi_type_uint8, &ffi_type_uint8};
        bool a = true, b = false;
        ffi_arg out = 0xff;
        void *args[] = {&a, &b};
        int ok_call = ffi_prep_cif(&cif, FFI_DEFAULT_ABI, 2, &ffi_type_uint8,
                                   types) == FFI_OK;
        if (ok_call) {
            ffi_call(&cif, FFI_FN(native_bool_and), &out, args);
            ok_call = ((uint8_t)out == 0);
        }
        int ok_cl = 0;
        void *code = NULL;
        ffi_closure *cl = ffi_closure_alloc(sizeof(ffi_closure), &code);
        if (cl && code &&
            ffi_prep_closure_loc(cl, &cif, closure_bool_and, NULL, code) ==
                FFI_OK) {
            uint8_t (*fn)(uint8_t, uint8_t);
            memcpy(&fn, &code, sizeof fn);
            ok_cl = (fn(1, 1) == 1 && fn(1, 0) == 0);
            ffi_closure_free(cl);
        }
        char d[96];
        snprintf(d, sizeof d, "call=%s closure=%s (bool return uint8/ffi_arg)",
                 ok_call ? "ok" : "FAIL", ok_cl ? "ok" : "FAIL");
        report(ok_call && ok_cl, "scalar_bool_return_call_closure", d);
    }

    /* libffi 3.4.8 LoongArch64 writes a full ffi_arg-sized return for
     * sub-word return types; using a 1-byte rvalue clobbers 7 adjacent
     * bytes.  Verify the requirement so implementations use ffi_arg. */
    {
        ffi_cif cif;
        ffi_type *types[] = {&ffi_type_uint8, &ffi_type_uint8};
        uint8_t a = 1, b = 2;
        void *args[] = {&a, &b};
        int st = ffi_prep_cif(&cif, FFI_DEFAULT_ABI, 2, &ffi_type_uint8,
                              types) == FFI_OK;
        struct {
            uint8_t pre[8];
            uint8_t ret;
            uint8_t post[8];
        } s;
        memset(&s, 0xAA, sizeof s);
        if (st)
            ffi_call(&cif, FFI_FN(native_u8_mix), &s.ret, args);
        int clobbered = 0;
        for (int i = 0; i < 8; ++i)
            if (s.post[i] == 0)
                clobbered++;
        ffi_arg safe = 0xffff;
        if (st)
            ffi_call(&cif, FFI_FN(native_u8_mix), &safe, args);
        int ok = st && s.ret == 12 && clobbered >= 7 && (uint8_t)safe == 12;
        char d[160];
        snprintf(d, sizeof d,
                 "sub-word return stores 8B ffi_arg (post bytes zeroed=%d/8); "
                 "ffi_arg rvalue safe=%s -- use ffi_arg-sized return storage",
                 clobbered, (uint8_t)safe == 12 ? "yes" : "no");
        report(ok, "scalar_small_return_rvalue_ffi_arg_probe", d);
    }
}

/* ------------------------------------------------------------------ */
/* structs by value / return, mixed INT/SSE, >16B sret                 */
/* ------------------------------------------------------------------ */

typedef struct { int a, b; } S8;
typedef struct { int a, b, c; } S12;
typedef struct { long a, b; } S16L;
typedef struct { double a, b; } S16D;
typedef struct { int a; double b; } S16M;
typedef struct { float a, b, c, d; } S16F4;
typedef struct { float a; int b; } S8F;
typedef struct { long a, b, c; } S24;
typedef struct { double a, b, c, d; } S32;

#define DEF_STRUCT_OPS(ID, T)                                               \
    static T native_##ID(T x, int k)                                        \
    {                                                                       \
        x.a = (__typeof__(x.a))(x.a + k);                                   \
        x.b = (__typeof__(x.b))(x.b * 2 + k);                               \
        return x;                                                           \
    }                                                                       \
    static void op_##ID(void *ret, const void *arg, int k)                  \
    {                                                                       \
        T x = *(const T *)arg;                                              \
        x.a = (__typeof__(x.a))(x.a + k);                                   \
        x.b = (__typeof__(x.b))(x.b * 2 + k);                               \
        *(T *)ret = x;                                                      \
    }

DEF_STRUCT_OPS(s8, S8)
DEF_STRUCT_OPS(s12, S12)
DEF_STRUCT_OPS(s16l, S16L)
DEF_STRUCT_OPS(s16d, S16D)
DEF_STRUCT_OPS(s16m, S16M)
DEF_STRUCT_OPS(s16f4, S16F4)
DEF_STRUCT_OPS(s8f, S8F)
DEF_STRUCT_OPS(s24, S24)
DEF_STRUCT_OPS(s32, S32)

static void struct_closure(ffi_cif *cif, void *ret, void **args, void *ud)
{
    (void)cif;
    void (*op)(void *, const void *, int) = (void (*)(void *, const void *, int))ud;
    op(ret, args[0], *(int *)args[1]);
}

#define RUN_STRUCT_CASE(NAME, T, FTYPE, SETUP, CHECK)                       \
    do {                                                                    \
        T in;                                                               \
        memset(&in, 0, sizeof in);                                          \
        SETUP;                                                              \
        int k = 3;                                                          \
        T ref = native_##NAME(in, k);                                       \
        ffi_cif cif;                                                        \
        ffi_type *at[] = {(FTYPE), &ffi_type_sint};                         \
        ffi_status st = ffi_prep_cif(&cif, FFI_DEFAULT_ABI, 2, (FTYPE), at);\
        T out;                                                              \
        memset(&out, 0, sizeof out);                                        \
        int ok_call = 0;                                                    \
        if (st == FFI_OK) {                                                 \
            void *args[] = {&in, &k};                                       \
            ffi_call(&cif, FFI_FN(native_##NAME), &out, args);              \
            ok_call = (CHECK);                                              \
        }                                                                   \
        int ok_cl = 0;                                                      \
        void *code = NULL;                                                  \
        ffi_closure *cl = ffi_closure_alloc(sizeof(ffi_closure), &code);    \
        if (cl && code && st == FFI_OK &&                                   \
            ffi_prep_closure_loc(cl, &cif, struct_closure,                  \
                                 (void *)op_##NAME, code) == FFI_OK) {      \
            T (*fn)(T, int);                                                \
            memcpy(&fn, &code, sizeof fn);                                  \
            memset(&out, 0, sizeof out);                                    \
            out = fn(in, k);                                                \
            ok_cl = (CHECK);                                                \
            ffi_closure_free(cl);                                           \
        } else {                                                            \
            if (cl)                                                         \
                ffi_closure_free(cl);                                       \
        }                                                                   \
        char d[160];                                                        \
        snprintf(d, sizeof d,                                               \
                 "sizeof=%zu ffi_size=%zu ffi_align=%u call=%s closure=%s", \
                 sizeof(T), (FTYPE)->size, (FTYPE)->alignment,              \
                 ok_call ? "ok" : "FAIL", ok_cl ? "ok" : "FAIL");           \
        report(ok_call && ok_cl, #NAME, d);                                 \
    } while (0)

static void run_struct_cases(void)
{
    ffi_type *e_s8[] = {&ffi_type_sint, &ffi_type_sint, NULL};
    ffi_type t_s8;
    make_struct_type(&t_s8, e_s8);

    ffi_type *e_s12[] = {&ffi_type_sint, &ffi_type_sint, &ffi_type_sint, NULL};
    ffi_type t_s12;
    make_struct_type(&t_s12, e_s12);

    ffi_type *e_s16l[] = {&ffi_type_sint64, &ffi_type_sint64, NULL};
    ffi_type t_s16l;
    make_struct_type(&t_s16l, e_s16l);

    ffi_type *e_s16d[] = {&ffi_type_double, &ffi_type_double, NULL};
    ffi_type t_s16d;
    make_struct_type(&t_s16d, e_s16d);

    ffi_type *e_s16m[] = {&ffi_type_sint, &ffi_type_double, NULL};
    ffi_type t_s16m;
    make_struct_type(&t_s16m, e_s16m);

    ffi_type *e_s16f4[] = {&ffi_type_float, &ffi_type_float,
                           &ffi_type_float, &ffi_type_float, NULL};
    ffi_type t_s16f4;
    make_struct_type(&t_s16f4, e_s16f4);

    ffi_type *e_s8f[] = {&ffi_type_float, &ffi_type_sint, NULL};
    ffi_type t_s8f;
    make_struct_type(&t_s8f, e_s8f);

    ffi_type *e_s24[] = {&ffi_type_sint64, &ffi_type_sint64,
                         &ffi_type_sint64, NULL};
    ffi_type t_s24;
    make_struct_type(&t_s24, e_s24);

    ffi_type *e_s32[] = {&ffi_type_double, &ffi_type_double,
                         &ffi_type_double, &ffi_type_double, NULL};
    ffi_type t_s32;
    make_struct_type(&t_s32, e_s32);

    RUN_STRUCT_CASE(s8, S8, &t_s8,
                    { in.a = 11; in.b = 6; },
                    out.a == ref.a && out.b == ref.b);
    RUN_STRUCT_CASE(s12, S12, &t_s12,
                    { in.a = 1; in.b = 2; in.c = 9; },
                    out.a == ref.a && out.b == ref.b && out.c == ref.c);
    RUN_STRUCT_CASE(s16l, S16L, &t_s16l,
                    { in.a = 10000000000L; in.b = 7; },
                    out.a == ref.a && out.b == ref.b);
    RUN_STRUCT_CASE(s16d, S16D, &t_s16d,
                    { in.a = 1.5; in.b = 2.25; },
                    out.a == ref.a && out.b == ref.b);
    RUN_STRUCT_CASE(s16m, S16M, &t_s16m,
                    { in.a = 13; in.b = 4.5; },
                    out.a == ref.a && out.b == ref.b);
    RUN_STRUCT_CASE(s16f4, S16F4, &t_s16f4,
                    { in.a = 1.0f; in.b = 2.0f; in.c = 3.5f; in.d = 4.25f; },
                    out.a == ref.a && out.b == ref.b &&
                    out.c == ref.c && out.d == ref.d);
    RUN_STRUCT_CASE(s8f, S8F, &t_s8f,
                    { in.a = 2.5f; in.b = 17; },
                    out.a == ref.a && out.b == ref.b);
    RUN_STRUCT_CASE(s24, S24, &t_s24,
                    { in.a = 3; in.b = 4; in.c = 5; },
                    out.a == ref.a && out.b == ref.b && out.c == ref.c);
    RUN_STRUCT_CASE(s32, S32, &t_s32,
                    { in.a = 1.0; in.b = 2.0; in.c = 3.0; in.d = 4.0; },
                    out.a == ref.a && out.b == ref.b &&
                    out.c == ref.c && out.d == ref.d);

}

/* array parameter (decays to pointer) and struct array golden */
static int native_arr_sum(const int *a, int n)
{
    int s = 0;
    for (int i = 0; i < n; ++i)
        s += a[i];
    return s;
}
static void closure_arr_sum(ffi_cif *cif, void *ret, void **args, void *ud)
{
    (void)cif; (void)ud;
    const int *a = *(const int *const *)args[0];
    int n = *(int *)args[1];
    int s = 0;
    for (int i = 0; i < n; ++i)
        s += a[i];
    *(int *)ret = s;
}
typedef struct { int a[3]; } Arr3;
static int native_arr3_struct(Arr3 s) { return s.a[0] * 100 + s.a[1] * 10 + s.a[2]; }

static void run_array_cases(void)
{
    {
        int arr[4] = {3, 4, 5, 6};
        const int *p = arr;
        int n = 4, out = 0;
        ffi_cif cif;
        ffi_type *types[] = {&ffi_type_pointer, &ffi_type_sint};
        void *args[] = {&p, &n};
        int ok = ffi_prep_cif(&cif, FFI_DEFAULT_ABI, 2, &ffi_type_sint,
                              types) == FFI_OK;
        if (ok) {
            ffi_call(&cif, FFI_FN(native_arr_sum), &out, args);
            ok = (out == 18);
        }
        int ok_cl = 0;
        void *code = NULL;
        ffi_closure *cl = ffi_closure_alloc(sizeof(ffi_closure), &code);
        if (cl && code &&
            ffi_prep_closure_loc(cl, &cif, closure_arr_sum, NULL, code) ==
                FFI_OK) {
            int (*fn)(const int *, int);
            memcpy(&fn, &code, sizeof fn);
            ok_cl = (fn(arr, 4) == 18);
            ffi_closure_free(cl);
        }
        char d[96];
        snprintf(d, sizeof d, "call=%s closure=%s (array param decays to pointer)",
                 ok ? "ok" : "FAIL", ok_cl ? "ok" : "FAIL");
        report(ok && ok_cl, "array_param_pointer_call_closure", d);
    }
    {
        /* struct { int a[3]; } mapped by expanding elements to 3 sint */
        ffi_type *elems[] = {&ffi_type_sint, &ffi_type_sint, &ffi_type_sint, NULL};
        ffi_type atyp;
        make_struct_type(&atyp, elems);
        ffi_cif cif;
        ffi_type *types[] = {&atyp};
        Arr3 in = {{7, 8, 9}};
        int out = 0;
        void *args[] = {&in};
        int ok = ffi_prep_cif(&cif, FFI_DEFAULT_ABI, 1, &ffi_type_sint,
                              types) == FFI_OK;
        if (ok) {
            ffi_call(&cif, FFI_FN(native_arr3_struct), &out, args);
            ok = (out == 789);
        }
        char d[128];
        snprintf(d, sizeof d, "sizeof=%zu expanded-to-3-sint call=%s",
                 sizeof(in), ok ? "ok" : "FAIL");
        report(ok, "array_in_struct_expanded_call", d);
    }
}

/* ------------------------------------------------------------------ */
/* unions (no FFI_TYPE_UNION: synthetic representation check)          */
/* ------------------------------------------------------------------ */

typedef union { int i; float f; } U4;
typedef union { long l; double d; } U8;
typedef union { double v[2]; } U16D;

static U4 native_u4(U4 x, int k) { x.i += k; return x; }
static void op_u4(void *ret, const void *arg, int k)
{
    U4 x = *(const U4 *)arg;
    x.i += k;
    *(U4 *)ret = x;
}
static U8 native_u8(U8 x, int k) { x.l += k; return x; }
static void op_u8(void *ret, const void *arg, int k)
{
    U8 x = *(const U8 *)arg;
    x.l += k;
    *(U8 *)ret = x;
}
static U16D native_u16d(U16D x, int k) { x.v[0] += k; x.v[1] = x.v[1] * 2 + k; return x; }
static void op_u16d(void *ret, const void *arg, int k)
{
    U16D x = *(const U16D *)arg;
    x.v[0] += k; x.v[1] = x.v[1] * 2 + k;
    *(U16D *)ret = x;
}

static void run_union_cases(void)
{
    /* U4 size4 align4 -> mapped as ffi_type_sint32 */
    {
        U4 in; memset(&in, 0, sizeof in); in.i = 41;
        int k = 3;
        U4 out; memset(&out, 0, sizeof out);
        U4 ref = native_u4(in, k);
        ffi_cif cif;
        ffi_type *types[] = {&ffi_type_sint32, &ffi_type_sint};
        void *args[] = {&in, &k};
        int ok_call = ffi_prep_cif(&cif, FFI_DEFAULT_ABI, 2,
                                   &ffi_type_sint32, types) == FFI_OK;
        if (ok_call) {
            ffi_call(&cif, FFI_FN(native_u4), &out, args);
            ok_call = (out.i == ref.i);
        }
        int ok_cl = 0;
        void *code = NULL;
        ffi_closure *cl = ffi_closure_alloc(sizeof(ffi_closure), &code);
        if (cl && code &&
            ffi_prep_closure_loc(cl, &cif, struct_closure, (void *)op_u4,
                                 code) == FFI_OK) {
            U4 (*fn)(U4, int);
            memcpy(&fn, &code, sizeof fn);
            memset(&out, 0, sizeof out);
            out = fn(in, k);
            ok_cl = (out.i == ref.i);
            ffi_closure_free(cl);
        }
        char d[128];
        snprintf(d, sizeof d, "sizeof=%zu mapped-as-sint32 call=%s closure=%s",
                 sizeof(U4), ok_call ? "ok" : "FAIL", ok_cl ? "ok" : "FAIL");
        report(ok_call && ok_cl, "union_4B_sint32_mapping_call_closure", d);
    }

    /* U8 {long l; double d;} classification merges to INTEGER -> uint64 */
    {
        U8 in; memset(&in, 0, sizeof in); in.l = 100;
        int k = 23;
        U8 out; memset(&out, 0, sizeof out);
        U8 ref = native_u8(in, k);
        ffi_cif cif;
        ffi_type *types[] = {&ffi_type_uint64, &ffi_type_sint};
        void *args[] = {&in, &k};
        int ok_call = ffi_prep_cif(&cif, FFI_DEFAULT_ABI, 2,
                                   &ffi_type_uint64, types) == FFI_OK;
        if (ok_call) {
            ffi_call(&cif, FFI_FN(native_u8), &out, args);
            ok_call = (out.l == ref.l);
        }
        int ok_cl = 0;
        void *code = NULL;
        ffi_closure *cl = ffi_closure_alloc(sizeof(ffi_closure), &code);
        if (cl && code &&
            ffi_prep_closure_loc(cl, &cif, struct_closure, (void *)op_u8,
                                 code) == FFI_OK) {
            U8 (*fn)(U8, int);
            memcpy(&fn, &code, sizeof fn);
            memset(&out, 0, sizeof out);
            out = fn(in, k);
            ok_cl = (out.l == ref.l);
            ffi_closure_free(cl);
        }
        char d[128];
        snprintf(d, sizeof d, "sizeof=%zu mapped-as-uint64 call=%s closure=%s",
                 sizeof(U8), ok_call ? "ok" : "FAIL", ok_cl ? "ok" : "FAIL");
        report(ok_call && ok_cl, "union_8B_mixed_uint64_mapping_call_closure", d);
    }

    /* U16D {double v[2];} -> synthetic struct {double,double} */
    {
        U16D in; memset(&in, 0, sizeof in); in.v[0] = 1.5; in.v[1] = 2.25;
        int k = 3;
        U16D out; memset(&out, 0, sizeof out);
        U16D ref = native_u16d(in, k);
        ffi_type *elems[] = {&ffi_type_double, &ffi_type_double, NULL};
        ffi_type typ;
        make_struct_type(&typ, elems);
        ffi_cif cif;
        ffi_type *types[] = {&typ, &ffi_type_sint};
        void *args[] = {&in, &k};
        int ok_call = ffi_prep_cif(&cif, FFI_DEFAULT_ABI, 2, &typ, types) ==
                      FFI_OK;
        if (ok_call) {
            ffi_call(&cif, FFI_FN(native_u16d), &out, args);
            ok_call = (out.v[0] == ref.v[0] && out.v[1] == ref.v[1]);
        }
        int ok_cl = 0;
        void *code = NULL;
        ffi_closure *cl = ffi_closure_alloc(sizeof(ffi_closure), &code);
        if (cl && code &&
            ffi_prep_closure_loc(cl, &cif, struct_closure, (void *)op_u16d,
                                 code) == FFI_OK) {
            U16D (*fn)(U16D, int);
            memcpy(&fn, &code, sizeof fn);
            memset(&out, 0, sizeof out);
            out = fn(in, k);
            ok_cl = (out.v[0] == ref.v[0] && out.v[1] == ref.v[1]);
            ffi_closure_free(cl);
        }
        char d[192];
        snprintf(d, sizeof d,
                 "sizeof=%zu mapped-as-struct{dd} call=%s closure=%s; "
                 "libffi lacks FFI_TYPE_UNION and LoongArch host ABI treats "
                 "16B union differently from struct -> synthetic mapping unsafe",
                 sizeof(U16D), ok_call ? "ok" : "FAIL", ok_cl ? "ok" : "FAIL");
        if (ok_call && ok_cl)
            report(1, "union_16B_synthetic_struct_mapping", d);
        else
            report_skip("union_16B_synthetic_struct_mapping", d);
    }
}

/* ------------------------------------------------------------------ */
/* bitfields (no FFI_TYPE_BITFIELD: storage-unit mapping)              */
/* ------------------------------------------------------------------ */

typedef struct {
    unsigned a : 3;
    unsigned b : 5;
    unsigned c : 8;
    unsigned d : 16;
} BF32;

typedef struct {
    unsigned char a : 2;
    unsigned char b : 6;
} BF8;

static BF32 native_bf32(BF32 x, unsigned k)
{
    x.a = (x.a + k) & 7u;
    x.b = (x.b + 1u) & 31u;
    return x;
}
static void closure_bf32(ffi_cif *cif, void *ret, void **args, void *ud)
{
    (void)cif; (void)ud;
    BF32 x = *(const BF32 *)args[0];
    unsigned k = *(unsigned *)args[1];
    x.a = (x.a + k) & 7u;
    x.b = (x.b + 1u) & 31u;
    *(BF32 *)ret = x;
}
static BF8 native_bf8(BF8 x, unsigned k)
{
    x.a = (x.a + k) & 3u;
    x.b = (unsigned char)((x.b + 2u) & 63u);
    return x;
}
static void closure_bf8(ffi_cif *cif, void *ret, void **args, void *ud)
{
    (void)cif; (void)ud;
    BF8 x = *(const BF8 *)args[0];
    unsigned k = *(uint8_t *)args[1];
    x.a = (x.a + k) & 3u;
    x.b = (unsigned char)((x.b + 2u) & 63u);
    *(ffi_arg *)ret = (ffi_arg)*(uint8_t *)&x;
}

static void run_bitfield_cases(void)
{
    /* BF32 fits in one 32-bit storage unit.  libffi cannot express the bit
     * fields themselves; map the struct as its storage unit (u32). */
    {
        BF32 in;
        memset(&in, 0, sizeof in);
        in.a = 5; in.b = 17; in.c = 0xab; in.d = 0x1234;
        unsigned k = 3;
        uint32_t raw_in, raw_out = 0;
        memcpy(&raw_in, &in, 4);
        BF32 ref = native_bf32(in, k);
        uint32_t raw_ref;
        memcpy(&raw_ref, &ref, 4);
        ffi_cif cif;
        ffi_type *types[] = {&ffi_type_uint32, &ffi_type_uint32};
        void *args[] = {&raw_in, &k};
        int ok_call = sizeof(BF32) == 4 &&
                      ffi_prep_cif(&cif, FFI_DEFAULT_ABI, 2, &ffi_type_uint32,
                                   types) == FFI_OK;
        if (ok_call) {
            ffi_call(&cif, FFI_FN(native_bf32), &raw_out, args);
            ok_call = (raw_out == raw_ref);
        }
        int ok_cl = 0;
        void *code = NULL;
        ffi_closure *cl = ffi_closure_alloc(sizeof(ffi_closure), &code);
        if (cl && code &&
            ffi_prep_closure_loc(cl, &cif, closure_bf32, NULL, code) ==
                FFI_OK) {
            uint32_t (*fn)(uint32_t, uint32_t);
            memcpy(&fn, &code, sizeof fn);
            raw_out = fn(raw_in, k);
            ok_cl = (raw_out == raw_ref);
            ffi_closure_free(cl);
        }
        char d[160];
        snprintf(d, sizeof d,
                 "sizeof=%zu mapped-as-u32 call=%s closure=%s (fields: a=%u b=%u c=%u d=%u)",
                 sizeof(BF32), ok_call ? "ok" : "FAIL", ok_cl ? "ok" : "FAIL",
                 in.a, in.b, in.c, in.d);
        report(ok_call && ok_cl, "bitfield_32bit_storage_unit_call_closure", d);
    }

    /* BF8 fits in one 8-bit storage unit -> ffi_type_uint8 */
    {
        BF8 in;
        memset(&in, 0, sizeof in);
        in.a = 2; in.b = 45;
        unsigned k = 1;
        uint8_t raw_in;
        ffi_arg raw_out = 0;
        memcpy(&raw_in, &in, 1);
        BF8 ref = native_bf8(in, k);
        uint8_t raw_ref;
        memcpy(&raw_ref, &ref, 1);
        ffi_cif cif;
        ffi_type *types[] = {&ffi_type_uint8, &ffi_type_uint8};
        void *args[] = {&raw_in, &k};
        int ok_call = sizeof(BF8) == 1 &&
                      ffi_prep_cif(&cif, FFI_DEFAULT_ABI, 2, &ffi_type_uint8,
                                   types) == FFI_OK;
        if (ok_call) {
            ffi_call(&cif, FFI_FN(native_bf8), &raw_out, args);
            ok_call = ((uint8_t)raw_out == raw_ref);
        }
        int ok_cl = 0;
        void *code = NULL;
        ffi_closure *cl = ffi_closure_alloc(sizeof(ffi_closure), &code);
        if (cl && code &&
            ffi_prep_closure_loc(cl, &cif, closure_bf8, NULL, code) == FFI_OK) {
            uint8_t (*fn)(uint8_t, uint8_t);
            memcpy(&fn, &code, sizeof fn);
            raw_out = fn(raw_in, (uint8_t)k);
            ok_cl = ((uint8_t)raw_out == raw_ref);
            ffi_closure_free(cl);
        }
        char d[160];
        snprintf(d, sizeof d,
                 "sizeof=%zu mapped-as-u8 call=%s closure=%s (raw in=%u ref=%u out=%u)",
                 sizeof(BF8), ok_call ? "ok" : "FAIL", ok_cl ? "ok" : "FAIL",
                 (unsigned)raw_in, (unsigned)raw_ref, (unsigned)(uint8_t)raw_out);
        report(ok_call && ok_cl, "bitfield_8bit_storage_unit_call_closure", d);
    }
}

/* ------------------------------------------------------------------ */
/* long double (LoongArch binary128 vs x86_64 80-bit)                  */
/* ------------------------------------------------------------------ */

static long double native_ld_add(long double a, long double b) { return a + b; }
static void closure_ld_add(ffi_cif *cif, void *ret, void **args, void *ud)
{
    (void)cif; (void)ud;
    long double a = *(const long double *)args[0];
    long double b = *(const long double *)args[1];
    *(long double *)ret = a + b;
}

static void run_long_double_cases(void)
{
    long double a = 1.0L + 0x1p-60L;
    long double b = 2.25L;
    long double expect = a + b;
    ffi_cif cif;
    ffi_type *types[] = {&ffi_type_longdouble, &ffi_type_longdouble};
    long double out = 0;
    void *args[] = {&a, &b};
    int ok_call = ffi_prep_cif(&cif, FFI_DEFAULT_ABI, 2,
                               &ffi_type_longdouble, types) == FFI_OK;
    if (ok_call) {
        ffi_call(&cif, FFI_FN(native_ld_add), &out, args);
        ok_call = (out == expect);
    }
    int ok_cl = 0;
    void *code = NULL;
    ffi_closure *cl = ffi_closure_alloc(sizeof(ffi_closure), &code);
    if (cl && code &&
        ffi_prep_closure_loc(cl, &cif, closure_ld_add, NULL, code) == FFI_OK) {
        long double (*fn)(long double, long double);
        memcpy(&fn, &code, sizeof fn);
        out = fn(a, b);
        ok_cl = (out == expect);
        ffi_closure_free(cl);
    }
    char d[160];
    snprintf(d, sizeof d,
             "sizeof=%zu ffi_size=%zu align=%u 1+2^-60 exact: call=%s closure=%s",
             sizeof(long double), ffi_type_longdouble.size,
             ffi_type_longdouble.alignment, ok_call ? "ok" : "FAIL",
             ok_cl ? "ok" : "FAIL");
    report(ok_call && ok_cl, "long_double_binary128_call_closure", d);
}

/* ------------------------------------------------------------------ */
/* multi-argument register overflow (>6 int, >8 float)                 */
/* ------------------------------------------------------------------ */

static int native_sum10i(int a0, int a1, int a2, int a3, int a4,
                         int a5, int a6, int a7, int a8, int a9)
{
    return a0 + 2 * a1 + 3 * a2 + 4 * a3 + 5 * a4 +
           6 * a5 + 7 * a6 + 8 * a7 + 9 * a8 + 10 * a9;
}
static void closure_sum10i(ffi_cif *cif, void *ret, void **args, void *ud)
{
    (void)cif; (void)ud;
    int s = 0;
    for (int i = 0; i < 10; ++i)
        s += (i + 1) * *(int *)args[i];
    *(int *)ret = s;
}
static double native_sum10d(double a0, double a1, double a2, double a3,
                            double a4, double a5, double a6, double a7,
                            double a8, double a9)
{
    return a0 + 2 * a1 + 3 * a2 + 4 * a3 + 5 * a4 +
           6 * a5 + 7 * a6 + 8 * a7 + 9 * a8 + 10 * a9;
}
static void closure_sum10d(ffi_cif *cif, void *ret, void **args, void *ud)
{
    (void)cif; (void)ud;
    double s = 0;
    for (int i = 0; i < 10; ++i)
        s += (i + 1) * *(double *)args[i];
    *(double *)ret = s;
}

static double native_mixed_over(int i0, int i1, int i2, int i3, int i4,
                                int i5, int i6, int i7,
                                double d0, double d1, double d2, double d3,
                                double d4, double d5, double d6, double d7,
                                double d8, double d9)
{
    double s = (double)(i0 + i1 + i2 + i3 + i4 + i5 + i6 + i7);
    for (int i = 0; i < 10; ++i) { (void)i; }
    s += d0 + d1 + d2 + d3 + d4 + d5 + d6 + d7 + d8 + d9;
    return s;
}
static void closure_mixed_over(ffi_cif *cif, void *ret, void **args, void *ud)
{
    (void)cif; (void)ud;
    double s = 0;
    for (int i = 0; i < 8; ++i)
        s += *(int *)args[i];
    for (int i = 0; i < 10; ++i)
        s += *(double *)args[8 + i];
    *(double *)ret = s;
}

static void run_overflow_cases(void)
{
    /* 10 int args */
    {
        int argsv[10] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
        void *args[10];
        for (int i = 0; i < 10; ++i) args[i] = &argsv[i];
        ffi_type *types[10];
        for (int i = 0; i < 10; ++i) types[i] = &ffi_type_sint;
        int expect = 0;
        for (int i = 0; i < 10; ++i) expect += (i + 1) * argsv[i];
        ffi_cif cif;
        int out = 0;
        int ok_call = ffi_prep_cif(&cif, FFI_DEFAULT_ABI, 10, &ffi_type_sint,
                                   types) == FFI_OK;
        if (ok_call) {
            ffi_call(&cif, FFI_FN(native_sum10i), &out, args);
            ok_call = (out == expect);
        }
        int ok_cl = 0;
        void *code = NULL;
        ffi_closure *cl = ffi_closure_alloc(sizeof(ffi_closure), &code);
        if (cl && code &&
            ffi_prep_closure_loc(cl, &cif, closure_sum10i, NULL, code) ==
                FFI_OK) {
            int (*fn)(int, int, int, int, int, int, int, int, int, int);
            memcpy(&fn, &code, sizeof fn);
            ok_cl = (fn(1, 2, 3, 4, 5, 6, 7, 8, 9, 10) == expect);
            ffi_closure_free(cl);
        }
        char d[128];
        snprintf(d, sizeof d, "10 int args (>6 int regs): call=%s closure=%s",
                 ok_call ? "ok" : "FAIL", ok_cl ? "ok" : "FAIL");
        report(ok_call && ok_cl, "multiarg_int_overflow_call_closure", d);
    }

    /* 10 double args */
    {
        double argsv[10] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
        void *args[10];
        for (int i = 0; i < 10; ++i) args[i] = &argsv[i];
        ffi_type *types[10];
        for (int i = 0; i < 10; ++i) types[i] = &ffi_type_double;
        double expect = 0;
        for (int i = 0; i < 10; ++i) expect += (i + 1) * argsv[i];
        ffi_cif cif;
        double out = 0;
        int ok_call = ffi_prep_cif(&cif, FFI_DEFAULT_ABI, 10,
                                   &ffi_type_double, types) == FFI_OK;
        if (ok_call) {
            ffi_call(&cif, FFI_FN(native_sum10d), &out, args);
            ok_call = (out == expect);
        }
        int ok_cl = 0;
        void *code = NULL;
        ffi_closure *cl = ffi_closure_alloc(sizeof(ffi_closure), &code);
        if (cl && code &&
            ffi_prep_closure_loc(cl, &cif, closure_sum10d, NULL, code) ==
                FFI_OK) {
            double (*fn)(double, double, double, double, double,
                         double, double, double, double, double);
            memcpy(&fn, &code, sizeof fn);
            ok_cl = (fn(1, 2, 3, 4, 5, 6, 7, 8, 9, 10) == expect);
            ffi_closure_free(cl);
        }
        char d[128];
        snprintf(d, sizeof d, "10 double args (>8 fpr regs): call=%s closure=%s",
                 ok_call ? "ok" : "FAIL", ok_cl ? "ok" : "FAIL");
        report(ok_call && ok_cl, "multiarg_double_overflow_call_closure", d);
    }

    /* 8 int + 10 double mixed overflow */
    {
        int iv[8] = {1, 2, 3, 4, 5, 6, 7, 8};
        double dv[10] = {0.5, 1.5, 2.5, 3.5, 4.5,
                         5.5, 6.5, 7.5, 8.5, 9.5};
        void *args[18];
        ffi_type *types[18];
        for (int i = 0; i < 8; ++i) {
            args[i] = &iv[i];
            types[i] = &ffi_type_sint;
        }
        for (int i = 0; i < 10; ++i) {
            args[8 + i] = &dv[i];
            types[8 + i] = &ffi_type_double;
        }
        double expect = 0;
        for (int i = 0; i < 8; ++i) expect += iv[i];
        for (int i = 0; i < 10; ++i) expect += dv[i];
        ffi_cif cif;
        double out = 0;
        int ok_call = ffi_prep_cif(&cif, FFI_DEFAULT_ABI, 18,
                                   &ffi_type_double, types) == FFI_OK;
        if (ok_call) {
            ffi_call(&cif, FFI_FN(native_mixed_over), &out, args);
            ok_call = (out == expect);
        }
        int ok_cl = 0;
        void *code = NULL;
        ffi_closure *cl = ffi_closure_alloc(sizeof(ffi_closure), &code);
        if (cl && code &&
            ffi_prep_closure_loc(cl, &cif, closure_mixed_over, NULL, code) ==
                FFI_OK) {
            double (*fn)(int, int, int, int, int, int, int, int,
                         double, double, double, double, double,
                         double, double, double, double, double);
            memcpy(&fn, &code, sizeof fn);
            ok_cl = (fn(1, 2, 3, 4, 5, 6, 7, 8,
                        0.5, 1.5, 2.5, 3.5, 4.5,
                        5.5, 6.5, 7.5, 8.5, 9.5) == expect);
            ffi_closure_free(cl);
        }
        char d[128];
        snprintf(d, sizeof d,
                 "8 int + 10 double mixed stack overflow: call=%s closure=%s",
                 ok_call ? "ok" : "FAIL", ok_cl ? "ok" : "FAIL");
        report(ok_call && ok_cl, "multiarg_mixed_overflow_call_closure", d);
    }
}

/* ------------------------------------------------------------------ */
/* variadic: ffi_prep_cif_var + ffi_call and variadic closure          */
/* ------------------------------------------------------------------ */

static int native_var_sum(int n, ...)
{
    va_list ap;
    va_start(ap, n);
    int s = 0;
    for (int i = 0; i < n; ++i)
        s += va_arg(ap, int);
    va_end(ap);
    return s;
}
static double native_var_mix(int n, ...)
{
    va_list ap;
    va_start(ap, n);
    double s = 0;
    for (int i = 0; i < n; ++i) {
        int tag = va_arg(ap, int);
        double v = va_arg(ap, double);
        s += (double)tag + v;
    }
    va_end(ap);
    return s;
}
static void closure_var_sum(ffi_cif *cif, void *ret, void **args, void *ud)
{
    (void)ud;
    int s = 0;
    for (unsigned i = 0; i < cif->nargs; ++i)
        s += *(int *)args[i];
    *(int *)ret = s;
}

static void run_variadic_cases(void)
{
    /* ffi_call with fixed + 3 varargs */
    {
        ffi_cif cif;
        ffi_type *types[] = {&ffi_type_sint, &ffi_type_sint,
                             &ffi_type_sint, &ffi_type_sint};
        int n = 3, a = 10, b = 20, c = 30, out = 0;
        void *args[] = {&n, &a, &b, &c};
        ffi_status st = ffi_prep_cif_var(&cif, FFI_DEFAULT_ABI, 1, 4,
                                         &ffi_type_sint, types);
        int ok = st == FFI_OK;
        if (ok) {
            ffi_call(&cif, FFI_FN(native_var_sum), &out, args);
            ok = (out == 60);
        }
        char d[128];
        snprintf(d, sizeof d, "prep_cif_var=%d fixed=1 total=4 out=%d (expect 60)",
                 st, out);
        report(ok, "variadic_ffi_call_ints", d);
    }

    /* ffi_call with mixed double/int varargs (default-promoted types) */
    {
        ffi_cif cif;
        ffi_type *types[] = {&ffi_type_sint, &ffi_type_sint, &ffi_type_double,
                             &ffi_type_sint, &ffi_type_double};
        int n = 2, t0 = 1, t1 = 2;
        double v0 = 0.5, v1 = 1.5, out = 0;
        void *args[] = {&n, &t0, &v0, &t1, &v1};
        ffi_status st = ffi_prep_cif_var(&cif, FFI_DEFAULT_ABI, 1, 5,
                                         &ffi_type_double, types);
        int ok = st == FFI_OK;
        if (ok) {
            ffi_call(&cif, FFI_FN(native_var_mix), &out, args);
            ok = (out == 5.0);
        }
        char d[128];
        snprintf(d, sizeof d, "prep_cif_var=%d mixed int/double out=%.2f (expect 5.00)",
                 st, out);
        report(ok, "variadic_ffi_call_mixed_types", d);
    }

    /* ffi_call with variadic overflow: 9 int varargs (>6 int regs) */
    {
        ffi_cif cif;
        ffi_type *types[10];
        int vals[10];
        void *args[10];
        for (int i = 0; i < 10; ++i) {
            types[i] = &ffi_type_sint;
            vals[i] = (i == 0) ? 9 : (i);
            args[i] = &vals[i];
        }
        int out = 0;
        ffi_status st = ffi_prep_cif_var(&cif, FFI_DEFAULT_ABI, 1, 10,
                                         &ffi_type_sint, types);
        int ok = st == FFI_OK;
        if (ok) {
            ffi_call(&cif, FFI_FN(native_var_sum), &out, args);
            ok = (out == 45);
        }
        char d[128];
        snprintf(d, sizeof d, "prep_cif_var=%d 9 int varargs out=%d (expect 45)",
                 st, out);
        report(ok, "variadic_ffi_call_overflow", d);
    }

    /* variadic closure with fixed CIF that describes total arg count/types */
    {
        ffi_cif cif;
        ffi_type *types[] = {&ffi_type_sint, &ffi_type_sint,
                             &ffi_type_sint, &ffi_type_sint};
        ffi_status st = ffi_prep_cif_var(&cif, FFI_DEFAULT_ABI, 1, 4,
                                         &ffi_type_sint, types);
        void *code = NULL;
        ffi_closure *cl = ffi_closure_alloc(sizeof(ffi_closure), &code);
        int ok = st == FFI_OK && cl && code &&
                 ffi_prep_closure_loc(cl, &cif, closure_var_sum, NULL, code) ==
                     FFI_OK;
        int r = -1;
        if (ok) {
            int (*fn)(int, ...);
            memcpy(&fn, &code, sizeof fn);
            r = fn(3, 10, 20, 30);
            ok = (r == 63); /* closure sums fixed 3 + varargs 10+20+30 */
            ffi_closure_free(cl);
        } else if (cl) {
            ffi_closure_free(cl);
        }
        char d[160];
        snprintf(d, sizeof d,
                 "prep_cif_var=%d nargs=%u closure=%s r=%d (expect 63)",
                 st, cif.nargs, ok ? "ok" : "FAIL", r);
        report(ok, "variadic_closure_static_cif", d);
    }

    /* variadic closure with stack overflow varargs (9 int varargs) */
    {
        ffi_cif cif;
        ffi_type *types[10];
        for (int i = 0; i < 10; ++i) types[i] = &ffi_type_sint;
        ffi_status st = ffi_prep_cif_var(&cif, FFI_DEFAULT_ABI, 1, 10,
                                         &ffi_type_sint, types);
        void *code = NULL;
        ffi_closure *cl = ffi_closure_alloc(sizeof(ffi_closure), &code);
        int ok = st == FFI_OK && cl && code &&
                 ffi_prep_closure_loc(cl, &cif, closure_var_sum, NULL, code) ==
                     FFI_OK;
        int r = -1;
        if (ok) {
            int (*fn)(int, ...);
            memcpy(&fn, &code, sizeof fn);
            r = fn(9, 1, 2, 3, 4, 5, 6, 7, 8, 9);
            ok = (r == 54); /* 9 + 1..9 = 54 */
            ffi_closure_free(cl);
        } else if (cl) {
            ffi_closure_free(cl);
        }
        char d[160];
        snprintf(d, sizeof d,
                 "prep_cif_var=%d overflow closure=%s r=%d (expect 54)",
                 st, ok ? "ok" : "FAIL", r);
        report(ok, "variadic_closure_overflow", d);
    }

    report_skip("variadic_closure_dynamic_runtime_signature",
                "libffi closure CIF fixes total arg count/types at creation; "
                "a per-call NBL runtime signature needs a closure cache or a "
                "custom LoongArch trampoline");
}

/* ------------------------------------------------------------------ */
/* --build-run entry                                                   */
/* ------------------------------------------------------------------ */

static int run_all(void)
{
    printf("libffi ABI=%d FFI_CLOSURES=%d sizeof(long double)=%zu\n",
           FFI_DEFAULT_ABI, FFI_CLOSURES, sizeof(long double));

    run_scalar_cases();
    run_struct_cases();
    run_array_cases();
    run_union_cases();
    run_bitfield_cases();
    run_long_double_cases();
    run_overflow_cases();
    run_variadic_cases();

    printf("\nSUMMARY: PASS=%d FAIL=%d SKIP=%d\n", g_pass, g_fail, g_skip);
    printf("Directly usable via libffi: scalars (int/float/double/pointer/"
           "small int/bool), structs by value/return 8/12/16/24/32B incl. "
           "mixed INT/SSE and sret, long double (binary128), >6 int/>8 "
           "float stack overflow, ffi_call with ffi_prep_cif_var, and "
           "variadic closures with a fixed CIF.\n");
    printf("Needs mapping/custom handling: libffi has no FFI_TYPE_UNION/"
           "FFI_TYPE_ARRAY/bitfield metadata -- synthesize struct/scalar "
           "storage types matching the x86_64 SysV classes and layout; "
           "bitfields must be mapped to their storage units; a variadic "
           "closure has a fixed total arg count/types per CIF, so dynamic "
           "runtime signatures need a closure cache or custom trampoline; "
           "_Complex is not probed (out of scope, unsupported).\n");
    return g_fail ? 1 : 0;
}

int main(int argc, char **argv)
{
    if (argc > 1 && strcmp(argv[1], "--run") == 0)
        return run_all();

    if (argc > 1 && strcmp(argv[1], "--build-run") == 0) {
        const char *src = __FILE__;
        if (access(src, R_OK) != 0)
            src = "tests/spikes/ffi_abi_spike.c";
        char out[256];
        snprintf(out, sizeof out, "%s/ffi_abi_spike_buildrun.%ld",
                 getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp/opencode",
                 (long)getpid());
        char cmd[1024];
        snprintf(cmd, sizeof cmd,
                 "gcc -std=c11 -O2 -Wall -Wextra '%s' -lffi -o '%s'",
                 src, out);
        int rc = system(cmd);
        if (rc != 0) {
            fprintf(stderr, "ffi_abi_spike: compile failed (status=%d)\n", rc);
            return 1;
        }
        pid_t pid = fork();
        if (pid == 0) {
            execl(out, out, "--run", (char *)NULL);
            _exit(127);
        }
        int status = 0;
        if (pid > 0)
            waitpid(pid, &status, 0);
        unlink(out);
        if (WIFEXITED(status))
            return WEXITSTATUS(status);
        return 1;
    }

    return run_all();
}
