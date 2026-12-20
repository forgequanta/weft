/*
 * x86_64 guest fixture for the Weft exit semantics suite (task 2.6/6.8).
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
 *   void exit_atexit_then_mark(int code, path)        vFip
 *   void tls_register_dtor(const char *path)          vFp
 *   void exit_two_threads_race(int delay_ms, path)    vFip
 *   void exit_register_threads(nthreads, per, path)   vFiip
 *   void cxa_finalize_threads(nthreads, per, path)    vFiip
 *   void cxa_finalize_while_register(n, per, path)    vFiip
 */
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern int __cxa_atexit(void (*func)(void *), void *arg, void *dso_handle);
extern int __cxa_finalize(void *dso_handle);
extern int __cxa_thread_atexit_impl(void (*func)(void *), void *obj,
                                    void *dso_symbol);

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

void exit_atexit_then_mark(int code, const char *path)
{
    g_atexit_path = path;
    atexit(atexit_cb);
    void (*volatile exit_fn)(int) = exit;
    exit_fn(code);
    write_char(path, 'R');
}

/* ---- Task 6.8 concurrency/TLS cleanup fixtures ---- */

/* TLS destructor registered through glibc's __cxa_thread_atexit_impl. The
 * destructor lives in this DSO; engine cleanup must run it before the DSO is
 * unmapped. */
static const char *g_tls_dtor_path = NULL;
static int g_tls_dtor_register_at_fini = 0;

static void tls_dtor_cb(void *arg)
{
    (void)arg;
    write_char(g_tls_dtor_path, 'T');
}

void tls_register_dtor(const char *path)
{
    g_tls_dtor_path = path;
    (void)__cxa_thread_atexit_impl(tls_dtor_cb, NULL, NULL);
}

__attribute__((destructor)) static void tls_register_dtor_at_fini(void)
{
    if (g_tls_dtor_register_at_fini && g_tls_dtor_path != NULL)
        (void)__cxa_thread_atexit_impl(tls_dtor_cb, NULL, NULL);
}

void tls_register_dtor_in_fini(const char *path)
{
    g_tls_dtor_path = path;
    g_tls_dtor_register_at_fini = 1;
}

/* Multi-thread exit race: one thread starts slow guest atexit cleanup, while
 * a second thread calls exit(42) after cleanup has started. The cleanup must
 * not be cut short by the second host exit(); marker must contain "SE". */
static volatile int g_two_cleanup_started;
static volatile int g_two_worker_ready;
static volatile int g_two_worker_ack;
static const char *g_two_path = NULL;
static int g_two_delay_us = 0;

static void two_thread_slow_cb(void)
{
    write_char(g_two_path, 'S');
    __atomic_store_n(&g_two_cleanup_started, 1, __ATOMIC_RELEASE);
    /* Wait until the competing thread is on the instruction immediately before
     * exit(42), then keep the cleanup in progress long enough for its host
     * exit() to race/truncate us if the global gate is broken. This removes
     * load-dependent false-green where S/E both complete before the worker
     * even reaches exit(). */
    while (!__atomic_load_n(&g_two_worker_ack, __ATOMIC_ACQUIRE))
        sched_yield();
    usleep((useconds_t)g_two_delay_us);
    write_char(g_two_path, 'E');
}

static void *two_thread_exit_worker(void *arg)
{
    (void)arg;
    __atomic_store_n(&g_two_worker_ready, 1, __ATOMIC_RELEASE);
    while (!__atomic_load_n(&g_two_cleanup_started, __ATOMIC_ACQUIRE))
        sched_yield();
    __atomic_store_n(&g_two_worker_ack, 1, __ATOMIC_RELEASE);
    exit(42);
    return NULL;
}

void exit_two_threads_race(int delay_ms, const char *path)
{
    pthread_t tid;

    g_two_path = path;
    g_two_delay_us = delay_ms * 1000;
    if (g_two_delay_us < 0)
        g_two_delay_us = 0;
    __atomic_store_n(&g_two_cleanup_started, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_two_worker_ready, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_two_worker_ack, 0, __ATOMIC_RELAXED);
    atexit(two_thread_slow_cb);
    if (pthread_create(&tid, NULL, two_thread_exit_worker, NULL) != 0)
        _exit(91);
    while (!__atomic_load_n(&g_two_worker_ready, __ATOMIC_ACQUIRE))
        sched_yield();
    exit(42);
}

