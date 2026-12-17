/*
 * Spike: verify libffi closures and ffi_call on LoongArch64 (task 2.1).
 *
 * Exercises:
 *   - ffi_closure_alloc + ffi_prep_closure_loc
 *   - host-callable closures with int, double, pointer and small-struct
 *     arguments/return values
 *   - ffi_call invoking native C functions
 */
#include <ffi.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static int g_failures = 0;

#define CHECK(cond, msg)                                                      \
    do {                                                                      \
        if (cond) {                                                           \
            printf("[PASS] %s\n", (msg));                                     \
        } else {                                                              \
            printf("[FAIL] %s\n", (msg));                                     \
            ++g_failures;                                                     \
        }                                                                     \
    } while (0)

#ifndef FFI_CLOSURES
#error "FFI_CLOSURES is not defined"
#endif

typedef int (*int_binop_fn)(int, int);
typedef double (*double_binop_fn)(double, double);
typedef const char *(*str_shift_fn)(const char *, int);
typedef struct {
    int a;
    int b;
} IntPair;
typedef IntPair (*pair_fn)(IntPair, int);

/* ---- closure callbacks ---- */

static void closure_int(ffi_cif *cif, void *ret, void **args, void *userdata)
{
    (void)cif;
    (void)userdata;
    int a = *(int *)args[0];
    int b = *(int *)args[1];
    *(int *)ret = a * 10 + b;
}

static void closure_double(ffi_cif *cif, void *ret, void **args,
                           void *userdata)
{
    (void)cif;
    (void)userdata;
    double a = *(double *)args[0];
    double b = *(double *)args[1];
    *(double *)ret = a * 2.0 + b * 0.5;
}

static void closure_str_shift(ffi_cif *cif, void *ret, void **args,
                              void *userdata)
{
    (void)cif;
    (void)userdata;
    const char *p = *(const char **)args[0];
    int n = *(int *)args[1];
    *(const char **)ret = p + n;
}

static void closure_pair(ffi_cif *cif, void *ret, void **args, void *userdata)
{
    (void)cif;
    (void)userdata;
    IntPair in = *(IntPair *)args[0];
    int scale = *(int *)args[1];
    IntPair out;
    out.a = in.a + scale;
    out.b = in.b * scale;
    *(IntPair *)ret = out;
}

/* ---- native functions invoked through ffi_call ---- */

static int native_sub(int a, int b)
{
    return a * 7 - b;
}

static double native_mix(double a, int b)
{
    return a * 3.0 + (double)b;
}

static IntPair native_pair(IntPair in, int k)
{
    IntPair out = {in.a - k, in.b + k};
    return out;
}

static int make_closure(void **code_out, ffi_closure **cl_out, ffi_cif *cif,
                        ffi_type **types, unsigned nargs, ffi_type *rtype,
                        void (*fn)(ffi_cif *, void *, void **, void *))
{
#if FFI_CLOSURES
    *cl_out = (ffi_closure *)ffi_closure_alloc(sizeof(ffi_closure), code_out);
    if (!*cl_out || !*code_out) {
        printf("ffi_closure_alloc failed\n");
        return -1;
    }
    if (ffi_prep_cif(cif, FFI_DEFAULT_ABI, nargs, rtype, types) != FFI_OK) {
        printf("ffi_prep_cif failed\n");
        ffi_closure_free(*cl_out);
        *cl_out = NULL;
        return -1;
    }
    if (ffi_prep_closure_loc(*cl_out, cif, fn, NULL, *code_out) != FFI_OK) {
        printf("ffi_prep_closure_loc failed\n");
        ffi_closure_free(*cl_out);
        *cl_out = NULL;
        return -1;
    }
    return 0;
#else
    (void)code_out; (void)cl_out; (void)cif; (void)types; (void)nargs;
    (void)rtype; (void)fn;
    return -2;
#endif
}

