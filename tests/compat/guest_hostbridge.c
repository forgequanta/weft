/*
 * x86_64 guest fixture for the optional NBL-compat layer test.
 *
 * References undefined host symbols `shim_host_symbol` (function) and
 * `shim_host_data` (data) so the test exercises name-based hostfunc/hostdata
 * resolution as well as pointer callbacks and variadic host functions.
 *
 * Exported functions and NBL signatures:
 *   const char *hb_hello(void)                             pFv
 *   int hb_add(int,int)                                    iFii
 *   char *hb_str_dup(const char*)                          pFp
 *   void hb_free_str(char*)                                vFp
 *   long double hb_ld_exact(void)                          DFv
 *   struct Pair hb_make_pair(int,double)                   H{id}Fid
 *   double hb_pair_sum(struct Pair)                        dFH{id}
 *   int hb_call_host_symbol(int)                           iFi
 *   int hb_read_host_data(void)                            iFv
 *   void hb_write_host_data(int)                           vFi
 *   int hb_call_va_fixed(int(*)(int,int,...),int,int,int)  iFpiii
 *   int hb_call_va_fmt(int(*)(const char*,...),const char*,int,int) iFppii
 *   int hb_call_va_ap(int(*)(const char*,va_list),const char*,int,int) iFppii
 *   int hb_call_va_null(int(*)(int,...),int,const char*,const char*,const char*) iFpippp
 */
#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

struct Pair {
    int32_t a;
    double b;
};

extern int shim_host_symbol(int x);
extern int shim_host_data;

__attribute__((visibility("default")))
const char *hb_hello(void)
{
    return "hello from x86_64 hostbridge";
}

__attribute__((visibility("default")))
int hb_add(int a, int b)
{
    return a + b;
}

__attribute__((visibility("default")))
char *hb_str_dup(const char *s)
{
    size_t n;
    char *p;
    if (s == NULL)
        return NULL;
    n = strlen(s) + 1;
    p = (char *)malloc(n);
    if (p != NULL)
        memcpy(p, s, n);
    return p;
}

__attribute__((visibility("default")))
void hb_free_str(char *p)
{
    free(p);
}

__attribute__((visibility("default")))
long double hb_ld_exact(void)
{
    return 1.0L + 0x1p-60L;
}

__attribute__((visibility("default")))
struct Pair hb_make_pair(int a, double b)
{
    struct Pair p;
    p.a = a;
    p.b = b;
    return p;
}

__attribute__((visibility("default")))
double hb_pair_sum(struct Pair p)
{
    return (double)p.a + p.b;
}

__attribute__((visibility("default")))
int hb_call_host_symbol(int x)
{
    return shim_host_symbol(x);
}

__attribute__((visibility("default")))
int hb_read_host_data(void)
{
    return shim_host_data;
}

__attribute__((visibility("default")))
void hb_write_host_data(int v)
{
    shim_host_data = v;
}

__attribute__((visibility("default")))
int hb_call_va_fixed(int (*f)(int, int, ...), int a, int b, int c)
{
    if (f == NULL)
        return -1;
    return f(a, b, c);
}

__attribute__((visibility("default")))
int hb_call_va_fmt(int (*f)(const char *, ...), const char *fmt, int a, int b)
{
    if (f == NULL)
        return -1;
    return f(fmt, a, b);
}

static int hb_va_ap_helper(int (*f)(const char *, va_list), const char *fmt,
                           ...)
{
    va_list ap;
    int r;
    va_start(ap, fmt);
    r = f(fmt, ap);
    va_end(ap);
    return r;
}

__attribute__((visibility("default")))
int hb_call_va_ap(int (*f)(const char *, va_list), const char *fmt, int a,
                  int b)
{
    if (f == NULL)
        return -1;
    return hb_va_ap_helper(f, fmt, a, b);
}

__attribute__((visibility("default")))
int hb_call_va_null(int (*f)(int, ...), int tag, const char *a, const char *b,
                    const char *c)
{
    if (f == NULL)
        return -1;
    return f(tag, a, b, c);
}
