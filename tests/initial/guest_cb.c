/*
 * x86_64 guest fixture for the host-bridge callback suite (task 4.3).
 *
 * Built with:
 *   tests/initial/build_guest.sh tests/initial/guest_cb.c <out.so> -pthread
 *
 * Exported functions and their NBL-style signatures:
 *
 *   int         cb_scalar(int (*f)(int,int), int a, int b)                iFpii
 *   double      cb_float(double (*f)(double,float), double a, float b)    dFpdf
 *   const char *cb_string(const char *(*f)(const char *), const char *s)  pFpp
 *   int         cb_multi(int n, int (*fns[])(int))                        iFip
 *   int         cb_four(int (*f0)(int), int (*f1)(int),
 *                      int (*f2)(int), int (*f3)(int), int x)             iFppppi
 *   int         cb_eight(int (*f0)(int), ..., int (*f7)(int), int x)      iFppppppppi
 *   int         cb_reenter(int (*f)(int), int depth, int x)               iFpii
 *   int         cb_threads(int (*f)(int), int nthreads, int iters)        iFpii
 *   int         cb_background(int (*f)(int), int x)                       iFpi
 *   struct Pair cb_struct(struct Pair (*f)(struct Pair), struct Pair in)  H{id}FpH{id}
 *   void        cb_inout(int (*f)(int*), int *val)                        vFpp
 *   int         cb_null(int (*f)(int), int x)                             iFpi
 *   int         cb_va_call(int (*f)(int,int,...), int a, int b, int c)    iFpiii
 *   int         cb_va_null(int (*f)(int,...), int tag,
 *                         const char *a, const char *b, const char *c)    iFpippp
 *   int         cb_va_arg(int (*f)(void*,void*,const char*,void*,va_list),
 *                        void *p0, void *p1, const char *fmt, void *p3,
 *                        int a, double d)                                 iFpppppid
 *
 * NULL callback contract:
 *   - cb_multi / cb_four / cb_eight return -1 for invalid count/array or
 *     -(100 + index) when the callback at that index is NULL, without
 *     invoking any callback.
 *   - cb_null returns -1000 when f is NULL.
 *   - cb_va_call / cb_va_null return -1 when f is NULL.
 *   - cb_struct returns {-1, -1.0} when f is NULL.
 *   - cb_inout does nothing when f or val is NULL.
 *   - cb_scalar / cb_float / cb_string return safe defaults when f is NULL.
 */

#include <pthread.h>
#include <stdarg.h>
#include <stddef.h>
#include <string.h>
#include <time.h>

struct Pair {
    int a;
    double b;
};

int cb_scalar(int (*f)(int, int), int a, int b)
{
    if (f == NULL) {
        return -1000;
    }
    return f(a, b);
}

double cb_float(double (*f)(double, float), double a, float b)
{
    if (f == NULL) {
        return -1000.0;
    }
    return f(a, b);
}

const char *cb_string(const char *(*f)(const char *), const char *s)
{
    if (f == NULL) {
        return "(null-fn)";
    }
    return f(s);
}

int cb_multi(int n, int (*fns[])(int))
{
    int i;
    int sum = 0;

    if (fns == NULL || n <= 0) {
        return -1;
    }
    for (i = 0; i < n; i++) {
        if (fns[i] == NULL) {
            return -100 - i;
        }
    }
    for (i = 0; i < n; i++) {
        sum += fns[i](i);
    }
    return sum;
}

int cb_four(int (*f0)(int), int (*f1)(int), int (*f2)(int), int (*f3)(int),
            int x)
{
    int (*fns[4])(int) = { f0, f1, f2, f3 };
    int i;
    int sum = 0;

    for (i = 0; i < 4; i++) {
        if (fns[i] == NULL) {
            return -100 - i;
        }
    }
    for (i = 0; i < 4; i++) {
        sum += fns[i](x);
    }
    return sum;
}

int cb_eight(int (*f0)(int), int (*f1)(int), int (*f2)(int), int (*f3)(int),
             int (*f4)(int), int (*f5)(int), int (*f6)(int), int (*f7)(int),
             int x)
{
    int (*fns[8])(int) = { f0, f1, f2, f3, f4, f5, f6, f7 };
    int i;
    int sum = 0;

    for (i = 0; i < 8; i++) {
        if (fns[i] == NULL) {
            return -100 - i;
        }
    }
    for (i = 0; i < 8; i++) {
        sum += fns[i](x);
    }
    return sum;
}

