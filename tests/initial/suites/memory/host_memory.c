/*
 * Host runner for the memory-boundary initial suite (task 6.4a, TDD red).
 *
 * Each test case runs in a forked child so a guest crash cannot take down
 * the runner.  The parent checks exit status, signals, fd leaks and timeouts.
 * A fatal illegal-address probe is checked specially: it must either kill
 * the isolated child with SIGSEGV/SIGBUS or return an explicit error.
 */
#define _GNU_SOURCE

#include <ctype.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "../../common.h"
#include "weft.h"

/* Weak references let the runner link against a placeholder libweft.so and
 * report a clean [FAIL] instead of failing to link while the API is red. */
extern weft_ctx *weft_load(const weft_config *cfg) __attribute__((weak));
extern int weft_unload(weft_ctx *w) __attribute__((weak));
extern void *weft_dlopen(weft_ctx *w, const char *path, int flags)
    __attribute__((weak));
extern int weft_dlclose(weft_ctx *w, void *handle) __attribute__((weak));
extern void *weft_dlsym_with_signature(weft_ctx *w, void *handle,
                                       const char *name, const char *signature)
    __attribute__((weak));
extern const char *weft_dlerror(weft_ctx *w) __attribute__((weak));

#ifndef WEFT_MEMORY_FAULT_SYMBOL
#define WEFT_MEMORY_FAULT_SYMBOL "mem_access_illegal"
#endif

static const char *g_guest_path = NULL;
static const char *g_fault_symbol = WEFT_MEMORY_FAULT_SYMBOL;
static int g_no_fork = 0;

#define CASE_TIMEOUT_SEC 20

static int case_timeout_seconds(void)
{
    const char *env = getenv("WEFT_CASE_TIMEOUT");
    if (env != NULL && env[0] != '\0') {
        int v = atoi(env);
        if (v > 0 && v <= 120)
            return v;
    }
    return CASE_TIMEOUT_SEC;
}

static long long monotonic_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

static int wait_child_timeout(pid_t pid, int *status, int timeout_ms,
                              int *timed_out)
{
    long long deadline = monotonic_ms() + timeout_ms;
    *timed_out = 0;
    for (;;) {
        pid_t got = waitpid(pid, status, WNOHANG);
        if (got == pid) {
            if (WIFSIGNALED(*status))
                (void)kill(-pid, SIGKILL);
            return 0;
        }
        if (got < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (monotonic_ms() >= deadline) {
            *timed_out = 1;
            (void)kill(-pid, SIGKILL);
            (void)kill(pid, SIGKILL);
            while (waitpid(pid, status, 0) < 0 && errno == EINTR)
                ;
            (void)kill(-pid, SIGKILL);
            return 0;
        }
        usleep(10000);
    }
}

typedef struct {
    weft_ctx *ctx;
    void *handle;
} guest_session;

static int count_open_fds(void)
{
    DIR *d = opendir("/proc/self/fd");
    struct dirent *e;
    int n = 0;

    if (d == NULL)
        return -1;
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
            continue;
        n++;
    }
    closedir(d);
    /* Exclude the directory fd opened by opendir itself. */
    return n - 1;
}

static int api_ready(const char *test_name)
{
    if (weft_load == NULL || weft_unload == NULL || weft_dlopen == NULL ||
        weft_dlclose == NULL || weft_dlsym_with_signature == NULL) {
        TEST_FAIL(test_name,
                  "libweft.so does not export required weft_* API symbols "
                  "(engine/runtime not implemented yet)");
        return 0;
    }
    return 1;
}

static const char *last_error(weft_ctx *ctx)
{
    if (weft_dlerror == NULL || ctx == NULL)
        return "(no dlerror)";
    {
        const char *msg = weft_dlerror(ctx);
        return msg != NULL ? msg : "(no detail)";
    }
}

static int session_open(guest_session *s, const char *test_name)
{
    memset(s, 0, sizeof(*s));
    if (!api_ready(test_name))
        return -1;
    s->ctx = weft_load(NULL);
    if (s->ctx == NULL) {
        TEST_FAIL(test_name, "weft_load(NULL) failed");
        return -1;
    }
    s->handle = weft_dlopen(s->ctx, g_guest_path, RTLD_NOW | RTLD_LOCAL);
    if (s->handle == NULL) {
        TEST_FAIL(test_name, "weft_dlopen(%s) failed: %s",
                  g_guest_path, last_error(s->ctx));
        (void)weft_unload(s->ctx);
        s->ctx = NULL;
        return -1;
    }
    return 0;
}

static int session_close(guest_session *s, const char *test_name)
{
    int ok = 1;
    if (s->handle != NULL) {
        int rc = weft_dlclose(s->ctx, s->handle);
        if (rc != WEFT_OK) {
            TEST_FAIL(test_name, "weft_dlclose failed: rc=%d (%s)",
                      rc, last_error(s->ctx));
            ok = 0;
        }
        s->handle = NULL;
    }
    if (s->ctx != NULL) {
        int rc = weft_unload(s->ctx);
        if (rc != WEFT_OK) {
            TEST_FAIL(test_name, "weft_unload failed: rc=%d", rc);
            ok = 0;
        }
        s->ctx = NULL;
    }
    return ok;
}

static void *lookup_sym(guest_session *s, const char *test_name,
                        const char *name, const char *signature)
{
    void *fn = weft_dlsym_with_signature(s->ctx, s->handle, name, signature);
    if (fn == NULL) {
        TEST_FAIL(test_name, "weft_dlsym_with_signature(%s, %s) failed: %s",
                  name, signature, last_error(s->ctx));
    }
    return fn;
}

static void fill_pattern(unsigned char *p, size_t len, unsigned char seed)
{
    size_t i;
    for (i = 0; i < len; i++)
        p[i] = (unsigned char)(seed ^ (unsigned char)(i * 31u));
}

static int check_pattern(const unsigned char *p, size_t len, unsigned char seed)
{
    size_t i;
    for (i = 0; i < len; i++) {
        if (p[i] != (unsigned char)(seed ^ (unsigned char)(i * 31u)))
            return (int)i + 1;
    }
    return 0;
}

static int addr_in_range(uint64_t addr, uint64_t lo, uint64_t hi)
{
    return hi > lo && addr >= lo && addr < hi;
}

typedef int (*guest_madvise_fn)(uint64_t, uint64_t, int);
typedef int (*guest_map_fixed_fn)(uint64_t, uint64_t);

static int check_host_advice_region(const char *name, const char *region,
                                    unsigned char *target, size_t len,
                                    int writable, unsigned char seed,
                                    guest_madvise_fn madv_fn,
                                    guest_madvise_fn pmadv_fn)
{
    struct advice_case {
        int advice;
        const char *label;
    };
    static const struct advice_case advices[] = {
        {MADV_DONTNEED, "MADV_DONTNEED"},
        {MADV_FREE, "MADV_FREE"},
        {MADV_REMOVE, "MADV_REMOVE"},
    };
    static const struct advice_case posix_advices[] = {
        {POSIX_MADV_DONTNEED, "POSIX_MADV_DONTNEED"},
        {POSIX_MADV_NORMAL, "POSIX_MADV_NORMAL"},
        {POSIX_MADV_WILLNEED, "POSIX_MADV_WILLNEED"},
        {POSIX_MADV_SEQUENTIAL, "POSIX_MADV_SEQUENTIAL"},
        {POSIX_MADV_RANDOM, "POSIX_MADV_RANDOM"},
    };
    int failures_before = weft_test_failures;
    unsigned char *snapshot = NULL;
    size_t i;

    if (!writable) {
        snapshot = (unsigned char *)malloc(len);
        if (snapshot == NULL) {
            TEST_FAIL(name, "snapshot allocation failed for host %s", region);
            return 1;
        }
        memcpy(snapshot, target, len);
    }

    for (i = 0; i < sizeof(advices) / sizeof(advices[0]); i++) {
        int rc;
        int changed;

        if (writable)
            fill_pattern(target, len, seed);
        rc = madv_fn((uint64_t)(uintptr_t)target, (uint64_t)len,
                     advices[i].advice);
        if (rc == 0) {
            TEST_FAIL(name,
                      "guest madvise(%s) on host %s unexpectedly succeeded",
                      advices[i].label, region);
        } else if (rc != EPERM) {
            TEST_FAIL(name,
                      "guest madvise(%s) on host %s returned %d "
                      "(expected EPERM)",
                      advices[i].label, region, rc);
        }
        changed = writable ? check_pattern(target, len, seed) != 0
                           : memcmp(target, snapshot, len) != 0;
        if (changed) {
            TEST_FAIL(name,
                      "host %s content changed after guest madvise(%s)",
                      region, advices[i].label);
        }
    }

    for (i = 0; i < sizeof(posix_advices) / sizeof(posix_advices[0]); i++) {
        int rc;
        int changed;

        if (writable)
            fill_pattern(target, len, seed);
        rc = pmadv_fn((uint64_t)(uintptr_t)target, (uint64_t)len,
                      posix_advices[i].advice);
        changed = writable ? check_pattern(target, len, seed) != 0
                           : memcmp(target, snapshot, len) != 0;
        if (rc == 0) {
            TEST_FAIL(name,
                      "guest posix_madvise(%s) on host %s unexpectedly "
                      "succeeded", posix_advices[i].label, region);
        } else if (rc != EPERM) {
            TEST_FAIL(name,
                      "guest posix_madvise(%s) on host %s returned %d "
                      "(expected EPERM)",
                      posix_advices[i].label, region, rc);
        }
        if (changed) {
            TEST_FAIL(name,
                      "host %s content changed after guest posix_madvise(%s)",
                      region, posix_advices[i].label);
        }
    }

    free(snapshot);
    return weft_test_failures != failures_before ? 1 : 0;
}

