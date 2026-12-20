/*
 * Weft call-latency / startup / RSS / stability benchmark host runner.
 *
 * Each metric runs in its own forked child (unless --no-fork is given), and
 * each invocation uses a single weft_config.dynarec value because the shared
 * engine configuration is fixed by the first successful weft_load().
 *
 * Output:
 *   [INFO] / [BENCH] key=value lines, [PASS]/[FAIL] markers.
 *   Exit code 0 only if every case passed.
 *
 * This runner only uses the public libweft.so API and never reads host
 * BOX64_* environment variables: dynarec is selected via weft_config.dynarec.
 */
#define _GNU_SOURCE 1

#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "weft.h"

#define MAX_TRIALS 128
#define MAX_CALLS 10000000LL

static int g_dynarec = 0;
static int g_repeat = 100;
static long long g_calls = 20000;
static int g_trials = 5;
static int g_no_fork = 0;
static int g_tamper = 0;
static const char *g_guest = NULL;
static const char *g_case_name = "perf";

static void failf(const char *fmt, ...)
{
    va_list ap;
    printf("[FAIL] perf.dyn%d.%s: ", g_dynarec, g_case_name);
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    printf("\n");
    fflush(stdout);
}

static uint64_t now_ns(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static int count_open_fds(void)
{
    DIR *dir = opendir("/proc/self/fd");
    struct dirent *ent;
    int count = 0;

    if (dir == NULL) {
        return -1;
    }
    while ((ent = readdir(dir)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) {
            continue;
        }
        count++;
    }
    closedir(dir);
    return count;
}

static int count_direct_children(void)
{
    char path[128];
    char buf[4096];
    FILE *f;
    int count = 0;
    char *tok;

    snprintf(path, sizeof(path), "/proc/self/task/%d/children", (int)getpid());
    f = fopen(path, "r");
    if (f == NULL) {
        return 0;
    }
    if (fgets(buf, sizeof(buf), f) == NULL) {
        fclose(f);
        return 0;
    }
    fclose(f);
    tok = strtok(buf, " \n\t");
    while (tok != NULL) {
        if (atoi(tok) > 1) {
            count++;
        }
        tok = strtok(NULL, " \n\t");
    }
    return count;
}

static long read_rss_kb(void)
{
    FILE *f = fopen("/proc/self/statm", "r");
    long size = 0, resident = 0;
    long page_kb = sysconf(_SC_PAGESIZE) / 1024;

    if (f == NULL) {
        return -1;
    }
    if (fscanf(f, "%ld %ld", &size, &resident) != 2) {
        resident = -1;
    }
    fclose(f);
    if (resident < 0 || page_kb <= 0) {
        return -1;
    }
    return resident * page_kb;
}

static int cmp_double(const void *a, const void *b)
{
    double da = *(const double *)a;
    double db = *(const double *)b;
    if (da < db) {
        return -1;
    }
    if (da > db) {
        return 1;
    }
    return 0;
}

struct stats {
    double median;
    double mean;
    double min;
    double max;
};

static struct stats compute_stats(double *vals, int n)
{
    struct stats s = {0, 0, 0, 0};
    double sum = 0;
    int i;

    if (n <= 0) {
        return s;
    }
    qsort(vals, (size_t)n, sizeof(double), cmp_double);
    s.min = vals[0];
    s.max = vals[n - 1];
    for (i = 0; i < n; i++) {
        sum += vals[i];
    }
    s.mean = sum / n;
    if (n % 2 == 1) {
        s.median = vals[n / 2];
    } else {
        s.median = (vals[n / 2 - 1] + vals[n / 2]) / 2.0;
    }
    return s;
}

typedef struct session {
    weft_ctx *w;
    void *h;
} session;

static void close_session(session *s)
{
    if (s->w != NULL && s->h != NULL) {
        (void)weft_dlclose(s->w, s->h);
    }
    if (s->w != NULL) {
        (void)weft_unload(s->w);
    }
    s->h = NULL;
    s->w = NULL;
}

static int open_session(session *s, const char *guest)
{
    weft_config cfg;
    const char *err;

    memset(s, 0, sizeof(*s));
    memset(&cfg, 0, sizeof(cfg));
    cfg.struct_size = sizeof(cfg);
    cfg.abi_version = WEFT_ABI_VERSION;
    cfg.dynarec = g_dynarec;

    s->w = weft_load(&cfg);
    if (s->w == NULL) {
        err = weft_dlerror(NULL);
        failf("weft_load failed: %s", err ? err : "(no error)");
        return 1;
    }
    s->h = weft_dlopen(s->w, guest, RTLD_NOW);
    if (s->h == NULL) {
        err = weft_dlerror(s->w);
        failf("weft_dlopen(%s) failed: %s", guest, err ? err : "(no error)");
        close_session(s);
        return 1;
    }
    return 0;
}

static int expected_add_result(void)
{
    /* --tamper deliberately corrupts the expected value so the benchmark
     * harness must report [FAIL] and exit non-zero (negative self-check). */
    return g_tamper ? 43 : 7; /* add(3, 4) == 7 */
}

static int case_call(const char *guest)
{
    session s;
    int (*add_fn)(int, int);
    const char *(*hello_fn)(void);
    const char *err;
    double add_samples[MAX_TRIALS];
    double hello_samples[MAX_TRIALS];
    struct stats add_stats, hello_stats;
    int expected = expected_add_result();
    int bad = 0;
    int t;
    long long i;
    volatile long sink = 0;

    if (open_session(&s, guest) != 0) {
        return 1;
    }
    add_fn = (int (*)(int, int))weft_dlsym_with_signature(s.w, s.h, "add",
                                                         "iFii");
    hello_fn = (const char *(*)(void))weft_dlsym_with_signature(
        s.w, s.h, "hello", "pFv");
    if (add_fn == NULL || hello_fn == NULL) {
        err = weft_dlerror(s.w);
        failf("resolve add/hello failed: %s", err ? err : "(no error)");
        close_session(&s);
        return 1;
    }

    /* Warm up both call paths before measuring. */
    for (i = 0; i < 1000; i++) {
        int r = add_fn(3, 4);
        const char *h = hello_fn();
        if (r != expected) {
            failf("warmup add(3,4) returned %d, expected %d (tamper=%d)", r,
                  expected, g_tamper);
            close_session(&s);
            return 1;
        }
        if (h == NULL || strcmp(h, "hello from x86_64") != 0) {
            failf("warmup hello() returned %s", h ? h : "(null)");
            close_session(&s);
            return 1;
        }
    }

    for (t = 0; t < g_trials; t++) {
        uint64_t t0 = now_ns();
        for (i = 0; i < g_calls; i++) {
            int r = add_fn(3, 4);
            if (r != expected) {
                bad++;
            }
            sink += r;
        }
        hello_samples[t] = 0.0;
        {
            uint64_t t1 = now_ns();
            add_samples[t] = (double)(t1 - t0) / (double)g_calls;
        }
        t0 = now_ns();
        for (i = 0; i < g_calls; i++) {
            const char *h = hello_fn();
            sink += (long)(uintptr_t)h;
        }
        hello_samples[t] = (double)(now_ns() - t0) / (double)g_calls;
    }

    {
        const char *h = hello_fn();
        if (h == NULL || strcmp(h, "hello from x86_64") != 0) {
            failf("post-measurement hello() returned %s", h ? h : "(null)");
            close_session(&s);
            return 1;
        }
    }
    if (bad != 0) {
        failf("add(3,4) returned wrong result in %d/%lld calls", bad,
              g_calls * (long long)g_trials);
        close_session(&s);
        return 1;
    }
    if (sink == 0) {
        /* Keeps the compiler from eliding the call/accumulation loops. */
    }

    add_stats = compute_stats(add_samples, g_trials);
    hello_stats = compute_stats(hello_samples, g_trials);
    if (!(add_stats.median > 0.0) || !(hello_stats.median > 0.0) ||
        add_stats.median > 1e9 || hello_stats.median > 1e9) {
        failf("implausible call latency add=%.3f ns hello=%.3f ns",
              add_stats.median, hello_stats.median);
        close_session(&s);
        return 1;
    }

    printf("[BENCH] mode=dyn%d case=call.add trials=%d iters=%lld "
           "median_ns=%.2f mean_ns=%.2f min_ns=%.2f max_ns=%.2f\n",
           g_dynarec, g_trials, g_calls, add_stats.median, add_stats.mean,
           add_stats.min, add_stats.max);
    printf("[BENCH] mode=dyn%d case=call.hello trials=%d iters=%lld "
           "median_ns=%.2f mean_ns=%.2f min_ns=%.2f max_ns=%.2f\n",
           g_dynarec, g_trials, g_calls, hello_stats.median, hello_stats.mean,
           hello_stats.min, hello_stats.max);
    fflush(stdout);

    close_session(&s);
    return 0;
}

static int case_startup(const char *guest)
{
    double samples[MAX_TRIALS];
    struct stats st;
    int t;
    int expected = expected_add_result();

    if (g_trials < 1 || g_trials > MAX_TRIALS) {
        failf("invalid trials=%d", g_trials);
        return 1;
    }
    for (t = 0; t < g_trials; t++) {
        session s;
        weft_config cfg;
        int (*add_fn)(int, int);
        const char *(*hello_fn)(void);
        const char *err;
        uint64_t t0, t1;
        int r;

        memset(&s, 0, sizeof(s));
        memset(&cfg, 0, sizeof(cfg));
        cfg.struct_size = sizeof(cfg);
        cfg.abi_version = WEFT_ABI_VERSION;
        cfg.dynarec = g_dynarec;

        t0 = now_ns();
        s.w = weft_load(&cfg);
        if (s.w == NULL) {
            err = weft_dlerror(NULL);
            failf("startup trial %d weft_load failed: %s", t,
                  err ? err : "(no error)");
            return 1;
        }
        s.h = weft_dlopen(s.w, guest, RTLD_NOW);
        if (s.h == NULL) {
            err = weft_dlerror(s.w);
            failf("startup trial %d dlopen failed: %s", t,
                  err ? err : "(no error)");
            close_session(&s);
            return 1;
        }
        add_fn = (int (*)(int, int))weft_dlsym_with_signature(s.w, s.h, "add",
                                                             "iFii");
        hello_fn = (const char *(*)(void))weft_dlsym_with_signature(
            s.w, s.h, "hello", "pFv");
        if (add_fn == NULL || hello_fn == NULL) {
            err = weft_dlerror(s.w);
            failf("startup trial %d resolve failed: %s", t,
                  err ? err : "(no error)");
            close_session(&s);
            return 1;
        }
        r = add_fn(3, 4);
        if (r != expected) {
            failf("startup trial %d add(3,4) returned %d expected %d", t, r,
                  expected);
            close_session(&s);
            return 1;
        }
        if (weft_dlclose(s.w, s.h) != WEFT_OK) {
            failf("startup trial %d weft_dlclose failed", t);
            close_session(&s);
            return 1;
        }
        s.h = NULL;
        if (weft_unload(s.w) != WEFT_OK) {
            failf("startup trial %d weft_unload failed", t);
            s.w = NULL;
            return 1;
        }
        s.w = NULL;
        t1 = now_ns();
        samples[t] = (double)(t1 - t0) / 1e6;
    }

    st = compute_stats(samples, g_trials);
    if (!(st.median > 0.0) || st.median > 600000.0) {
        failf("implausible startup time %.3f ms", st.median);
        return 1;
    }
    printf("[BENCH] mode=dyn%d case=startup trials=%d median_ms=%.3f "
           "mean_ms=%.3f min_ms=%.3f max_ms=%.3f first_ms=%.3f\n",
           g_dynarec, g_trials, st.median, st.mean, st.min, st.max, samples[0]);
    fflush(stdout);
    return 0;
}

static int case_rss(const char *guest)
{
    session s;
    int (*add_fn)(int, int);
    const char *err;
    long rss_before, rss_1k, rss_10k;
    long growth_1k, growth_10k;
    int i;
    int expected = expected_add_result();

    if (open_session(&s, guest) != 0) {
        return 1;
    }
    add_fn = (int (*)(int, int))weft_dlsym_with_signature(s.w, s.h, "add",
                                                         "iFii");
    if (add_fn == NULL) {
        err = weft_dlerror(s.w);
        failf("resolve add failed: %s", err ? err : "(no error)");
        close_session(&s);
        return 1;
    }
    for (i = 0; i < 1000; i++) {
        if (add_fn(3, 4) != expected) {
            failf("warmup add(3,4) returned wrong result");
            close_session(&s);
            return 1;
        }
    }
    rss_before = read_rss_kb();
    for (i = 0; i < 1000; i++) {
        if (add_fn(3, 4) != expected) {
            failf("add(3,4) returned wrong result at rss iter %d", i);
            close_session(&s);
            return 1;
        }
    }
    rss_1k = read_rss_kb();
    for (i = 0; i < 9000; i++) {
        if (add_fn(3, 4) != expected) {
            failf("add(3,4) returned wrong result at rss iter %d", 1000 + i);
            close_session(&s);
            return 1;
        }
    }
    rss_10k = read_rss_kb();
    growth_1k = (rss_before > 0 && rss_1k > 0) ? (rss_1k - rss_before) : -1;
    growth_10k = (rss_before > 0 && rss_10k > 0) ? (rss_10k - rss_before) : -1;

    printf("[BENCH] mode=dyn%d case=rss iters_1k=1000 iters_10k=10000 "
           "rss_before_kb=%ld rss_after_1k_kb=%ld rss_after_10k_kb=%ld "
           "growth_1k_kb=%ld growth_10k_kb=%ld\n",
           g_dynarec, rss_before, rss_1k, rss_10k, growth_1k, growth_10k);
    fflush(stdout);

    if (rss_before <= 0 || rss_1k <= 0 || rss_10k <= 0) {
        failf("could not read VmRSS from /proc/self/statm");
        close_session(&s);
        return 1;
    }
    /* Generous threshold: catches runaway per-call leaks while allowing page
     * cache / allocator churn. */
    if (growth_1k > 32768 || growth_10k > 32768) {
        failf("RSS grew too much: growth_1k=%ld KiB growth_10k=%ld KiB "
              "(threshold 32768 KiB)",
              growth_1k, growth_10k);
        close_session(&s);
        return 1;
    }
    close_session(&s);
    return 0;
}

static int case_stability(const char *guest)
{
    int fds_before, fds_after;
    int children_before, children_after;
    long rss_before, rss_after, rss_growth;
    uint64_t t0, t1;
    int cycles = 0;
    int expected = expected_add_result();
    int i;
    int ok = 0;

    /* One warm-up cycle so the measured RSS baseline includes the engine's
     * one-time mappings and the guest library is already in page cache. */
    {
        session s;
        int (*add_fn)(int, int);
        if (open_session(&s, guest) != 0) {
            failf("stability warmup open failed");
            return 1;
        }
        add_fn = (int (*)(int, int))weft_dlsym_with_signature(
            s.w, s.h, "add", "iFii");
        if (add_fn == NULL || add_fn(3, 4) != expected) {
            failf("stability warmup add(3,4) failed or returned wrong result");
            close_session(&s);
            return 1;
        }
        if (weft_dlclose(s.w, s.h) != WEFT_OK) {
            failf("stability warmup weft_dlclose failed");
            close_session(&s);
            return 1;
        }
        s.h = NULL;
        if (weft_unload(s.w) != WEFT_OK) {
            failf("stability warmup weft_unload failed");
            return 1;
        }
    }

    fds_before = count_open_fds();
    children_before = count_direct_children();
    rss_before = read_rss_kb();
    t0 = now_ns();

    for (i = 0; i < g_repeat; i++) {
        session s;
        int (*add_fn)(int, int);
        const char *(*hello_fn)(void);
        char *(*dup_fn)(const char *);
        void (*free_fn)(char *);
        const char *err;
        char *str;

        if (open_session(&s, guest) != 0) {
            failf("stability cycle %d/%d open failed", i + 1, g_repeat);
            return 1;
        }
        add_fn = (int (*)(int, int))weft_dlsym_with_signature(
            s.w, s.h, "add", "iFii");
        hello_fn = (const char *(*)(void))weft_dlsym_with_signature(
            s.w, s.h, "hello", "pFv");
        dup_fn = (char *(*)(const char *))weft_dlsym_with_signature(
            s.w, s.h, "dup_str", "pFp");
        free_fn = (void (*)(char *))weft_dlsym_with_signature(
            s.w, s.h, "free_str", "vFp");
        if (add_fn == NULL || hello_fn == NULL || dup_fn == NULL ||
            free_fn == NULL) {
            err = weft_dlerror(s.w);
            failf("stability cycle %d resolve failed: %s", i + 1,
                  err ? err : "(no error)");
            close_session(&s);
            return 1;
        }
        if (add_fn(3, 4) != expected) {
            failf("stability cycle %d add(3,4) wrong (tamper=%d)", i + 1,
                  g_tamper);
            close_session(&s);
            return 1;
        }
        {
            const char *h = hello_fn();
            if (h == NULL || strcmp(h, "hello from x86_64") != 0) {
                failf("stability cycle %d hello()=%s", i + 1,
                      h ? h : "(null)");
                close_session(&s);
                return 1;
            }
        }
        str = dup_fn("stability");
        if (str == NULL || strcmp(str, "stability") != 0) {
            failf("stability cycle %d dup_str failed", i + 1);
            if (str != NULL) {
                free_fn(str);
            }
            close_session(&s);
            return 1;
        }
        free_fn(str);
        if (weft_dlclose(s.w, s.h) != WEFT_OK) {
            failf("stability cycle %d weft_dlclose failed", i + 1);
            close_session(&s);
            return 1;
        }
        s.h = NULL;
        if (weft_unload(s.w) != WEFT_OK) {
            failf("stability cycle %d weft_unload failed", i + 1);
            s.w = NULL;
            return 1;
        }
        s.w = NULL;
        cycles++;
    }
    t1 = now_ns();
    ok = 1;

    fds_after = count_open_fds();
    children_after = count_direct_children();
    rss_after = read_rss_kb();
    rss_growth = (rss_before > 0 && rss_after > 0) ? (rss_after - rss_before)
                                                   : -1;

    printf("[BENCH] mode=dyn%d case=stability cycles=%d ok=%d fd_before=%d "
           "fd_after=%d children_before=%d children_after=%d "
           "rss_before_kb=%ld rss_after_kb=%ld rss_growth_kb=%ld "
           "elapsed_ms=%.1f\n",
           g_dynarec, cycles, ok, fds_before, fds_after, children_before,
           children_after, rss_before, rss_after, rss_growth,
           (double)(t1 - t0) / 1e6);
    fflush(stdout);

    if (cycles != g_repeat) {
        failf("only %d/%d stability cycles completed", cycles, g_repeat);
        return 1;
    }
    if (fds_before < 0 || fds_after != fds_before) {
        failf("fd leak across %d cycles: before=%d after=%d", cycles,
              fds_before, fds_after);
        return 1;
    }
    if (children_after != children_before) {
        failf("child process leak across %d cycles: before=%d after=%d",
              cycles, children_before, children_after);
        return 1;
    }
    if (rss_growth > 65536) {
        failf("RSS grew too large across %d cycles: %ld KiB (threshold 65536)",
              cycles, rss_growth);
        return 1;
    }
    return 0;
}

typedef int (*case_fn)(const char *guest);

static int run_case(const char *tag, case_fn fn)
{
    char full[128];
    int rc;

    snprintf(full, sizeof(full), "perf.dyn%d.%s", g_dynarec, tag);
    g_case_name = tag;

    if (g_no_fork) {
        rc = fn(g_guest);
        if (rc == 0) {
            printf("[PASS] %s\n", full);
            fflush(stdout);
            return 0;
        }
        fflush(stdout);
        return 1;
    }

    fflush(stdout);
    fflush(stderr);
    {
        pid_t pid;
        int status = 0;
        int fds_before = count_open_fds();
        int fds_after;

        pid = fork();
        if (pid < 0) {
            failf("fork failed: %s", strerror(errno));
            return 1;
        }
        if (pid == 0) {
            int crc = fn(g_guest);
            fflush(stdout);
            fflush(stderr);
            _exit(crc == 0 ? 0 : 1);
        }
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
        }
        fds_after = count_open_fds();
        if (!WIFEXITED(status)) {
            if (WIFSIGNALED(status)) {
                failf("child terminated by signal %d (%s)", WTERMSIG(status),
                      strsignal(WTERMSIG(status)));
            } else {
                failf("child ended abnormally (status=0x%x)", status);
            }
            return 1;
        }
        if (WEXITSTATUS(status) != 0) {
            failf("child exited with code %d", WEXITSTATUS(status));
            return 1;
        }
        if (fds_before >= 0 && fds_after != fds_before) {
            failf("runner fd count changed: before=%d after=%d", fds_before,
                  fds_after);
            return 1;
        }
        printf("[PASS] %s\n", full);
        fflush(stdout);
        return 0;
    }
}

