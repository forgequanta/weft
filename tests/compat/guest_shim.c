/*
 * x86_64 guest fixture for the generated-style NBL shim swap test.
 *
 * Exported functions and NBL signatures:
 *   const char *shim_hello(void)                         pFv
 *   int shim_add(int a, int b)                           iFii
 *   char *shim_str_dup(const char *s)                    pFp
 *   void shim_free_str(char *p)                          vFp
 *   long double shim_ld_exact(void)                      DFv
 *   struct Pair shim_make_pair(int a, double b)          H{id}Fid
 *   double shim_pair_sum(struct Pair p)                  dFH{id}
 *   int shim_call_cb(int (*f)(int,int), int a, int b)    iFpii
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

struct Pair {
    int32_t a;
    double b;
};

__attribute__((visibility("default")))
const char *shim_hello(void)
{
    return "hello from x86_64 shim";
}

__attribute__((visibility("default")))
int shim_add(int a, int b)
{
    return a + b;
}

__attribute__((visibility("default")))
char *shim_str_dup(const char *s)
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
void shim_free_str(char *p)
{
    free(p);
}

__attribute__((visibility("default")))
long double shim_ld_exact(void)
{
    /* 1 + 2^-60 is exact in x87 80-bit and IEEE binary128; double rounding
     * (as in NBL 0.8.53) loses the low term. */
    return 1.0L + 0x1p-60L;
}

__attribute__((visibility("default")))
struct Pair shim_make_pair(int a, double b)
{
    struct Pair p;
    p.a = a;
    p.b = b;
    return p;
}

__attribute__((visibility("default")))
double shim_pair_sum(struct Pair p)
{
    return (double)p.a + p.b;
}

__attribute__((visibility("default")))
int shim_call_cb(int (*f)(int, int), int a, int b)
{
    if (f == NULL)
        return -1000;
    return f(a, b);
}
