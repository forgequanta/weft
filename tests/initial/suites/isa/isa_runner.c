/*
 * Host runner for the Weft ISA guest suite (task 1.5).
 *
 * Usage: isa_runner <path-to-guest_isa.so>
 *
 * Each test case is executed in its own forked child so a guest crash cannot
 * take down the runner.  Children load the guest through libweft, resolve the
 * exported function with weft_dlsym_with_signature (all exports use scalar
 * int/long signatures), and report a one-line failure detail back to the
 * parent through a pipe.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <dlfcn.h>
#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "weft.h"

static const char *g_guest_path = NULL;
static const char *g_target_sym = NULL;
static const char *g_target_sig = "iFv";

static void write_all(int fd, const char *buf, size_t len)
{
    while (len > 0) {
        ssize_t n = write(fd, buf, len);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        buf += n;
        len -= (size_t)n;
    }
}

static void child_fail(int fd, const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n < 0)
        return;
    if ((size_t)n >= sizeof(buf))
        n = (int)sizeof(buf) - 1;
    write_all(fd, buf, (size_t)n);
}

struct guest_ctx {
    weft_ctx *w;
    void *h;
};

static int open_guest(struct guest_ctx *g, int fd)
{
    memset(g, 0, sizeof(*g));
    g->w = weft_load(NULL);
    if (!g->w) {
        child_fail(fd, "weft_load(NULL) failed");
        return -1;
    }
    g->h = weft_dlopen(g->w, g_guest_path, RTLD_NOW);
    if (!g->h) {
        const char *err = weft_dlerror(g->w);
        child_fail(fd, "weft_dlopen(%s) failed%s%s", g_guest_path,
                   err ? ": " : "", err ? err : " (no dlerror)");
        weft_unload(g->w);
        g->w = NULL;
        return -1;
    }
    return 0;
}

static void close_guest(struct guest_ctx *g)
{
    if (g->h)
        weft_dlclose(g->w, g->h);
    if (g->w)
        weft_unload(g->w);
    g->h = NULL;
    g->w = NULL;
}

/* Child body for preflight: load and resolve a symbol, but do not call it. */
static int child_preflight(int fd)
{
    struct guest_ctx g;
    if (open_guest(&g, fd) != 0)
        return 1;
    void *sym = weft_dlsym_with_signature(g.w, g.h, "isa_arith", "iFv");
    if (!sym) {
        const char *err = weft_dlerror(g.w);
        child_fail(fd, "weft_dlsym_with_signature(isa_arith, \"iFv\") failed%s%s",
                   err ? ": " : "", err ? err : " (no dlerror)");
        close_guest(&g);
        return 1;
    }
    close_guest(&g);
    return 0;
}

/* Child body for an `int fn(void)` case that must return 0. */
static int child_zero(int fd)
{
    struct guest_ctx g;
    if (open_guest(&g, fd) != 0)
        return 1;

    void *sym = weft_dlsym_with_signature(g.w, g.h, g_target_sym, g_target_sig);
    if (!sym) {
        const char *err = weft_dlerror(g.w);
        child_fail(fd, "weft_dlsym_with_signature(%s, \"%s\") failed%s%s",
                   g_target_sym, g_target_sig,
                   err ? ": " : "", err ? err : " (no dlerror)");
        close_guest(&g);
        return 1;
    }

    int (*fn)(void) = (int (*)(void))sym;
    int rc = fn();
    close_guest(&g);
    if (rc != 0) {
        child_fail(fd, "guest returned %d (expected 0)", rc);
        return 1;
    }
    return 0;
}

static int child_add_i32(int fd)
{
    struct guest_ctx g;
    if (open_guest(&g, fd) != 0)
        return 1;
    void *sym = weft_dlsym_with_signature(g.w, g.h, "isa_add_i32", "iFii");
    if (!sym) {
        const char *err = weft_dlerror(g.w);
        child_fail(fd, "weft_dlsym_with_signature(isa_add_i32, \"iFii\") failed%s%s",
                   err ? ": " : "", err ? err : " (no dlerror)");
        close_guest(&g);
        return 1;
    }
    int (*fn)(int, int) = (int (*)(int, int))sym;
    int got = fn(-123456, 654321);
    close_guest(&g);
    if (got != 530865) {
        child_fail(fd, "isa_add_i32(-123456, 654321) = %d, expected 530865", got);
        return 1;
    }
    return 0;
}