int main(int argc, char **argv)
{
    int i;
    int fails = 0;
    int total = 0;

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--dynarec") == 0 && i + 1 < argc) {
            g_dynarec = atoi(argv[++i]);
        } else if (strncmp(argv[i], "--dynarec=", 10) == 0) {
            g_dynarec = atoi(argv[i] + 10);
        } else if (strcmp(argv[i], "--repeat") == 0 && i + 1 < argc) {
            g_repeat = atoi(argv[++i]);
        } else if (strncmp(argv[i], "--repeat=", 9) == 0) {
            g_repeat = atoi(argv[i] + 9);
        } else if (strcmp(argv[i], "--calls") == 0 && i + 1 < argc) {
            g_calls = atoll(argv[++i]);
        } else if (strncmp(argv[i], "--calls=", 8) == 0) {
            g_calls = atoll(argv[i] + 8);
        } else if (strcmp(argv[i], "--trials") == 0 && i + 1 < argc) {
            g_trials = atoi(argv[++i]);
        } else if (strncmp(argv[i], "--trials=", 9) == 0) {
            g_trials = atoi(argv[i] + 9);
        } else if (strcmp(argv[i], "--guest") == 0 && i + 1 < argc) {
            g_guest = argv[++i];
        } else if (strncmp(argv[i], "--guest=", 8) == 0) {
            g_guest = argv[i] + 8;
        } else if (strcmp(argv[i], "--no-fork") == 0) {
            g_no_fork = 1;
        } else if (strcmp(argv[i], "--tamper") == 0) {
            g_tamper = 1;
        } else if (strcmp(argv[i], "--help") == 0) {
            printf("usage: %s --guest PATH [--dynarec 0|1] [--repeat N] "
                   "[--calls N] [--trials N] [--no-fork] [--tamper]\n",
                   argv[0]);
            return 0;
        } else {
            fprintf(stderr, "bench_host: unknown argument: %s\n", argv[i]);
            return 2;
        }
    }
    if (g_guest == NULL) {
        fprintf(stderr, "bench_host: --guest PATH is required\n");
        return 2;
    }
    if (g_dynarec != 0 && g_dynarec != 1) {
        fprintf(stderr, "bench_host: invalid --dynarec %d\n", g_dynarec);
        return 2;
    }
    if (g_repeat < 1) {
        g_repeat = 1;
    }
    if (g_repeat > 10000) {
        fprintf(stderr, "bench_host: --repeat too large (max 10000)\n");
        return 2;
    }
    if (g_calls < 1 || g_calls > MAX_CALLS) {
        fprintf(stderr, "bench_host: invalid --calls %lld\n", g_calls);
        return 2;
    }
    if (g_trials < 1 || g_trials > MAX_TRIALS) {
        fprintf(stderr, "bench_host: invalid --trials %d\n", g_trials);
        return 2;
    }

    {
        static const struct {
            const char *tag;
            case_fn fn;
        } cases[] = {
            {"call.add+hello", case_call},
            {"startup", case_startup},
            {"rss", case_rss},
            {"stability", case_stability},
        };
        size_t c;
        for (c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
            total++;
            fails += run_case(cases[c].tag, cases[c].fn);
        }
    }

    printf("bench_host dyn%d summary: %d/%d cases passed\n", g_dynarec,
           total - fails, total);
    fflush(stdout);
    return fails == 0 ? 0 : 1;
}
