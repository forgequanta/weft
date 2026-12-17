/*
 * Host runner for the memory-boundary initial suite (task 6.4a, TDD red).
 *
 * Each test case runs in a forked child so a guest crash cannot take down
 * the runner.  The parent checks exit status, signals, fd leaks and timeouts.
 * A fatal illegal-address probe is checked specially: it must either kill
 * the isolated child with SIGSEGV/SIGBUS or return an explicit error.
 */
#define _GNU_SOURCE

#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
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

static const char *g_guest_path = NULL;
static int g_no_fork = 0;

#define CASE_TIMEOUT_SEC 20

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
            &s, name, "mem_access_illegal", "iFL");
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

static int contains_keyword(const char *buf)
{
    /* Only engine-emitted diagnostic vocabulary counts; avoid generic words
     * such as "invalid"/"error"/"guest" that test names themselves contain. */
    static const char *const keys[] = {
        "sigsegv", "sigbus", "guest_pc", "pc=", "fault", "violat",
        "unmapped", "offset", "elf"
    };
    char lower[16384];
    size_t i, n = strlen(buf);

    if (n >= sizeof(lower))
        n = sizeof(lower) - 1;
    for (i = 0; i < n; i++)
        lower[i] = (char)((buf[i] >= 'A' && buf[i] <= 'Z')
                              ? (buf[i] - 'A' + 'a')
                              : buf[i]);
    lower[n] = '\0';
    for (i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        if (strstr(lower, keys[i]) != NULL)
            return 1;
    }
    return 0;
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
        close(pfd[0]);
        dup2(pfd[1], STDOUT_FILENO);
        dup2(pfd[1], STDERR_FILENO);
        if (pfd[1] != STDOUT_FILENO && pfd[1] != STDERR_FILENO)
            close(pfd[1]);
        setrlimit(RLIMIT_CORE, &rl);
        alarm(CASE_TIMEOUT_SEC);
        {
            int rc = case_invalid_access_raw();
            fflush(stdout);
            fflush(stderr);
            _exit(rc == 42 ? 42 : (rc == 0 ? 0 : 1));
        }
    }
    close(pfd[1]);
    while (used < sizeof(buf) - 1) {
        n = read(pfd[0], buf + used, sizeof(buf) - 1 - used);
        if (n <= 0)
            break;
        used += (size_t)n;
    }
    buf[used] = '\0';
    close(pfd[0]);
    if (waitpid(pid, &status, 0) < 0) {
        TEST_FAIL(name, "waitpid failed: %s", strerror(errno));
        return 1;
    }
    if (used > 0) {
        fputs(buf, stdout);
        if (buf[used - 1] != '\n')
            fputc('\n', stdout);
        fflush(stdout);
    }

    if (WIFSIGNALED(status)) {
        int sig = WTERMSIG(status);
        if ((sig == SIGSEGV || sig == SIGBUS) && contains_keyword(buf)) {
            printf("[PASS] %s\n", name);
            fflush(stdout);
            return 0;
        }
        if (sig == SIGSEGV || sig == SIGBUS) {
            TEST_FAIL(name,
                      "guest fault produced signal %d without engine diagnostic output",
                      sig);
            return 1;
        }
        TEST_FAIL(name, "child terminated by unexpected signal %d (%s)",
                  sig, strsignal(sig));
        return 1;
    }
    if (WIFEXITED(status)) {
        int code = WEXITSTATUS(status);
        if (code == 42 && contains_keyword(buf)) {
            printf("[PASS] %s\n", name);
            fflush(stdout);
            return 0;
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

        if (pid < 0) {
            TEST_FAIL(name, "fork failed for ASLR iteration %d: %s",
                      i + 1, strerror(errno));
            break;
        }
        if (pid == 0) {
            struct rlimit rl = {0, 0};
            setrlimit(RLIMIT_CORE, &rl);
            alarm(CASE_TIMEOUT_SEC);
            execl("/proc/self/exe", "host_memory",
                  "--premap-once", g_guest_path, name, (char *)NULL);
            _exit(127);
        }
        if (waitpid(pid, &status, 0) < 0) {
            TEST_FAIL(name, "waitpid failed for ASLR iteration %d: %s",
                      i + 1, strerror(errno));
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

        if (pid < 0) {
            TEST_FAIL(name, "fork failed: %s", strerror(errno));
            return 1;
        }
        if (pid == 0) {
            struct rlimit rl = {0, 0};
            setrlimit(RLIMIT_CORE, &rl);
            alarm(CASE_TIMEOUT_SEC);
            {
                int rc = fn();
                fflush(stdout);
                fflush(stderr);
                _exit(rc == 0 ? 0 : 1);
            }
        }
        if (waitpid(pid, &status, 0) < 0) {
            TEST_FAIL(name, "waitpid failed: %s", strerror(errno));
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

    failed += run_isolated("memory.map_fixed_anon", case_map_fixed_anon);
    failed += run_isolated("memory.map_fixed_file", case_map_fixed_file);
    failed += run_isolated("memory.guest_alloc", case_guest_alloc);
    failed += run_invalid_access_case();
    failed += run_isolated("memory.premap_aslr", case_premap_aslr);

    fflush(stdout);
    return failed == 0 ? 0 : 1;
}