int main(void)
{
    printf("libffi ABI=%d, FFI_CLOSURES=%d\n", FFI_DEFAULT_ABI,
           FFI_CLOSURES);
    CHECK(FFI_CLOSURES == 1, "libffi closures available (FFI_CLOSURES=1)");

#if FFI_CLOSURES
    /* ---------------- closure: int(int, int) ---------------- */
    {
        ffi_cif cif;
        ffi_type *types[] = {&ffi_type_sint, &ffi_type_sint};
        ffi_closure *cl = NULL;
        void *code = NULL;
        if (make_closure(&code, &cl, &cif, types, 2, &ffi_type_sint,
                         closure_int) == 0) {
            int_binop_fn fn;
            memcpy(&fn, &code, sizeof(fn));
            int r = fn(7, 5);
            CHECK(r == 75, "closure int(7,5) == 75");
            ffi_closure_free(cl);
        } else {
            CHECK(0, "int closure setup");
        }
    }

    /* ---------------- closure: double(double, double) ---------------- */
    {
        ffi_cif cif;
        ffi_type *types[] = {&ffi_type_double, &ffi_type_double};
        ffi_closure *cl = NULL;
        void *code = NULL;
        if (make_closure(&code, &cl, &cif, types, 2, &ffi_type_double,
                         closure_double) == 0) {
            double_binop_fn fn;
            memcpy(&fn, &code, sizeof(fn));
            double r = fn(1.5, 4.0);
            CHECK(r == 5.0, "closure double(1.5,4.0) == 5.0");
            ffi_closure_free(cl);
        } else {
            CHECK(0, "double closure setup");
        }
    }

    /* ---------------- closure: const char*(const char*, int) ---------- */
    {
        ffi_cif cif;
        ffi_type *types[] = {&ffi_type_pointer, &ffi_type_sint};
        ffi_closure *cl = NULL;
        void *code = NULL;
        if (make_closure(&code, &cl, &cif, types, 2, &ffi_type_pointer,
                         closure_str_shift) == 0) {
            str_shift_fn fn;
            memcpy(&fn, &code, sizeof(fn));
            const char *s = fn("hello world", 6);
            CHECK(strcmp(s, "world") == 0,
                  "closure pointer arg/return (\"hello world\"+6 == \"world\")");
            ffi_closure_free(cl);
        } else {
            CHECK(0, "pointer closure setup");
        }
    }

    /* ---------------- closure: IntPair(IntPair, int) ---------------- */
    {
        ffi_cif cif;
        ffi_type *pair_elems[] = {&ffi_type_sint, &ffi_type_sint, NULL};
        ffi_type pair_type;
        memset(&pair_type, 0, sizeof(pair_type));
        pair_type.size = 0;
        pair_type.alignment = 0;
        pair_type.type = FFI_TYPE_STRUCT;
        pair_type.elements = pair_elems;

        ffi_type *types[] = {&pair_type, &ffi_type_sint};
        ffi_closure *cl = NULL;
        void *code = NULL;
        if (make_closure(&code, &cl, &cif, types, 2, &pair_type,
                         closure_pair) == 0) {
            pair_fn fn;
            memcpy(&fn, &code, sizeof(fn));
            IntPair in = {11, 6};
            IntPair out = fn(in, 3);
            CHECK(out.a == 14 && out.b == 18,
                  "closure struct IntPair{11,6}(3) == {14,18}");
            ffi_closure_free(cl);
        } else {
            CHECK(0, "struct closure setup");
        }
    }

    /* ---------------- ffi_call: native int function ---------------- */
    {
        ffi_cif cif;
        ffi_type *types[] = {&ffi_type_sint, &ffi_type_sint};
        int a = 9, b = 4, ret = 0;
        void *args[] = {&a, &b};
        if (ffi_prep_cif(&cif, FFI_DEFAULT_ABI, 2, &ffi_type_sint, types) ==
            FFI_OK) {
            ffi_call(&cif, FFI_FN(native_sub), &ret, args);
            CHECK(ret == 59, "ffi_call native_sub(9,4) == 59");
        } else {
            CHECK(0, "ffi_call int cif setup");
        }
    }

    /* ---------------- ffi_call: native double function ---------------- */
    {
        ffi_cif cif;
        ffi_type *types[] = {&ffi_type_double, &ffi_type_sint};
        double a = 2.5;
        int b = 7;
        double ret = 0.0;
        void *args[] = {&a, &b};
        if (ffi_prep_cif(&cif, FFI_DEFAULT_ABI, 2, &ffi_type_double, types) ==
            FFI_OK) {
            ffi_call(&cif, FFI_FN(native_mix), &ret, args);
            CHECK(ret == 14.5, "ffi_call native_mix(2.5,7) == 14.5");
        } else {
            CHECK(0, "ffi_call double cif setup");
        }
    }

    /* ---------------- ffi_call: native struct return ---------------- */
    {
        ffi_cif cif;
        ffi_type *pair_elems[] = {&ffi_type_sint, &ffi_type_sint, NULL};
        ffi_type pair_type;
        memset(&pair_type, 0, sizeof(pair_type));
        pair_type.size = 0;
        pair_type.alignment = 0;
        pair_type.type = FFI_TYPE_STRUCT;
        pair_type.elements = pair_elems;
        ffi_type *types[] = {&pair_type, &ffi_type_sint};
        IntPair in = {20, 5}, ret = {0, 0};
        int k = 4;
        void *args[] = {&in, &k};
        if (ffi_prep_cif(&cif, FFI_DEFAULT_ABI, 2, &pair_type, types) ==
            FFI_OK) {
            ffi_call(&cif, FFI_FN(native_pair), &ret, args);
            CHECK(ret.a == 16 && ret.b == 9,
                  "ffi_call native_pair({20,5},4) == {16,9}");
        } else {
            CHECK(0, "ffi_call struct cif setup");
        }
    }
#else
    CHECK(0, "libffi closures unavailable on this platform");
#endif

    if (g_failures == 0)
        printf("ffi_closure: ALL PASS\n");
    else
        printf("ffi_closure: %d FAILURE(S)\n", g_failures);
    return g_failures ? 1 : 0;
}
