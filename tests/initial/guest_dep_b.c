/*
 * guest_dep_b.c -- x86_64 guest library used as the DT_NEEDED dependency of
 * guest_dep.c in the loader initial suite.
 *
 * The library exercises:
 *   - exported functions and global data
 *   - TLS (global-dynamic plus explicitly modeled TLS variable)
 *   - constructors / destructors with observable event log
 *   - weak defined / weak undefined symbols
 *   - GNU IFUNC (when WEFT_HAVE_IFUNC is defined)
 *   - symbol versioning (when WEFT_HAVE_SYMBOL_VERSION is defined)
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdlib.h>
#include <unistd.h>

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

int dep_b_global = 7;

__thread int dep_b_tls __attribute__((tls_model("global-dynamic"))) = 9;

volatile int dep_b_ctor_count = 0;
volatile int dep_b_dtor_count = 0;

int dep_b_value(void)
{
    return 41;
}

int dep_b_get_global(void)
{
    return dep_b_global;
}

int dep_b_swap_tls(int value)
{
    int old = dep_b_tls;
    dep_b_tls = value;
    return old;
}

int dep_b_get_tls(void)
{
    return dep_b_tls;
}

/* Weak definition that is still resolvable by dependent libraries. */
int dep_b_weak_fn(void) __attribute__((weak));
int dep_b_weak_fn(void)
{
    return 123;
}

/* Weak undefined reference: must resolve to NULL (0) and not crash. */
extern int dep_b_missing_weak_fn(void) __attribute__((weak));
int dep_b_missing_weak_is_null(void)
{
    return dep_b_missing_weak_fn == NULL ? 1 : 0;
}

#if WEFT_HAVE_IFUNC
static int dep_b_ifunc_impl(void)
{
    return 77;
}

static void *dep_b_ifunc_resolver(void)
{
    return (void *)dep_b_ifunc_impl;
}

int dep_b_ifunc(void) __attribute__((ifunc("dep_b_ifunc_resolver")));
#endif

#if WEFT_HAVE_SYMBOL_VERSION
int dep_b_versioned_impl(void)
{
    return 5;
}
__asm__(".symver dep_b_versioned_impl, dep_b_versioned@@WEFT_1.0");
#endif

__attribute__((constructor)) static void dep_b_ctor(void)
{
    event_write('B');
    dep_b_ctor_count++;
}

__attribute__((destructor)) static void dep_b_dtor(void)
{
    event_write('b');
    dep_b_dtor_count++;
}

int dep_b_get_ctor_count(void)
{
    return dep_b_ctor_count;
}

int dep_b_get_dtor_count(void)
{
    return dep_b_dtor_count;
}