/* Concurrent registration storm across both per-ELF (atexit -> guest_exit.so)
 * and context-wide (__cxa_atexit with NULL dso_handle) cleanup lists, then a
 * process exit that must execute every callback exactly once. */
static const char *g_reg_race_path = NULL;

static void reg_race_cb(void *arg)
{
    (void)arg;
    write_char(g_reg_race_path, 'R');
}

static void reg_race_plain_cb(void)
{
    write_char(g_reg_race_path, 'R');
}

struct reg_race_arg {
    int per_thread;
    int use_cxa;
};

static void *reg_race_worker(void *opaque)
{
    struct reg_race_arg *arg = (struct reg_race_arg *)opaque;
    int i;
    for (i = 0; i < arg->per_thread; i++) {
        if (arg->use_cxa)
            (void)__cxa_atexit(reg_race_cb, NULL, NULL);
        else
            (void)atexit(reg_race_plain_cb);
    }
    return NULL;
}

void exit_register_threads(int nthreads, int per_thread, const char *path)
{
    pthread_t tids[64];
    struct reg_race_arg args[64];
    int i;

    if (nthreads <= 0 || nthreads > 64 || per_thread <= 0 ||
        per_thread > 256)
        _exit(90);
    g_reg_race_path = path;
    for (i = 0; i < nthreads; i++) {
        args[i].per_thread = per_thread;
        args[i].use_cxa = (i & 1);
        if (pthread_create(&tids[i], NULL, reg_race_worker, &args[i]) != 0)
            _exit(91);
    }
    for (i = 0; i < nthreads; i++)
        (void)pthread_join(tids[i], NULL);
    exit(42);
}

/* Register a batch of callbacks from multiple threads, then have multiple
 * threads invoke __cxa_finalize(NULL) concurrently. Every registered callback
 * must execute exactly once (marker contains per_thread * nthreads copies of
 * 'R'), without duplicate execution or list corruption. */
struct finalize_race_arg {
    pthread_barrier_t *barrier;
};

static void *finalize_race_worker(void *opaque)
{
    struct finalize_race_arg *arg = (struct finalize_race_arg *)opaque;
    pthread_barrier_wait(arg->barrier);
    (void)__cxa_finalize(NULL);
    return NULL;
}

void cxa_finalize_threads(int nthreads, int per_thread, const char *path)
{
    pthread_t tids[64];
    struct finalize_race_arg args[64];
    pthread_barrier_t barrier;
    int i;

    if (nthreads <= 0 || nthreads > 64 || per_thread <= 0 ||
        per_thread > 256)
        _exit(90);
    g_reg_race_path = path;
    for (i = 0; i < per_thread; i++) {
        /* Mix context-wide (NULL owner) and per-ELF (atexit in this DSO)
         * registrations so concurrent finalize drains both lists. */
        (void)__cxa_atexit(reg_race_cb, NULL, NULL);
        (void)atexit(reg_race_plain_cb);
    }
    if (pthread_barrier_init(&barrier, NULL, (unsigned)nthreads) != 0)
        _exit(91);
    for (i = 0; i < nthreads; i++) {
        args[i].barrier = &barrier;
        if (pthread_create(&tids[i], NULL, finalize_race_worker, &args[i]) !=
            0)
            _exit(92);
    }
    for (i = 0; i < nthreads; i++)
        (void)pthread_join(tids[i], NULL);
    (void)pthread_barrier_destroy(&barrier);
}

/* Concurrent per-ELF/global registration racing a live finalize drain; after
 * workers join a second finalize must drain any late additions, so every
 * registered callback executes exactly once. */
void cxa_finalize_while_register(int nthreads, int per_thread,
                                 const char *path)
{
    pthread_t tids[64];
    struct reg_race_arg args[64];
    int i;

    if (nthreads <= 0 || nthreads > 64 || per_thread <= 0 ||
        per_thread > 256)
        _exit(90);
    g_reg_race_path = path;
    for (i = 0; i < nthreads; i++) {
        args[i].per_thread = per_thread;
        args[i].use_cxa = (i & 1);
        if (pthread_create(&tids[i], NULL, reg_race_worker, &args[i]) != 0)
            _exit(91);
    }
    (void)__cxa_finalize(NULL);
    for (i = 0; i < nthreads; i++)
        (void)pthread_join(tids[i], NULL);
    (void)__cxa_finalize(NULL);
}
