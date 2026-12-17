/*
 * x86_64 guest fixture for the Weft exit semantics suite (task 2.6).
 *
 * Exports:
 *   int  spin_work(int iters)                         iFi
 *   void call_exit(int code)                          vFi
 *   void exit_atexit(int code, const char *path)      vFip
 *   void exit_cxa_atexit(int code, const char *path)  vFip
 *   void exit_underscore(int code, const char *path)  vFip
 *   void exit_upper(int code, const char *path)       vFip
 *   void exit_reentrant(int outer, int inner, path)   vFiip
 *   void exit_then_mark(int code, const char *path)   vFip
 */
#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern int __cxa_atexit(void (*func)(void *), void *arg, void *dso_handle);

static volatile uint64_t g_sink;
static const char *g_atexit_path = NULL;
static const char *g_reentrant_path = NULL;
static int g_reentrant_inner = 0;

static void write_char(const char *path, char c)
{
    if (path == NULL)
        return;
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd >= 0) {
        ssize_t n = write(fd, &c, 1);
        (void)n;
        close(fd);
    }
}

int spin_work(int iterations)
{
    uint64_t acc = 0x123456789abcdef0ULL;
    int i;
    for (i = 0; i < iterations; i++) {
        void *p;
        acc = acc * 6364136223846793005ULL + (uint64_t)i
            + 1442695040888963407ULL;
        p = malloc(64 + (size_t)(i & 127));
        if (p != NULL) {
            memset(p, (int)(acc & 0xff), 64);
            free(p);
        }
        if ((i & 255) == 0)
            g_sink ^= acc;
    }
    return (int)acc;
}

void call_exit(int code)
{
    exit(code);
}

static void atexit_cb(void)
{
    write_char(g_atexit_path, 'X');
}

static void cxa_atexit_cb(void *arg)
{
    write_char((const char *)arg, 'C');
}

void exit_atexit(int code, const char *path)
{
    g_atexit_path = path;
    atexit(atexit_cb);
    exit(code);
}

void exit_cxa_atexit(int code, const char *path)
{
    __cxa_atexit(cxa_atexit_cb, (void *)path, NULL);
    exit(code);
}

void exit_underscore(int code, const char *path)
{
    g_atexit_path = path;
    atexit(atexit_cb);
    _exit(code);
}

void exit_upper(int code, const char *path)
{
    g_atexit_path = path;
    atexit(atexit_cb);
    _Exit(code);
}

static void reentrant_cb(void)
{
    write_char(g_reentrant_path, 'H');
    exit(g_reentrant_inner);
}

void exit_reentrant(int outer_code, int inner_code, const char *path)
{
    g_reentrant_path = path;
    g_reentrant_inner = inner_code;
    atexit(reentrant_cb);
    exit(outer_code);
}

void exit_then_mark(int code, const char *path)
{
    /* Call through a volatile function pointer so the compiler does not treat
     * the exit() call as noreturn and drop the following marker write. This
     * exercises WEFT_EXIT_RETURN_ERROR returning to the caller. */
    void (*volatile exit_fn)(int) = exit;
    exit_fn(code);
    write_char(path, 'R');
}
