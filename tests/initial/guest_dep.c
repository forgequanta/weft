/*
 * guest_dep.c -- x86_64 guest library that depends on guest_dep_b.so through
 * DT_NEEDED ($ORIGIN RPATH/RUNPATH) for the loader initial suite.
 *
 * The library exercises:
 *   - cross-DSO calls into guest_dep_b.so (function, global, TLS, weak, IFUNC,
 *     versioned symbol)
 *   - TLS models global-dynamic, local-dynamic, initial-exec (local-exec in a
 *     shared object is only compiled when the toolchain supports it via
 *     WEFT_HAVE_TLS_LE)
 *   - constructor/destructor and atexit cleanup order
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdlib.h>
#include <unistd.h>

extern int dep_b_value(void);
extern int dep_b_global;
extern __thread int dep_b_tls;
extern int dep_b_get_ctor_count(void);
extern int dep_b_get_dtor_count(void);
extern int dep_b_weak_fn(void) __attribute__((weak));
#if WEFT_HAVE_IFUNC
extern int dep_b_ifunc(void);
#endif
#if WEFT_HAVE_SYMBOL_VERSION
extern int dep_b_versioned(void);
#endif
extern int dep_missing_weak_fn(void) __attribute__((weak));

static void event_write(char c)
{
    const char *path = getenv("WEFT_LOADER_EVENT_LOG");
    int fd;
    if (path == NULL || path[0] == '\0') {
        return;
    }
    fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd < 0) {
        return;
    }
    (void)write(fd, &c, 1);
    (void)close(fd);
}

__thread int dep_tls_gd __attribute__((tls_model("global-dynamic"))) = 100;
__thread int dep_tls_ld __attribute__((tls_model("local-dynamic"))) = 200;
__thread int dep_tls_ie __attribute__((tls_model("initial-exec"))) = 300;
#if WEFT_HAVE_TLS_LE
__thread int dep_tls_le __attribute__((tls_model("local-exec"))) = 400;
#endif

volatile int dep_ctor_count = 0;
volatile int dep_dtor_count = 0;
volatile int dep_atexit_count = 0;
volatile int dep_ctor_saw_b = 0;

int dep_call_b(void)
{
    return dep_b_value() + 1;
}

int dep_get_b_global(void)
{
    return dep_b_global;
}

int dep_call_b_weak(void)
{
    return dep_b_weak_fn != NULL ? dep_b_weak_fn() : -1;
}

int dep_missing_weak_is_null(void)
{
    return dep_missing_weak_fn == NULL ? 1 : 0;
}

int dep_swap_b_tls(int value)
{
    int old = dep_b_tls;
    dep_b_tls = value;
    return old;
}

int dep_get_b_tls(void)
{
    return dep_b_tls;
}

#if WEFT_HAVE_IFUNC
int dep_call_b_ifunc(void)
{
    return dep_b_ifunc();
}
#endif

#if WEFT_HAVE_SYMBOL_VERSION
int dep_call_b_versioned(void)
{
    return dep_b_versioned();
}
#endif

int dep_tls_swap_gd(int value)
{
    int old = dep_tls_gd;
    dep_tls_gd = value;
    return old;
}

int dep_tls_get_gd(void)
{
    return dep_tls_gd;
}

int dep_tls_swap_ld(int value)
{
    int old = dep_tls_ld;
    dep_tls_ld = value;
    return old;
}

int dep_tls_get_ld(void)
{
    return dep_tls_ld;
}

int dep_tls_swap_ie(int value)
{
    int old = dep_tls_ie;
    dep_tls_ie = value;
    return old;
}

int dep_tls_get_ie(void)
{
    return dep_tls_ie;
}

#if WEFT_HAVE_TLS_LE
int dep_tls_swap_le(int value)
{
    int old = dep_tls_le;
    dep_tls_le = value;
    return old;
}

int dep_tls_get_le(void)
{
    return dep_tls_le;
}
#endif

int dep_tls_sum(void)
{
    int sum = dep_tls_gd + dep_tls_ld + dep_tls_ie;
#if WEFT_HAVE_TLS_LE
    sum += dep_tls_le;
#endif
    return sum;
}

static void dep_atexit_handler(void)
{
    dep_atexit_count++;
    event_write('X');
}

__attribute__((constructor)) static void dep_ctor(void)
{
    event_write('A');
    dep_ctor_count++;
    /* Dependency constructors must have run before ours. */
    dep_ctor_saw_b = dep_b_get_ctor_count() > 0 ? 1 : 0;
    atexit(dep_atexit_handler);
}

__attribute__((destructor)) static void dep_dtor(void)
{
    event_write('a');
    dep_dtor_count++;
}

int dep_get_ctor_count(void)
{
    return dep_ctor_count;
}

int dep_get_dtor_count(void)
{
    return dep_dtor_count;
}

int dep_get_atexit_count(void)
{
    return dep_atexit_count;
}

int dep_ctor_saw_b_ready(void)
{
    return dep_ctor_saw_b;
}