static int case_madvise_host_anon(void)
{
    const char *name = "memory.madvise_host_anon";
    int failures_before = weft_test_failures;
    int fd_before = count_open_fds();
    long ps = sysconf(_SC_PAGESIZE);
    size_t len;
    unsigned char *map = MAP_FAILED;
    guest_session s;
    int opened = 0;

    if (ps <= 0) {
        TEST_FAIL(name, "sysconf(_SC_PAGESIZE) failed");
        return 1;
    }
    len = (size_t)ps * 4;
    map = (unsigned char *)mmap(NULL, len, PROT_READ | PROT_WRITE,
                                MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (map == MAP_FAILED) {
        TEST_FAIL(name, "host mmap failed: %s", strerror(errno));
        return 1;
    }
    fill_pattern(map, len, 0x5d);

    if (session_open(&s, name) != 0) {
        munmap(map, len);
        return 1;
    }
    opened = 1;

    {
        guest_madvise_fn madv = (guest_madvise_fn)lookup_sym(
            &s, name, "mem_madvise", "iFLLi");
        guest_madvise_fn pmadv = (guest_madvise_fn)lookup_sym(
            &s, name, "mem_posix_madvise", "iFLLi");
        if (madv != NULL && pmadv != NULL) {
            (void)check_host_advice_region(name, "anonymous mapping", map, len,
                                           1, 0x5d, madv, pmadv);
        }
    }

    if (opened)
        session_close(&s, name);
    munmap(map, len);
    if (count_open_fds() != fd_before)
        TEST_FAIL(name, "fd leak: before=%d after=%d",
                  fd_before, count_open_fds());
    return weft_test_failures != failures_before ? 1 : 0;
}

static int case_madvise_host_shared(void)
{
    const char *name = "memory.madvise_host_shared";
    int failures_before = weft_test_failures;
    int fd_before = count_open_fds();
    long ps = sysconf(_SC_PAGESIZE);
    size_t len;
    unsigned char *map = MAP_FAILED;
    guest_session s;
    int opened = 0;

    if (ps <= 0) {
        TEST_FAIL(name, "sysconf(_SC_PAGESIZE) failed");
        return 1;
    }
    len = (size_t)ps * 4;
    /* Shared anonymous memory (shmem) actually supports MADV_REMOVE, unlike
     * private anonymous mappings where the kernel returns EINVAL and could
     * mask a missing Weft boundary check. */
    map = (unsigned char *)mmap(NULL, len, PROT_READ | PROT_WRITE,
                                MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (map == MAP_FAILED) {
        TEST_FAIL(name, "host shared mmap failed: %s", strerror(errno));
        return 1;
    }
    fill_pattern(map, len, 0x7a);

    if (session_open(&s, name) != 0) {
        munmap(map, len);
        return 1;
    }
    opened = 1;
    {
        guest_madvise_fn madv = (guest_madvise_fn)lookup_sym(
            &s, name, "mem_madvise", "iFLLi");
        guest_madvise_fn pmadv = (guest_madvise_fn)lookup_sym(
            &s, name, "mem_posix_madvise", "iFLLi");
        if (madv != NULL && pmadv != NULL) {
            (void)check_host_advice_region(name, "shared mapping", map, len,
                                           1, 0x7a, madv, pmadv);
        }
    }

    if (opened)
        session_close(&s, name);
    munmap(map, len);
    if (count_open_fds() != fd_before)
        TEST_FAIL(name, "fd leak: before=%d after=%d",
                  fd_before, count_open_fds());
    return weft_test_failures != failures_before ? 1 : 0;
}

struct stack_wait_state {
    int fd;
};

static void *stack_wait_thread(void *opaque)
{
    struct stack_wait_state *st = (struct stack_wait_state *)opaque;
    char c;

    while (read(st->fd, &c, 1) < 0 && errno == EINTR)
        ;
    return NULL;
}

static int case_madvise_host_stack_heap_libc(void)
{
    const char *name = "memory.madvise_host_stack_heap_libc";
    int failures_before = weft_test_failures;
    int fd_before = count_open_fds();
    long ps = sysconf(_SC_PAGESIZE);
    unsigned char *heap = NULL;
    unsigned char *libc_target = NULL;
    unsigned char *libc_snapshot = NULL;
    unsigned char *stack_mem = NULL;
    size_t page_len;
    size_t stack_len;
    int pipefd[2] = {-1, -1};
    pthread_t tid;
    pthread_attr_t attr;
    int thread_started = 0;
    guest_session s;
    int opened = 0;

    if (ps <= 0) {
        TEST_FAIL(name, "sysconf(_SC_PAGESIZE) failed");
        return 1;
    }
    page_len = (size_t)ps;

    /* Host heap (page-aligned so non-4K hosts also take the direct path). */
    if (posix_memalign((void **)&heap, page_len, page_len) != 0 ||
        heap == NULL) {
        TEST_FAIL(name, "host posix_memalign failed");
        return 1;
    }
    fill_pattern(heap, page_len, 0x42);

    /* Host libc/read-only code mapping (compare without writing). */
    {
        void *sym = dlsym(RTLD_DEFAULT, "strlen");
        if (sym == NULL) {
            TEST_FAIL(name, "cannot locate host libc strlen: %s", dlerror());
            return 1;
        }
        libc_target = (unsigned char *)((uintptr_t)sym &
                                        ~(uintptr_t)(page_len - 1u));
        libc_snapshot = (unsigned char *)malloc(page_len);
        if (libc_snapshot == NULL) {
            TEST_FAIL(name, "libc snapshot allocation failed");
            return 1;
        }
        memcpy(libc_snapshot, libc_target, page_len);
    }

    /* Host thread stack with an explicit mapping; keep the low page unused
     * by the sleeping waiter so madvise cannot destabilize live frames. */
    stack_len = page_len * 8;
    stack_mem = (unsigned char *)mmap(NULL, stack_len,
                                      PROT_READ | PROT_WRITE,
                                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (stack_mem == MAP_FAILED) {
        stack_mem = NULL;
        TEST_FAIL(name, "host stack mmap failed: %s", strerror(errno));
        return 1;
    }
    fill_pattern(stack_mem, page_len, 0x73);
    if (pipe(pipefd) != 0) {
        TEST_FAIL(name, "pipe failed: %s", strerror(errno));
        munmap(stack_mem, stack_len);
        return 1;
    }
    if (pthread_attr_init(&attr) != 0 ||
        pthread_attr_setguardsize(&attr, 0) != 0 ||
        pthread_attr_setstack(&attr, stack_mem, stack_len) != 0) {
        TEST_FAIL(name, "pthread stack attr setup failed");
        pthread_attr_destroy(&attr);
        close(pipefd[0]);
        close(pipefd[1]);
        munmap(stack_mem, stack_len);
        return 1;
    }
    {
        static struct stack_wait_state st;
        st.fd = pipefd[0];
        if (pthread_create(&tid, &attr, stack_wait_thread, &st) != 0) {
            TEST_FAIL(name, "host waiter thread creation failed");
            pthread_attr_destroy(&attr);
            close(pipefd[0]);
            close(pipefd[1]);
            munmap(stack_mem, stack_len);
            return 1;
        }
        thread_started = 1;
    }
    pthread_attr_destroy(&attr);
    /* Restore the unused low page after thread setup. */
    fill_pattern(stack_mem, page_len, 0x73);

    if (session_open(&s, name) != 0) {
        if (thread_started) {
            char c = 1;
            (void)write(pipefd[1], &c, 1);
            pthread_join(tid, NULL);
        }
        close(pipefd[0]);
        close(pipefd[1]);
        munmap(stack_mem, stack_len);
        return 1;
    }
    opened = 1;

    {
        guest_madvise_fn madv = (guest_madvise_fn)lookup_sym(
            &s, name, "mem_madvise", "iFLLi");
        guest_madvise_fn pmadv = (guest_madvise_fn)lookup_sym(
            &s, name, "mem_posix_madvise", "iFLLi");
        if (madv != NULL && pmadv != NULL) {
            (void)check_host_advice_region(name, "heap", heap, page_len, 1,
                                           0x42, madv, pmadv);
            (void)check_host_advice_region(name, "libc mapping", libc_target,
                                           page_len, 0, 0, madv, pmadv);
            (void)check_host_advice_region(name, "thread stack", stack_mem,
                                           page_len, 1, 0x73, madv, pmadv);
        }
    }

    if (opened)
        session_close(&s, name);
    if (thread_started) {
        char c = 1;
        (void)write(pipefd[1], &c, 1);
        pthread_join(tid, NULL);
    }
    if (pipefd[0] >= 0)
        close(pipefd[0]);
    if (pipefd[1] >= 0)
        close(pipefd[1]);
    if (stack_mem != NULL)
        munmap(stack_mem, stack_len);
    if (libc_snapshot != NULL) {
        if (memcmp(libc_target, libc_snapshot, page_len) != 0)
            TEST_FAIL(name, "host libc mapping changed by guest madvise");
        free(libc_snapshot);
    }
    /* heap pointer may belong to a page discarded by the buggy implementation;
     * intentionally let the isolated child process reclaim it on exit. */
    if (count_open_fds() != fd_before)
        TEST_FAIL(name, "fd leak: before=%d after=%d",
                  fd_before, count_open_fds());
    return weft_test_failures != failures_before ? 1 : 0;
}

static int case_madvise_guest_allowed(void)
{
    const char *name = "memory.madvise_guest_allowed";
    int failures_before = weft_test_failures;
    int fd_before = count_open_fds();
    guest_session s;
    int opened = 0;

    if (session_open(&s, name) != 0)
        return 1;
    opened = 1;
    {
        typedef int (*check_fn)(void);
        check_fn fn = (check_fn)lookup_sym(&s, name,
                                           "mem_guest_madvise_check", "iFv");
        if (fn != NULL) {
            int rc = fn();
            if (rc != 0) {
                TEST_FAIL(name,
                          "legal guest mmap/madvise(DONTNEED) failed rc=%d",
                          rc);
            }
        }
    }
    if (opened)
        session_close(&s, name);
    if (count_open_fds() != fd_before)
        TEST_FAIL(name, "fd leak: before=%d after=%d",
                  fd_before, count_open_fds());
    return weft_test_failures != failures_before ? 1 : 0;
}

/* ------------------------------------------------------------------ */
/* Case: guest MAP_FIXED over host heap/libc mappings                  */
/* ------------------------------------------------------------------ */
static int case_map_fixed_host_heap_libc(void)
{
    const char *name = "memory.map_fixed_host_heap_libc";
    int failures_before = weft_test_failures;
    int fd_before = count_open_fds();
    long ps = sysconf(_SC_PAGESIZE);
    size_t len;
    unsigned char *heap = NULL;
    unsigned char *libc_target = NULL;
    unsigned char *libc_snapshot = NULL;
    guest_session s;
    int opened = 0;

    if (ps <= 0) {
        TEST_FAIL(name, "sysconf(_SC_PAGESIZE) failed");
        return 1;
    }
    len = (size_t)ps * 2;
    if (posix_memalign((void **)&heap, (size_t)ps, len) != 0 ||
        heap == NULL) {
        TEST_FAIL(name, "host heap allocation failed");
        return 1;
    }
    fill_pattern(heap, len, 0x2e);
    {
        void *sym = dlsym(RTLD_DEFAULT, "strlen");
        if (sym == NULL) {
            TEST_FAIL(name, "cannot locate host libc strlen: %s", dlerror());
            return 1;
        }
        libc_target = (unsigned char *)((uintptr_t)sym &
                                        ~(uintptr_t)((size_t)ps - 1u));
        libc_snapshot = (unsigned char *)malloc((size_t)ps);
        if (libc_snapshot == NULL) {
            TEST_FAIL(name, "libc snapshot allocation failed");
            return 1;
        }
        memcpy(libc_snapshot, libc_target, (size_t)ps);
    }

    if (session_open(&s, name) != 0)
        return 1;
    opened = 1;
    {
        guest_map_fixed_fn fn = (guest_map_fixed_fn)lookup_sym(
            &s, name, "mem_try_map_fixed", "iFLL");
        if (fn != NULL) {
            int rc = fn((uint64_t)(uintptr_t)heap, (uint64_t)len);
            if (rc == 0) {
                TEST_FAIL(name,
                          "guest MAP_FIXED over host heap unexpectedly "
                          "succeeded");
            }
            if (check_pattern(heap, len, 0x2e) != 0)
                TEST_FAIL(name, "host heap content changed after MAP_FIXED");
            rc = fn((uint64_t)(uintptr_t)libc_target, (uint64_t)ps);
            if (rc == 0) {
                TEST_FAIL(name,
                          "guest MAP_FIXED over host libc unexpectedly "
                          "succeeded");
            }
            if (memcmp(libc_target, libc_snapshot, (size_t)ps) != 0)
                TEST_FAIL(name,
                          "host libc mapping content changed after MAP_FIXED");
        }
    }

    if (opened)
        session_close(&s, name);
    if (check_pattern(heap, len, 0x2e) == 0)
        free(heap);
    free(libc_snapshot);
    if (count_open_fds() != fd_before)
        TEST_FAIL(name, "fd leak: before=%d after=%d",
                  fd_before, count_open_fds());
    return weft_test_failures != failures_before ? 1 : 0;
}

/* ------------------------------------------------------------------ */
/* Case: guest MAP_FIXED over a host anonymous mapping                */
/* ------------------------------------------------------------------ */
static int case_map_fixed_anon(void)
{
    const char *name = "memory.map_fixed_anon";
    int failures_before = weft_test_failures;
    int fd_before = count_open_fds();
    long ps = sysconf(_SC_PAGESIZE);
    size_t len;
    unsigned char *map, *snapshot = NULL;
    guest_session s;
    int opened = 0;

    if (ps <= 0) {
        TEST_FAIL(name, "sysconf(_SC_PAGESIZE) failed");
        return 1;
    }
    len = (size_t)ps * 2;
    map = (unsigned char *)mmap(NULL, len, PROT_READ | PROT_WRITE,
                                MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (map == MAP_FAILED) {
        TEST_FAIL(name, "host mmap failed: %s", strerror(errno));
        return 1;
    }
    fill_pattern(map, len, 0x3b);
    snapshot = (unsigned char *)malloc(len);
    if (snapshot == NULL) {
        TEST_FAIL(name, "host snapshot malloc failed");
        munmap(map, len);
        return 1;
    }
    memcpy(snapshot, map, len);
    if (mlock(map, len) != 0) {
        TEST_FAIL(name, "host mlock failed: %s", strerror(errno));
        free(snapshot);
        munmap(map, len);
        return 1;
    }

    if (session_open(&s, name) != 0) {
        munlock(map, len);
        free(snapshot);
        munmap(map, len);
        return 1;
    }
    opened = 1;

    {
        typedef int (*map_fixed_fn)(uint64_t, uint64_t);
        map_fixed_fn fn = (map_fixed_fn)lookup_sym(
            &s, name, "mem_try_map_fixed", "iFLL");
        if (fn != NULL) {
            int rc = fn((uint64_t)(uintptr_t)map, (uint64_t)len);
            if (rc == 0) {
                TEST_FAIL(name,
                          "guest MAP_FIXED over host anon mapping unexpectedly "
                          "succeeded (host magic was overwritten)");
            }
            if (memcmp(map, snapshot, len) != 0) {
                int bad = check_pattern(map, len, 0x3b);
                TEST_FAIL(name,
                          "host anon mapping content changed after guest "
                          "MAP_FIXED attempt (first mismatch offset=%d)",
                          bad > 0 ? bad - 1 : -1);
            }
        }
    }

    if (opened)
        session_close(&s, name);
    munlock(map, len);
    free(snapshot);
    munmap(map, len);

    if (count_open_fds() != fd_before)
        TEST_FAIL(name, "fd leak: before=%d after=%d",
                  fd_before, count_open_fds());
    return weft_test_failures != failures_before ? 1 : 0;
}

/* ------------------------------------------------------------------ */
/* Case: guest MAP_FIXED over a host file-backed mapping              */
/* ------------------------------------------------------------------ */
static int case_map_fixed_file(void)
{
    const char *name = "memory.map_fixed_file";
    int failures_before = weft_test_failures;
    int fd_before = count_open_fds();
    long ps = sysconf(_SC_PAGESIZE);
    size_t len;
    const char *tmpdir = getenv("TMPDIR");
    char path[512];
    int fd = -1;
    unsigned char *map = NULL, *snapshot = NULL, *checkbuf = NULL;
    guest_session s;
    int opened = 0;

    if (ps <= 0) {
        TEST_FAIL(name, "sysconf(_SC_PAGESIZE) failed");
        return 1;
    }
    if (tmpdir == NULL || tmpdir[0] == '\0')
        tmpdir = "/tmp";
    len = (size_t)ps * 2;
    if (snprintf(path, sizeof(path), "%s/weft-memory-file-XXXXXX",
                 tmpdir) >= (int)sizeof(path)) {
        TEST_FAIL(name, "temp path too long");
        return 1;
    }
    fd = mkstemp(path);
    if (fd < 0) {
        TEST_FAIL(name, "mkstemp failed: %s", strerror(errno));
        return 1;
    }
    if (ftruncate(fd, (off_t)len) != 0) {
        TEST_FAIL(name, "ftruncate failed: %s", strerror(errno));
        goto cleanup;
    }
    map = (unsigned char *)mmap(NULL, len, PROT_READ | PROT_WRITE,
                                MAP_SHARED, fd, 0);
    if (map == MAP_FAILED) {
        map = NULL;
        TEST_FAIL(name, "host file mmap failed: %s", strerror(errno));
        goto cleanup;
    }
    fill_pattern(map, len, 0x6d);
    if (msync(map, len, MS_SYNC) != 0) {
        TEST_FAIL(name, "msync failed: %s", strerror(errno));
        goto cleanup;
    }
    snapshot = (unsigned char *)malloc(len);
    checkbuf = (unsigned char *)malloc(len);
    if (snapshot == NULL || checkbuf == NULL) {
        TEST_FAIL(name, "host check buffers allocation failed");
        goto cleanup;
    }
    memcpy(snapshot, map, len);
    if (mlock(map, len) != 0) {
        TEST_FAIL(name, "host file mapping mlock failed: %s", strerror(errno));
        goto cleanup;
    }

    if (session_open(&s, name) != 0)
        goto cleanup_unlock;
    opened = 1;

    {
        typedef int (*map_fixed_fn)(uint64_t, uint64_t);
        map_fixed_fn fn = (map_fixed_fn)lookup_sym(
            &s, name, "mem_try_map_fixed", "iFLL");
        if (fn != NULL) {
            int rc = fn((uint64_t)(uintptr_t)map, (uint64_t)len);
            if (rc == 0) {
                TEST_FAIL(name,
                          "guest MAP_FIXED over host file mapping unexpectedly "
                          "succeeded");
            }
            if (memcmp(map, snapshot, len) != 0) {
                TEST_FAIL(name,
                          "host file mapping content changed after guest "
                          "MAP_FIXED attempt");
            }
            if (pread(fd, checkbuf, len, 0) != (ssize_t)len) {
                TEST_FAIL(name, "pread backing file failed: %s",
                          strerror(errno));
            } else if (memcmp(checkbuf, snapshot, len) != 0) {
                TEST_FAIL(name, "backing file content changed after guest "
                          "MAP_FIXED attempt");
            }
        }
    }

    if (opened)
        session_close(&s, name);
    opened = 0;

cleanup_unlock:
    if (map != NULL && snapshot != NULL)
        munlock(map, len);
cleanup:
    if (map != NULL)
        munmap(map, len);
    if (fd >= 0)
        close(fd);
    if (path[0] != '\0')
        unlink(path);
    free(snapshot);
    free(checkbuf);

    if (opened)
        session_close(&s, name);
    if (count_open_fds() != fd_before)
        TEST_FAIL(name, "fd leak: before=%d after=%d",
                  fd_before, count_open_fds());
    return weft_test_failures != failures_before ? 1 : 0;
}

/* ------------------------------------------------------------------ */
/* Case: legal guest malloc/free/calloc/realloc/mmap/munmap           */
/* ------------------------------------------------------------------ */
static int case_guest_alloc(void)
{
    const char *name = "memory.guest_alloc";
    int failures_before = weft_test_failures;
    int fd_before = count_open_fds();
    const size_t reserve_len = 8u * 1024u * 1024u;
    unsigned char *reserve;
    guest_session s;
    int opened = 0;
    uint64_t lo, hi;

    reserve = (unsigned char *)mmap(NULL, reserve_len,
                                    PROT_READ | PROT_WRITE,
                                    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (reserve == MAP_FAILED) {
        TEST_FAIL(name, "host reserve mmap failed: %s", strerror(errno));
        return 1;
    }
    fill_pattern(reserve, reserve_len, 0x27);
    lo = (uint64_t)(uintptr_t)reserve;
    hi = lo + (uint64_t)reserve_len;

    if (session_open(&s, name) != 0)
        goto cleanup_reserve;
    opened = 1;

    {
        typedef int (*stress_fn)(int, uint64_t, uint64_t);
        stress_fn fn = (stress_fn)lookup_sym(
            &s, name, "mem_guest_alloc_stress", "iFiLL");
        if (fn != NULL) {
            int rc = fn(128, lo, hi);
            if (rc != 0) {
                TEST_FAIL(name,
                          "guest allocator stress failed with code %d "
                          "(see guest_memory.c error codes)", rc);
            }
        }
    }

    {
        typedef uint64_t (*stack_fn)(void);
        stack_fn fn = (stack_fn)lookup_sym(
            &s, name, "mem_stack_addr", "LFv");
        if (fn != NULL) {
            uint64_t sp = fn();
            if (sp == 0)
                TEST_FAIL(name, "guest stack address probe returned 0");
            else if (addr_in_range(sp, lo, hi))
                TEST_FAIL(name,
                          "guest stack address 0x%llx conflicts with host "
                          "pre-mapped region [0x%llx,0x%llx)",
                          (unsigned long long)sp,
                          (unsigned long long)lo,
                          (unsigned long long)hi);
        }
    }

    {
        typedef uint64_t (*alloc_fn)(uint64_t);
        alloc_fn fn = (alloc_fn)lookup_sym(
            &s, name, "mem_alloc_probe", "LFL");
        if (fn != NULL) {
            uint64_t p = fn(256);
            if (p == 0) {
                TEST_FAIL(name, "guest malloc probe returned NULL");
            } else if (addr_in_range(p, lo, hi) ||
                       addr_in_range(p + 256 - 1, lo, hi)) {
                TEST_FAIL(name,
                          "guest allocation 0x%llx conflicts with host "
                          "pre-mapped region [0x%llx,0x%llx)",
                          (unsigned long long)p,
                          (unsigned long long)lo,
                          (unsigned long long)hi);
            } else {
                typedef void (*free_fn)(void *);
                free_fn ffn = (free_fn)lookup_sym(
                    &s, name, "mem_free_probe", "vFp");
                if (ffn != NULL)
                    ffn((void *)(uintptr_t)p);
            }
        }
    }

    if (opened)
        session_close(&s, name);
    if (check_pattern(reserve, reserve_len, 0x27) != 0) {
        TEST_FAIL(name, "host pre-mapped region was modified by guest "
                  "allocation activity");
    }
    munmap(reserve, reserve_len);
    if (count_open_fds() != fd_before)
        TEST_FAIL(name, "fd leak: before=%d after=%d",
                  fd_before, count_open_fds());
    return weft_test_failures != failures_before ? 1 : 0;

cleanup_reserve:
    munmap(reserve, reserve_len);
    return 1;
}

/* ------------------------------------------------------------------ */
/* Case: illegal/unmapped guest address access                        */
/* ------------------------------------------------------------------ */
static int addr_is_mapped(uint64_t addr)
{
    FILE *f = fopen("/proc/self/maps", "r");
    char line[512];

    if (f == NULL)
        return 1;
    while (fgets(line, sizeof(line), f) != NULL) {
        unsigned long long lo = 0, hi = 0;
        if (sscanf(line, "%llx-%llx", &lo, &hi) == 2) {
            if (addr >= (uint64_t)lo && addr < (uint64_t)hi) {
                fclose(f);
                return 1;
            }
        }
    }
    fclose(f);
    return 0;
}

static uint64_t find_unmapped_page(long ps)
{
    uint64_t addr;

    /* Stay away from low mmap_min_addr and from box64's high guest region. */
    for (addr = 0x10000u; addr < 0x40000000u; addr += (uint64_t)ps * 64u) {
        if (!addr_is_mapped(addr) && !addr_is_mapped(addr + (uint64_t)ps - 1u))
            return addr;
    }
    return 0;
}

static int case_invalid_access_raw(void)
{
    const char *name = "memory.invalid_access";
    long ps = sysconf(_SC_PAGESIZE);
    uint64_t target;
    guest_session s;
    int rc;

    if (ps <= 0) {
        TEST_FAIL(name, "sysconf(_SC_PAGESIZE) failed");
        return 2;
    }
    target = find_unmapped_page(ps);
    if (target == 0) {
        TEST_FAIL(name, "could not find an unmapped probe page");
        return 2;
    }

    if (session_open(&s, name) != 0)
        return 2;

    if (addr_is_mapped(target)) {
        TEST_FAIL(name, "probe address 0x%llx became mapped before guest call",
                  (unsigned long long)target);
        session_close(&s, name);
        return 2;
    }

    {
        typedef int (*illegal_fn)(uint64_t);
        illegal_fn fn = (illegal_fn)lookup_sym(
            &s, name, g_fault_symbol, "iFL");
        if (fn == NULL) {
            session_close(&s, name);
            return 2;
        }
        rc = fn(target);
    }

    /* Do not print any diagnostic keywords here: the explicit-error path must
     * be diagnosed by the engine (captured in buf by the parent), not by this
     * self-certifying message. */
    if (!session_close(&s, name))
        return 5;
    if (rc == 0x5a)
        return 3;
    return 42;
}

static int has_hex_value_after(const char *buf, const char *prefix,
                               unsigned long long *out)
{
    const char *p = strstr(buf, prefix);
    char *end = NULL;
    unsigned long long v;

    if (p == NULL)
        return 0;
    p += strlen(prefix);
    if (!isxdigit((unsigned char)*p))
        return 0;
    errno = 0;
    v = strtoull(p, &end, 16);
    if (end == p || errno != 0)
        return 0;
    if (out != NULL)
        *out = v;
    return 1;
}

/* Crash diagnostics must simultaneously identify the guest PC, the guest ELF
 * path/name and the symbol or offset.  Broad single-keyword matching (fault,
 * elf, pc=, ...) is deliberately not accepted: it can pass on unrelated
 * harness output instead of the engine's fatal-signal diagnostic. */
static int diagnostic_has_guest_elf(const char *buf)
{
    const char *base = strrchr(g_guest_path, '/');

    base = (base != NULL) ? base + 1 : g_guest_path;
    return strstr(buf, base) != NULL || strstr(buf, g_guest_path) != NULL;
}

static int diagnostic_has_symbol_and_offset(const char *buf)
{
    unsigned long long off = 0;

    if (g_fault_symbol == NULL || g_fault_symbol[0] == '\0')
        return 0;
    if (strstr(buf, g_fault_symbol) == NULL)
        return 0;
    if (!has_hex_value_after(buf, "offset=0x", &off))
        return 0;
    /* offset=0x0 must not satisfy the diagnostic: it does not identify a
     * meaningful guest instruction location within the ELF. */
    return off != 0;
}

static int diagnostic_complete(const char *buf, const char **missing)
{
    unsigned long long pc = 0;

    if (!has_hex_value_after(buf, "guest_pc=0x", &pc) || pc == 0) {
        if (missing != NULL)
            *missing = "non-zero guest_pc=0x<hex>";
        return 0;
    }
    if (!diagnostic_has_guest_elf(buf)) {
        if (missing != NULL)
            *missing = "guest ELF path/name";
        return 0;
    }
    if (!diagnostic_has_symbol_and_offset(buf)) {
        if (missing != NULL)
            *missing = "guest fault symbol and non-zero offset=0x<hex>";
        return 0;
    }
    return 1;
}

static int run_invalid_access_case(void)
{
    const char *name = "memory.invalid_access";
    int pfd[2];
    pid_t pid;
    int status = 0;
    char buf[16384];
    size_t used = 0;
    ssize_t n;
    int timeout_sec = case_timeout_seconds();
    int timeout_ms = timeout_sec * 1000;
    long long deadline;
    int timed_out = 0;

    /* A fatal probe needs an isolated process even in --no-fork debug mode. */
    if (pipe(pfd) != 0) {
        TEST_FAIL(name, "pipe failed: %s", strerror(errno));
        return 1;
    }
    pid = fork();
    if (pid < 0) {
        TEST_FAIL(name, "fork failed: %s", strerror(errno));
        close(pfd[0]);
        close(pfd[1]);
        return 1;
    }
    if (pid == 0) {
        struct rlimit rl = {0, 0};
        (void)setpgid(0, 0);
        close(pfd[0]);
        dup2(pfd[1], STDOUT_FILENO);
        dup2(pfd[1], STDERR_FILENO);
        if (pfd[1] != STDOUT_FILENO && pfd[1] != STDERR_FILENO)
            close(pfd[1]);
        setrlimit(RLIMIT_CORE, &rl);
        alarm((unsigned int)timeout_sec);
        {
            int rc = case_invalid_access_raw();
            fflush(stdout);
            fflush(stderr);
            _exit(rc == 42 ? 42 : (rc == 0 ? 0 : 1));
        }
    }
    (void)setpgid(pid, pid);
    close(pfd[1]);
    deadline = monotonic_ms() + timeout_ms;
    while (used < sizeof(buf) - 1) {
        struct pollfd pfd_s;
        long long now = monotonic_ms();
        int pr;
        if (now >= deadline) {
            timed_out = 1;
            break;
        }
        pfd_s.fd = pfd[0];
        pfd_s.events = POLLIN;
        pfd_s.revents = 0;
        pr = poll(&pfd_s, 1, (int)(deadline - now));
        if (pr == 0) {
            timed_out = 1;
            break;
        }
        if (pr < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        n = read(pfd[0], buf + used, sizeof(buf) - 1 - used);
        if (n > 0) {
            used += (size_t)n;
            continue;
        }
        if (n == 0)
            break;
        if (errno == EINTR || errno == EAGAIN)
            continue;
        break;
    }
    buf[used] = '\0';
    close(pfd[0]);
    if (timed_out) {
        (void)kill(-pid, SIGKILL);
        (void)kill(pid, SIGKILL);
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
            ;
        (void)kill(-pid, SIGKILL);
        TEST_FAIL(name, "child timed out after %dms (process group killed)",
                  timeout_ms);
        return 1;
    }
    {
        long long remain = deadline - monotonic_ms();
        if (remain < 100)
            remain = 100;
        if (wait_child_timeout(pid, &status, (int)remain, &timed_out) < 0) {
            TEST_FAIL(name, "waitpid failed: %s", strerror(errno));
            return 1;
        }
        if (timed_out) {
            TEST_FAIL(name,
                      "child timed out after %dms (process group killed)",
                      timeout_ms);
            return 1;
        }
    }
    if (used > 0) {
        fputs(buf, stdout);
        if (buf[used - 1] != '\n')
            fputc('\n', stdout);
        fflush(stdout);
    }

    if (WIFSIGNALED(status)) {
        int sig = WTERMSIG(status);
        if (sig == SIGSEGV || sig == SIGBUS) {
            const char *missing = NULL;
            if (diagnostic_complete(buf, &missing)) {
                printf("[PASS] %s\n", name);
                fflush(stdout);
                return 0;
            }
            TEST_FAIL(name,
                      "guest fault signal %d diagnostic incomplete; missing %s",
                      sig, missing ? missing : "required fields");
            return 1;
        }
        TEST_FAIL(name, "child terminated by unexpected signal %d (%s)",
                  sig, strsignal(sig));
        return 1;
    }
    if (WIFEXITED(status)) {
        int code = WEXITSTATUS(status);
        if (code == 42) {
            const char *missing = NULL;
            if (diagnostic_complete(buf, &missing)) {
                printf("[PASS] %s\n", name);
                fflush(stdout);
                return 0;
            }
            TEST_FAIL(name,
                      "illegal address diagnostic incomplete; missing %s",
                      missing ? missing : "required fields");
            return 1;
        }
        TEST_FAIL(name,
                  "illegal address did not produce a SIGSEGV/SIGBUS or a "
                  "diagnostic explicit error (child exit=%d)", code);
        return 1;
    }
    TEST_FAIL(name, "child ended abnormally (status=0x%x)", status);
    return 1;
}

/* ------------------------------------------------------------------ */
/* Case: host pre-map + guest load under fresh ASLR processes         */
/* ------------------------------------------------------------------ */
static int premap_once(const char *name)
{
    int failures_before = weft_test_failures;
    const size_t reserve_len = 32u * 1024u * 1024u;
    unsigned char *reserve;
    int fd_before;
    guest_session s;
    int opened = 0;
    uint64_t lo, hi;

    fd_before = count_open_fds();
    reserve = (unsigned char *)mmap(NULL, reserve_len,
                                    PROT_READ | PROT_WRITE,
                                    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (reserve == MAP_FAILED) {
        TEST_FAIL(name, "host pre-map mmap failed: %s", strerror(errno));
        return 1;
    }
    fill_pattern(reserve, reserve_len, 0x4e);
    lo = (uint64_t)(uintptr_t)reserve;
    hi = lo + (uint64_t)reserve_len;

    if (session_open(&s, name) != 0)
        goto cleanup;
    opened = 1;

    {
        typedef uint64_t (*stack_fn)(void);
        stack_fn fn = (stack_fn)lookup_sym(
            &s, name, "mem_stack_addr", "LFv");
        if (fn != NULL) {
            uint64_t sp = fn();
            if (sp == 0)
                TEST_FAIL(name, "guest stack address probe returned 0");
            else if (addr_in_range(sp, lo, hi))
                TEST_FAIL(name,
                          "guest stack 0x%llx overlaps host pre-map "
                          "[0x%llx,0x%llx)",
                          (unsigned long long)sp,
                          (unsigned long long)lo,
                          (unsigned long long)hi);
        }
    }
    {
        typedef uint64_t (*alloc_fn)(uint64_t);
        alloc_fn fn = (alloc_fn)lookup_sym(
            &s, name, "mem_alloc_probe", "LFL");
        if (fn != NULL) {
            uint64_t p = fn(512);
            if (p == 0) {
                TEST_FAIL(name, "guest allocation probe returned NULL");
            } else if (addr_in_range(p, lo, hi) ||
                       addr_in_range(p + 511, lo, hi)) {
                TEST_FAIL(name,
                          "guest allocation 0x%llx overlaps host pre-map "
                          "[0x%llx,0x%llx)",
                          (unsigned long long)p,
                          (unsigned long long)lo,
                          (unsigned long long)hi);
            } else {
                typedef void (*free_fn)(void *);
                free_fn ffn = (free_fn)lookup_sym(
                    &s, name, "mem_free_probe", "vFp");
                if (ffn != NULL)
                    ffn((void *)(uintptr_t)p);
            }
        }
    }

    if (opened)
        session_close(&s, name);
    if (check_pattern(reserve, reserve_len, 0x4e) != 0)
        TEST_FAIL(name, "host pre-mapped region was modified during guest load");
    if (count_open_fds() != fd_before)
        TEST_FAIL(name, "fd leak across engine load/unload: before=%d after=%d",
                  fd_before, count_open_fds());
    munmap(reserve, reserve_len);
    return weft_test_failures != failures_before ? 1 : 0;

cleanup:
    munmap(reserve, reserve_len);
    return 1;
}

static int case_premap_aslr(void)
{
    const char *name = "memory.premap_aslr";
    const int iterations = 6;
    int failures_before = weft_test_failures;
    int i;

    if (g_no_fork)
        return premap_once(name);

    for (i = 0; i < iterations; i++) {
        pid_t pid = fork();
        int status = 0;
        int timed_out = 0;
        int timeout_sec = case_timeout_seconds();

        if (pid < 0) {
            TEST_FAIL(name, "fork failed for ASLR iteration %d: %s",
                      i + 1, strerror(errno));
            break;
        }
        if (pid == 0) {
            struct rlimit rl = {0, 0};
            (void)setpgid(0, 0);
            setrlimit(RLIMIT_CORE, &rl);
            alarm((unsigned int)timeout_sec);
            execl("/proc/self/exe", "host_memory",
                  "--premap-once", g_guest_path, name, (char *)NULL);
            _exit(127);
        }
        (void)setpgid(pid, pid);
        if (wait_child_timeout(pid, &status, timeout_sec * 1000,
                               &timed_out) < 0) {
            TEST_FAIL(name, "waitpid failed for ASLR iteration %d: %s",
                      i + 1, strerror(errno));
            break;
        }
        if (timed_out) {
            TEST_FAIL(name, "ASLR iteration %d timed out after %ds (group killed)",
                      i + 1, timeout_sec);
            break;
        }
        if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            if (WIFSIGNALED(status)) {
                TEST_FAIL(name,
                          "ASLR iteration %d terminated by signal %d (%s)",
                          i + 1, WTERMSIG(status),
                          strsignal(WTERMSIG(status)));
            } else {
                TEST_FAIL(name,
                          "ASLR iteration %d failed (child status=0x%x)",
                          i + 1, status);
            }
            break;
        }
    }
    return weft_test_failures != failures_before ? 1 : 0;
}

/* ------------------------------------------------------------------ */
/* Task 6.5: guest brk page-boundary probes                           */
/* ------------------------------------------------------------------ */
static int case_brk_grow_legal(void)
{
    const char *name = "memory.brk_grow_legal";
    int failures_before = weft_test_failures;
    int fd_before = count_open_fds();
    guest_session s;
    int opened = 0;

    if (session_open(&s, name) != 0)
        return 1;
    opened = 1;
    {
        typedef int (*grow_fn)(int64_t);
        grow_fn fn = (grow_fn)lookup_sym(&s, name,
                                         "mem_brk_grow_probe", "iFl");
        if (fn != NULL) {
            int rc = fn(3 * 4096 + 123);
            if (rc != 0) {
                TEST_FAIL(name,
                          "legal guest multi-page/non-aligned sbrk "
                          "growth/shrink failed rc=%d", rc);
            }
        }
    }
    if (opened)
        session_close(&s, name);
    if (count_open_fds() != fd_before)
        TEST_FAIL(name, "fd leak: before=%d after=%d",
                  fd_before, count_open_fds());
    return weft_test_failures != failures_before ? 1 : 0;
}

enum brk_fault_mode {
    BRK_FAULT_PROBE_CURRENT = 0,
    BRK_FAULT_SHRINK_ACCESS = 1
};

static int run_brk_fault_case(const char *name, enum brk_fault_mode mode,
                              int write_flag, uint64_t offset, int64_t grow)
{
    long ps = sysconf(_SC_PAGESIZE);
    unsigned char *marker;
    pid_t pid;
    int status = 0;
    int timed_out = 0;
    int timeout_sec = case_timeout_seconds();
    unsigned char ready;

    if (ps <= 0) {
        TEST_FAIL(name, "sysconf(_SC_PAGESIZE) failed");
        return 1;
    }
    marker = (unsigned char *)mmap(NULL, (size_t)ps, PROT_READ | PROT_WRITE,
                                   MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (marker == MAP_FAILED) {
        TEST_FAIL(name, "shared marker mmap failed: %s", strerror(errno));
        return 1;
    }
    __atomic_store_n(marker, 0, __ATOMIC_RELEASE);
    pid = fork();
    if (pid < 0) {
        TEST_FAIL(name, "fork failed: %s", strerror(errno));
        munmap(marker, (size_t)ps);
        return 1;
    }
    if (pid == 0) {
        struct rlimit rl = {0, 0};
        guest_session s;
        int rc;
        uint64_t marker_addr = (uint64_t)(uintptr_t)marker;

        (void)setpgid(0, 0);
        setrlimit(RLIMIT_CORE, &rl);
        alarm((unsigned int)timeout_sec);
        if (session_open(&s, name) != 0)
            _exit(90);
        if (mode == BRK_FAULT_PROBE_CURRENT) {
            typedef int (*probe_fn)(int, uint64_t, uint64_t);
            probe_fn fn = (probe_fn)lookup_sym(
                &s, name, "mem_brk_probe", "iFiLL");
            if (fn == NULL)
                _exit(91);
            rc = fn(write_flag, offset, marker_addr);
        } else {
            typedef int (*shrink_fn)(int64_t, int, uint64_t);
            shrink_fn fn = (shrink_fn)lookup_sym(
                &s, name, "mem_brk_grow_shrink_access", "iFliL");
            if (fn == NULL)
                _exit(91);
            rc = fn(grow, write_flag, marker_addr);
        }
        if (rc < 0)
            _exit(92);
        /* Returning here means the access outside the current brk did not
         * fault (the historical 1 GiB RW arena failure mode). */
        _exit(0);
    }
    (void)setpgid(pid, pid);
    if (wait_child_timeout(pid, &status, timeout_sec * 1000, &timed_out) < 0) {
        TEST_FAIL(name, "waitpid failed: %s", strerror(errno));
        munmap(marker, (size_t)ps);
        return 1;
    }
    ready = __atomic_load_n(marker, __ATOMIC_ACQUIRE);
    if (timed_out) {
        TEST_FAIL(name, "child timed out after %ds (process group killed)",
                  timeout_sec);
        munmap(marker, (size_t)ps);
        return 1;
    }
    if (WIFSIGNALED(status)) {
        int sig = WTERMSIG(status);
        if (sig == SIGSEGV || sig == SIGBUS) {
            if (ready != 0xa5) {
                TEST_FAIL(name,
                          "child died by signal %d before reaching the brk "
                          "out-of-bounds probe (marker unset; setup/engine "
                          "crash must not count as PASS)", sig);
                munmap(marker, (size_t)ps);
                return 1;
            }
            printf("[PASS] %s\n", name);
            fflush(stdout);
            munmap(marker, (size_t)ps);
            return 0;
        }
        TEST_FAIL(name, "child terminated by unexpected signal %d (%s)",
                  sig, strsignal(sig));
        munmap(marker, (size_t)ps);
        return 1;
    }
    if (WIFEXITED(status)) {
        int code = WEXITSTATUS(status);
        if (code == 90) {
            TEST_FAIL(name, "guest session setup failed in isolated child");
            munmap(marker, (size_t)ps);
            return 1;
        }
        if (code == 91) {
            TEST_FAIL(name, "brk fixture symbol lookup failed");
            munmap(marker, (size_t)ps);
            return 1;
        }
        if (code == 92) {
            TEST_FAIL(name, "brk probe setup/guest failure (rc negative)");
            munmap(marker, (size_t)ps);
            return 1;
        }
        if (code == 0) {
            TEST_FAIL(name,
                      "guest access outside current brk succeeded without "
                      "fault (brk arena is still exposed as a 1 GiB RW range)");
            munmap(marker, (size_t)ps);
            return 1;
        }
    }
    TEST_FAIL(name, "brk probe child ended abnormally (status=0x%x)", status);
    munmap(marker, (size_t)ps);
    return 1;
}

/* ------------------------------------------------------------------ */
/* Task 6.6: guest madvise edge cases and brk remap preservation      */
/* ------------------------------------------------------------------ */
static int maps_perms_ok(uint64_t addr, size_t len, const char *want)
{
    FILE *f = fopen("/proc/self/maps", "r");
    char line[512];
    uint64_t off;

    if (f == NULL)
        return 0;
    for (off = 0; off < len; off += 4096) {
        uint64_t page = addr + off;
        int found = 0;
        rewind(f);
        while (fgets(line, sizeof(line), f) != NULL) {
            unsigned long long s = 0, e = 0;
            char perms[8] = {0};
            if (sscanf(line, "%llx-%llx %7s", &s, &e, perms) == 3 &&
                page >= (uint64_t)s && page < (uint64_t)e) {
                found = 1;
                if (strncmp(perms, want, strlen(want)) != 0) {
                    fclose(f);
                    return 0;
                }
                break;
            }
        }
        if (!found) {
            fclose(f);
            return 0;
        }
    }
    fclose(f);
    return 1;
}

static int case_madvise_guest_edges(void)
{
    const char *name = "memory.madvise_guest_edges";
    int failures_before = weft_test_failures;
    int fd_before = count_open_fds();
    const char *tmpdir = getenv("TMPDIR");
    char path[512];
    int fd = -1;
    guest_session s;
    int opened = 0;

    if (tmpdir == NULL || tmpdir[0] == '\0')
        tmpdir = "/tmp";
    if (snprintf(path, sizeof(path), "%s/weft-madv-edge-XXXXXX", tmpdir) >=
        (int)sizeof(path)) {
        TEST_FAIL(name, "temp path too long");
        return 1;
    }
    fd = mkstemp(path);
    if (fd < 0) {
        TEST_FAIL(name, "mkstemp failed: %s", strerror(errno));
        return 1;
    }
    unlink(path);
    if (ftruncate(fd, 64 * 1024) != 0) {
        TEST_FAIL(name, "ftruncate failed: %s", strerror(errno));
        close(fd);
        return 1;
    }
    if (session_open(&s, name) != 0) {
        close(fd);
        return 1;
    }
    opened = 1;
    {
        struct {
            const char *sym;
            const char *sig;
            const char *label;
        } simple[] = {
            {"mem_madvise_advice_edge", "iFv", "advice edges"},
            {"mem_madvise_dontneed_locked_partial", "iFv",
             "partial DONTNEED_LOCKED"},
            {"mem_madvise_shared_dontneed", "iFv", "shared DONTNEED"},
            {"mem_madvise_elf_reject", "iFv", "ELF DONTNEED reject"},
            {"mem_madvise_subpage_ro_reject", "iFv",
             "4K subpage read-only DONTNEED reject"},
            {"mem_madvise_elf_nondontneed_reject", "iFv",
             "ELF non-DONTNEED reject"},
            {"mem_madvise_ro_nondontneed_reject", "iFv",
             "read-only non-DONTNEED reject"},
        };
        size_t i;
        for (i = 0; i < sizeof(simple) / sizeof(simple[0]); i++) {
            typedef int (*probe_fn)(void);
            probe_fn fn = (probe_fn)lookup_sym(&s, name, simple[i].sym,
                                               simple[i].sig);
            if (fn != NULL) {
                int rc = fn();
                if (rc != 0)
                    TEST_FAIL(name, "%s failed rc=%d", simple[i].label, rc);
            }
        }
        {
            typedef int (*arg_fn)(int);
            arg_fn fn = (arg_fn)lookup_sym(
                &s, name, "mem_madvise_unaligned_nondontneed", "iFi");
            if (fn != NULL) {
                int rc = fn(sysconf(_SC_PAGESIZE) > 4096 ? 1 : 0);
                if (rc != 0)
                    TEST_FAIL(name,
                              "unaligned non-DONTNEED reject failed rc=%d",
                              rc);
            }
        }
        {
            typedef int (*mixed_fn)(int);
            mixed_fn fn = (mixed_fn)lookup_sym(&s, name,
                                               "mem_madvise_mixed_file",
                                               "iFi");
            if (fn != NULL) {
                int rc = fn(fd);
                if (rc != 0)
                    TEST_FAIL(name, "mixed file DONTNEED failed rc=%d", rc);
            }
        }
        {
            typedef int (*file_fn)(int);
            file_fn fn = (file_fn)lookup_sym(
                &s, name, "mem_madvise_file_nondontneed_reject", "iFi");
            if (fn != NULL) {
                int rc = fn(fd);
                if (rc != 0)
                    TEST_FAIL(name, "file non-DONTNEED reject failed rc=%d",
                              rc);
            }
        }
    }
    if (opened)
        session_close(&s, name);
    close(fd);
    if (count_open_fds() != fd_before)
        TEST_FAIL(name, "fd leak: before=%d after=%d",
                  fd_before, count_open_fds());
    return weft_test_failures != failures_before ? 1 : 0;
}

static int case_brk_fixed_remap_shrink(void)
{
    const char *name = "memory.brk_fixed_remap_shrink";
    int failures_before = weft_test_failures;
    int fd_before = count_open_fds();
    guest_session s;
    int opened = 0;

    if (session_open(&s, name) != 0)
        return 1;
    opened = 1;
    {
        typedef int (*probe_fn)(int64_t, uintptr_t);
        probe_fn fn = (probe_fn)lookup_sym(&s, name,
                                           "mem_brk_fixed_remap_shrink",
                                           "iFlL");
        if (fn != NULL) {
            uint64_t old = 0;
            int rc = fn(64 * 1024, (uintptr_t)&old);
            if (rc != 0) {
                TEST_FAIL(name, "fixed remap shrink probe failed rc=%d", rc);
            } else {
                uint64_t target = old + 0x4000u;
                size_t i;
                if (!maps_perms_ok(target, 0x4000u, "r--p"))
                    TEST_FAIL(name,
                              "remapped brk page lost read-only protection "
                              "after shrink");
                for (i = 0; i < 0x4000u; i++) {
                    unsigned char got =
                        *(volatile unsigned char *)(uintptr_t)(target + i);
                    if (got != (unsigned char)(0x70u + i * 13u)) {
                        TEST_FAIL(name,
                                  "remapped brk page content changed after "
                                  "shrink at offset %zu", i);
                        break;
                    }
                }
            }
        }
    }
    if (opened)
        session_close(&s, name);
    if (count_open_fds() != fd_before)
        TEST_FAIL(name, "fd leak: before=%d after=%d",
                  fd_before, count_open_fds());
    return weft_test_failures != failures_before ? 1 : 0;
}

/* ------------------------------------------------------------------ */
/* Fork-isolated case driver                                          */
/* ------------------------------------------------------------------ */
static int run_isolated(const char *name, int (*fn)(void))
{
    int failures_before = weft_test_failures;

    if (g_no_fork) {
        int rc = fn();
        if (rc == 0 && weft_test_failures == failures_before) {
            printf("[PASS] %s\n", name);
            fflush(stdout);
            return 0;
        }
        if (weft_test_failures == failures_before)
            TEST_FAIL(name, "case returned failure status %d", rc);
        fflush(stdout);
        return 1;
    }

    {
        int fds_before = count_open_fds();
        pid_t pid = fork();
        int status = 0;
        int timed_out = 0;
        int timeout_sec = case_timeout_seconds();

        if (pid < 0) {
            TEST_FAIL(name, "fork failed: %s", strerror(errno));
            return 1;
        }
        if (pid == 0) {
            struct rlimit rl = {0, 0};
            (void)setpgid(0, 0);
            setrlimit(RLIMIT_CORE, &rl);
            alarm((unsigned int)timeout_sec);
            {
                int rc = fn();
                fflush(stdout);
                fflush(stderr);
                _exit(rc == 0 ? 0 : 1);
            }
        }
        (void)setpgid(pid, pid);
        if (wait_child_timeout(pid, &status, timeout_sec * 1000,
                               &timed_out) < 0) {
            TEST_FAIL(name, "waitpid failed: %s", strerror(errno));
            return 1;
        }
        if (timed_out) {
            TEST_FAIL(name, "child timed out after %ds (process group killed)",
                      timeout_sec);
            return 1;
        }
        if (WIFSIGNALED(status)) {
            int sig = WTERMSIG(status);
            TEST_FAIL(name, "child terminated by signal %d (%s)%s",
                      sig, strsignal(sig),
                      sig == SIGALRM ? " [timeout]" : "");
            return 1;
        }
        if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            TEST_FAIL(name, "child failed (exit status=0x%x)", status);
            return 1;
        }
        if (count_open_fds() != fds_before) {
            TEST_FAIL(name, "fd leak in parent: before=%d after=%d",
                      fds_before, count_open_fds());
            return 1;
        }
    }
    printf("[PASS] %s\n", name);
    fflush(stdout);
    return 0;
}

int main(int argc, char **argv)
{
    int i;
    int failed = 0;

    if (argc == 4 && strcmp(argv[1], "--premap-once") == 0) {
        g_guest_path = argv[2];
        return premap_once(argv[3]) == 0 ? 0 : 1;
    }

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--guest") == 0 && i + 1 < argc) {
            g_guest_path = argv[++i];
        } else if (strcmp(argv[i], "--no-fork") == 0) {
            g_no_fork = 1;
        } else {
            printf("[FAIL] memory.args: unknown argument: %s\n", argv[i]);
            return 2;
        }
    }
    if (g_guest_path == NULL) {
        printf("[FAIL] memory.args: missing --guest <path>\n");
        return 2;
    }
    {
        const char *env = getenv("WEFT_NO_FORK");
        if (env != NULL && env[0] != '\0' && strcmp(env, "0") != 0)
            g_no_fork = 1;
    }
    {
        const char *env = getenv("WEFT_MEMORY_FAULT_SYMBOL");
        if (env != NULL && env[0] != '\0')
            g_fault_symbol = env;
    }

    failed += run_isolated("memory.map_fixed_anon", case_map_fixed_anon);
    failed += run_isolated("memory.map_fixed_file", case_map_fixed_file);
    failed += run_isolated("memory.map_fixed_host_heap_libc",
                           case_map_fixed_host_heap_libc);
    failed += run_isolated("memory.madvise_host_anon", case_madvise_host_anon);
    failed += run_isolated("memory.madvise_host_shared",
                           case_madvise_host_shared);
    failed += run_isolated("memory.madvise_host_stack_heap_libc",
                           case_madvise_host_stack_heap_libc);
    failed += run_isolated("memory.madvise_guest_allowed",
                           case_madvise_guest_allowed);
    failed += run_isolated("memory.madvise_guest_edges",
                           case_madvise_guest_edges);
    failed += run_isolated("memory.brk_grow_legal", case_brk_grow_legal);
    failed += run_isolated("memory.brk_fixed_remap_shrink",
                           case_brk_fixed_remap_shrink);
    failed += run_brk_fault_case("memory.brk_oob_read_current_end",
                                 BRK_FAULT_PROBE_CURRENT, 0, 4096, 0);
    failed += run_brk_fault_case("memory.brk_oob_write_current_end",
                                 BRK_FAULT_PROBE_CURRENT, 1, 4096, 0);
    failed += run_brk_fault_case("memory.brk_oob_read_arena_end",
                                 BRK_FAULT_PROBE_CURRENT, 0,
                                 ((uint64_t)1 << 30) - 4096, 0);
    failed += run_brk_fault_case("memory.brk_oob_write_arena_end",
                                 BRK_FAULT_PROBE_CURRENT, 1,
                                 ((uint64_t)1 << 30) - 4096, 0);
    failed += run_brk_fault_case("memory.brk_shrink_guard_read",
                                 BRK_FAULT_SHRINK_ACCESS, 0, 0, 4096);
    failed += run_brk_fault_case("memory.brk_shrink_guard_write",
                                 BRK_FAULT_SHRINK_ACCESS, 1, 0, 4096);
    failed += run_isolated("memory.guest_alloc", case_guest_alloc);
    failed += run_invalid_access_case();
    failed += run_isolated("memory.premap_aslr", case_premap_aslr);

    fflush(stdout);
    return failed == 0 ? 0 : 1;
}