/*
 * Calls the host callback once when depth > 0. Re-entrant nesting is driven
 * by the host callback, which calls back into this guest entry with a
 * decreasing depth.
 */
int cb_reenter(int (*f)(int), int depth, int x)
{
    if (f == NULL) {
        return -1;
    }
    if (depth <= 0) {
        return x;
    }
    return f(x);
}

struct cb_thread_arg {
    int (*f)(int);
    int tid;
    int iters;
    long long sum;
};

static void *cb_thread_worker(void *arg)
{
    struct cb_thread_arg *a = (struct cb_thread_arg *)arg;
    int i;

    a->sum = 0;
    for (i = 0; i < a->iters; i++) {
        int x = a->tid * 100000 + i;
        a->sum += (long long)a->f(x);
    }
    return NULL;
}

int cb_threads(int (*f)(int), int nthreads, int iters)
{
    pthread_t tids[64];
    struct cb_thread_arg args[64];
    int created = 0;
    int i;
    long long total = 0;

    if (f == NULL) {
        return -1;
    }
    if (nthreads <= 0 || nthreads > 64 || iters < 0) {
        return -2;
    }
    for (i = 0; i < nthreads; i++) {
        args[i].f = f;
        args[i].tid = i;
        args[i].iters = iters;
        args[i].sum = 0;
        if (pthread_create(&tids[i], NULL, cb_thread_worker, &args[i]) != 0) {
            int j;
            for (j = 0; j < created; j++) {
                pthread_join(tids[j], NULL);
            }
            return -3;
        }
        created++;
    }
    for (i = 0; i < created; i++) {
        if (pthread_join(tids[i], NULL) != 0) {
            return -4;
        }
        total += args[i].sum;
    }
    return (int)total;
}

struct cb_bg_arg {
    int (*f)(int);
    int x;
    int result;
};

static void *cb_bg_worker(void *p)
{
    struct cb_bg_arg *a = (struct cb_bg_arg *)p;
    struct timespec ts;

    ts.tv_sec = 0;
    ts.tv_nsec = 2 * 1000 * 1000; /* 2 ms */
    nanosleep(&ts, NULL);
    a->result = a->f(a->x);
    return NULL;
}

int cb_background(int (*f)(int), int x)
{
    pthread_t tid;
    struct cb_bg_arg arg;

    if (f == NULL) {
        return -1;
    }
    arg.f = f;
    arg.x = x;
    arg.result = -2;
    if (pthread_create(&tid, NULL, cb_bg_worker, &arg) != 0) {
        return -2;
    }
    if (pthread_join(tid, NULL) != 0) {
        return -3;
    }
    return arg.result;
}

struct Pair cb_struct(struct Pair (*f)(struct Pair), struct Pair in)
{
    struct Pair fallback;

    if (f == NULL) {
        fallback.a = -1;
        fallback.b = -1.0;
        return fallback;
    }
    return f(in);
}

void cb_inout(int (*f)(int *), int *val)
{
    if (f == NULL || val == NULL) {
        return;
    }
    (void)f(val);
}

int cb_null(int (*f)(int), int x)
{
    if (f == NULL) {
        return -1000;
    }
    return f(x);
}

int cb_va_call(int (*f)(int, int, ...), int a, int b, int c)
{
    if (f == NULL) {
        return -1;
    }
    return f(a, b, c);
}

int cb_va_null(int (*f)(int, ...), int tag, const char *a, const char *b,
               const char *c)
{
    if (f == NULL) {
        return -1;
    }
    return f(tag, a, b, c);
}

/* Selected-fixed-arg runtime-signature callback with a trailing x86_64
 * va_list ('A'): pass a guest va_list to a callback registered with
 * weft_register_hostfunc_with_callback_arg(). */
typedef int (*cb_va_arg_fn)(void *, void *, const char *, void *, va_list);

static int cb_va_arg_helper(cb_va_arg_fn f, void *p0, void *p1,
                            const char *fmt, void *p3, ...)
{
    va_list ap;
    int r;

    if (f == NULL) {
        return -1;
    }
    va_start(ap, p3);
    r = f(p0, p1, fmt, p3, ap);
    va_end(ap);
    return r;
}

int cb_va_arg(cb_va_arg_fn f, void *p0, void *p1, const char *fmt, void *p3,
              int a, double d)
{
    return cb_va_arg_helper(f, p0, p1, fmt, p3, a, d);
}