static int child_mix_i64(int fd)
{
    struct guest_ctx g;
    if (open_guest(&g, fd) != 0)
        return 1;
    void *sym = weft_dlsym_with_signature(g.w, g.h, "isa_mix_i64", "lFll");
    if (!sym) {
        const char *err = weft_dlerror(g.w);
        child_fail(fd, "weft_dlsym_with_signature(isa_mix_i64, \"lFll\") failed%s%s",
                   err ? ": " : "", err ? err : " (no dlerror)");
        close_guest(&g);
        return 1;
    }
    long (*fn)(long, long) = (long (*)(long, long))sym;
    long got = fn(0x123456789abcL, 0x0fedcba9876L);
    close_guest(&g);
    if (got != 140249500826744L) {
        child_fail(fd, "isa_mix_i64 = %ld, expected 140249500826744", got);
        return 1;
    }
    return 0;
}

/* Child body that resolves `long fn(void)` and writes the value to a pipe. */
static int child_probe_i64(int fd)
{
    struct guest_ctx g;
    if (open_guest(&g, fd) != 0)
        return 1;
    void *sym = weft_dlsym_with_signature(g.w, g.h, g_target_sym, "lFv");
    if (!sym) {
        const char *err = weft_dlerror(g.w);
        child_fail(fd, "dlsym %s failed%s%s", g_target_sym,
                   err ? ": " : "", err ? err : " (no dlerror)");
        close_guest(&g);
        return 1;
    }
    long (*fn)(void) = (long (*)(void))sym;
    long v = fn();
    close_guest(&g);
    write_all(fd, (const char *)&v, sizeof(v));
    return 0;
}

typedef int (*child_fn)(int fd);

/* Run a child and print [PASS]/[FAIL] for `case_name`. Returns 0 on pass. */
static int run_case_fn(const char *case_name, child_fn fn)
{
    int fds[2];
    if (pipe(fds) != 0) {
        printf("[FAIL] isa.%s: pipe failed: %s\n", case_name, strerror(errno));
        return 1;
    }
    fflush(stdout);
    pid_t pid = fork();
    if (pid < 0) {
        printf("[FAIL] isa.%s: fork failed: %s\n", case_name, strerror(errno));
        close(fds[0]);
        close(fds[1]);
        return 1;
    }
    if (pid == 0) {
        close(fds[0]);
        int rc = fn(fds[1]);
        close(fds[1]);
        _exit(rc == 0 ? 0 : 1);
    }

    close(fds[1]);
    char detail[1024];
    size_t used = 0;
    for (;;) {
        ssize_t n = read(fds[0], detail + used, sizeof(detail) - 1 - used);
        if (n > 0) {
            used += (size_t)n;
            if (used >= sizeof(detail) - 1)
                break;
            continue;
        }
        if (n < 0 && errno == EINTR)
            continue;
        break;
    }
    close(fds[0]);
    detail[used] = '\0';

    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR)
            break;
    }

    if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
        printf("[PASS] isa.%s\n", case_name);
        fflush(stdout);
        return 0;
    }
    if (WIFSIGNALED(status)) {
        if (used)
            printf("[FAIL] isa.%s: child killed by signal %d (%s)\n",
                   case_name, WTERMSIG(status), detail);
        else
            printf("[FAIL] isa.%s: child killed by signal %d\n",
                   case_name, WTERMSIG(status));
    } else {
        int code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
        if (used)
            printf("[FAIL] isa.%s: %s\n", case_name, detail);
        else
            printf("[FAIL] isa.%s: child exited with status %d (no detail)\n",
                   case_name, code);
    }
    fflush(stdout);
    return 1;
}

static int run_zero_case(const char *case_name, const char *sym)
{
    g_target_sym = sym;
    g_target_sig = "iFv";
    return run_case_fn(case_name, child_zero);
}

