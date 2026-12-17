/*
 * x86_64 SysV variadic / va_list guest fixture for Weft (task 3.6, red).
 *
 * All results and formatted output are deterministic.  The host runner calls
 * the variadic functions with concrete signatures describing each call's
 * actual fixed + variadic argument types (equivalent to the x86_64 ABI of the
 * variadic callee, including AL vector-register count), and also exercises
 * direct 'A' va_list entry points with a hand-built x86_64 va_list.
 */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define WEFT_EXPORT __attribute__((visibility("default")))

static char g_va_buf[512];
static size_t g_va_len;

static void out_reset(void)
{
    g_va_len = 0;
    g_va_buf[0] = '\0';
}

static void out_char(char c)
{
    if (g_va_len + 1 < sizeof(g_va_buf)) {
        g_va_buf[g_va_len++] = c;
        g_va_buf[g_va_len] = '\0';
    }
}

static void out_str(const char *s)
{
    if (s == NULL)
        s = "(null)";
    while (*s)
        out_char(*s++);
}

static void out_ull(unsigned long long v)
{
    char tmp[32];
    size_t n = 0;
    if (v == 0) {
        out_char('0');
        return;
    }
    while (v > 0 && n < sizeof(tmp)) {
        tmp[n++] = (char)('0' + (v % 10));
        v /= 10;
    }
    while (n > 0)
        out_char(tmp[--n]);
}

static void out_ll(long long v)
{
    if (v < 0) {
        out_char('-');
        out_ull((unsigned long long)(-(v + 1)) + 1ULL);
    } else {
        out_ull((unsigned long long)v);
    }
}

static void out_2f(double v)
{
    unsigned long long scaled;
    unsigned frac;
    if (v < 0.0) {
        out_char('-');
        v = -v;
    }
    scaled = (unsigned long long)(v * 100.0 + 0.5);
    out_ull(scaled / 100ULL);
    out_char('.');
    frac = (unsigned)(scaled % 100ULL);
    out_char((char)('0' + frac / 10));
    out_char((char)('0' + frac % 10));
}

/* pFv: last formatted output buffer produced by va_mix/va_mix_v. */
WEFT_EXPORT const char *va_last_output(void)
{
    return g_va_buf;
}

/* Hand-written va_arg sum of `count` ints.  0/4/8/12 callers in runner. */
WEFT_EXPORT int va_sum(int count, ...)
{
    va_list ap;
    int i;
    int sum = 0;

    if (count <= 0)
        return 0;
    va_start(ap, count);
    for (i = 0; i < count; i++)
        sum += va_arg(ap, int);
    va_end(ap);
    return sum;
}

/* Direct va_list consumer, exported with NBL 'A': iFiA. */
WEFT_EXPORT int va_sum_va(int count, va_list ap)
{
    int i;
    int sum = 0;
    for (i = 0; i < count; i++)
        sum += va_arg(ap, int);
    return sum;
}

/* Forwards its variadic int list through a va_list to va_sum_va, +100. */
WEFT_EXPORT int va_forward(int count, ...)
{
    va_list ap;
    int r;

    va_start(ap, count);
    r = va_sum_va(count, ap);
    va_end(ap);
    return r + 100;
}

/* Long variadic int list crossing the x86_64 GP register save area. */
WEFT_EXPORT int va_many(int n, ...)
{
    va_list ap;
    int i;
    int sum = 0;

    va_start(ap, n);
    for (i = 0; i < n; i++)
        sum += va_arg(ap, int);
    va_end(ap);
    return sum;
}

/*
 * Deterministic printf-style formatter implemented by hand with va_arg.
 * Supports %d, %s, %.2f and %lld (plus %%).  Returns output length; output is
 * available through va_last_output().
 */
WEFT_EXPORT int va_mix(const char *fmt, ...)
{
    va_list ap;
    const char *p;

    out_reset();
    va_start(ap, fmt);
    p = fmt;
    while (*p) {
        if (*p != '%') {
            out_char(*p++);
            continue;
        }
        p++;
        if (*p == '%') {
            out_char('%');
            p++;
        } else if (p[0] == '.' && p[1] == '2' && p[2] == 'f') {
            double d = va_arg(ap, double);
            out_2f(d);
            p += 3;
        } else if (*p == 'd') {
            int v = va_arg(ap, int);
            out_ll((long long)v);
            p++;
        } else if (*p == 's') {
            const char *s = va_arg(ap, const char *);
            out_str(s);
            p++;
        } else if (p[0] == 'l' && p[1] == 'l' && p[2] == 'd') {
            long long v = va_arg(ap, long long);
            out_ll(v);
            p += 3;
        } else {
            out_char('%');
            if (*p)
                out_char(*p++);
        }
    }
    va_end(ap);
    return (int)g_va_len;
}

/* Direct va_list entry implemented with libc vsnprintf, exported as iFpA. */
WEFT_EXPORT int va_mix_v(const char *fmt, va_list ap)
{
    int n = vsnprintf(g_va_buf, sizeof(g_va_buf), fmt, ap);
    if (n < 0) {
        out_reset();
        return -1;
    }
    if (n >= (int)sizeof(g_va_buf)) {
        n = (int)sizeof(g_va_buf) - 1;
        g_va_buf[n] = '\0';
    }
    g_va_len = (size_t)n;
    return n;
}

/* libc vsnprintf path driven from a normal C variadic function. */
WEFT_EXPORT int va_mix_vsnprintf(const char *fmt, ...)
{
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = va_mix_v(fmt, ap);
    va_end(ap);
    return n;
}