static int probe_i64(const char *sym, long *out, char *errbuf, size_t errlen)
{
    int fds[2];
    *out = 0;
    if (errbuf && errlen)
        errbuf[0] = '\0';
    if (pipe(fds) != 0)
        return -1;
    fflush(stdout);
    pid_t pid = fork();
    if (pid < 0) {
        close(fds[0]);
        close(fds[1]);
        return -1;
    }
    if (pid == 0) {
        close(fds[0]);
        g_target_sym = sym;
        int rc = child_probe_i64(fds[1]);
        close(fds[1]);
        _exit(rc == 0 ? 0 : 1);
    }
    close(fds[1]);
    char buf[512];
    size_t used = 0;
    for (;;) {
        ssize_t n = read(fds[0], buf + used, sizeof(buf) - 1 - used);
        if (n > 0) {
            used += (size_t)n;
            if (used >= sizeof(buf) - 1)
                break;
            continue;
        }
        if (n < 0 && errno == EINTR)
            continue;
        break;
    }
    close(fds[0]);
    buf[used] = '\0';
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR)
            break;
    }
    if (!(WIFEXITED(status) && WEXITSTATUS(status) == 0)) {
        if (errbuf && errlen) {
            if (used)
                snprintf(errbuf, errlen, "%.*s", (int)(errlen ? errlen - 1 : 0), buf);
            else if (WIFSIGNALED(status))
                snprintf(errbuf, errlen, "probe child killed by signal %d",
                         WTERMSIG(status));
            else
                snprintf(errbuf, errlen, "probe child failed");
        }
        return -1;
    }
    if (used < sizeof(long)) {
        if (errbuf && errlen)
            snprintf(errbuf, errlen, "probe returned %zu bytes (expected %zu)",
                     used, sizeof(long));
        return -1;
    }
    memcpy(out, buf, sizeof(long));
    return 0;
}

static int preflight(void)
{
    /* Load + dlsym check before running all cases. */
    return run_case_fn("setup", child_preflight);
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "Usage: %s <guest_isa.so>\n", argv[0]);
        return 2;
    }
    g_guest_path = argv[1];

    int failures = 0;
    if (preflight() != 0) {
        printf("[FAIL] isa.run: preflight load/dlsym failed; "
               "libweft loading path is not implemented yet or broken\n");
        fflush(stdout);
        return 1;
    }

    static const struct {
        const char *name;
        const char *sym;
    } zero_cases[] = {
        { "arith", "isa_arith" },
        { "cond", "isa_cond" },
        { "shift", "isa_shift" },
        { "sign_extend", "isa_sign_extend" },
        { "sse2_arith", "isa_sse2_arith" },
        { "ssse3_pshufb", "isa_ssse3_pshufb" },
        { "sse4_ptest", "isa_sse4_ptest" },
        { "sse4_pcmpistri", "isa_sse4_pcmpistri" },
        { "simd_intrinsics", "isa_simd_intrinsics" },
        { "x87_longdouble", "isa_x87_longdouble" },
        { "atomic_threads", "isa_atomic_threads" },
        { "string_memory", "isa_string_memory" },
        { "tls_models", "isa_tls_models" },
        { "control_flow", "isa_control_flow" },
        { "malloc_basic", "isa_malloc_basic" },
        { "fopen_basic", "isa_fopen_basic" },
        { "pthread_basic", "isa_pthread_basic" },
    };

    for (size_t i = 0; i < sizeof(zero_cases) / sizeof(zero_cases[0]); i++)
        failures += run_zero_case(zero_cases[i].name, zero_cases[i].sym);

    failures += run_case_fn("add_i32", child_add_i32);
    failures += run_case_fn("mix_i64", child_mix_i64);

    /* Optional CPU feature-gated cases (AVX / CRC32). */
    long features = 0;
    char probe_err[256];
    if (probe_i64("isa_cpu_features", &features, probe_err, sizeof(probe_err)) != 0) {
        printf("[SKIP] isa.avx: CPU feature probe unavailable (%s)\n", probe_err);
        printf("[SKIP] isa.crc32: CPU feature probe unavailable (%s)\n", probe_err);
    } else {
        if (features & 2) {
            failures += run_zero_case("avx", "isa_avx_vec");
        } else {
            printf("[SKIP] isa.avx: guest CPUID reports AVX unsupported\n");
        }
        if (features & 4) {
            failures += run_zero_case("crc32", "isa_crc32");
        } else {
            printf("[SKIP] isa.crc32: guest CPUID reports CRC32 (SSE4.2) unsupported\n");
        }
    }

    /* TLS local-exec model: only attempted if the fixture toolchain built it. */
    long tls_le = 0;
    if (probe_i64("isa_tls_local_exec_supported", &tls_le,
                  probe_err, sizeof(probe_err)) != 0) {
        printf("[SKIP] isa.tls_local_exec: TLS model probe unavailable (%s)\n",
               probe_err);
    } else if (tls_le == 1) {
        failures += run_zero_case("tls_local_exec", "isa_tls_local_exec");
    } else {
        printf("[SKIP] isa.tls_local_exec: x86_64 shared library link rejects "
               "R_X86_64_TPOFF32 local-exec TLS relocation in this toolchain\n");
    }

    if (failures != 0) {
        printf("[FAIL] isa.summary: %d case(s) failed\n", failures);
        fflush(stdout);
        return 1;
    }
    printf("[PASS] isa.summary: all cases passed\n");
    fflush(stdout);
    return 0;
}
