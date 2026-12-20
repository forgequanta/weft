/*
 * Optional real libbrowserengine-x86_64.so call-latency / RSS benchmark.
 *
 * Uses only libweft.so public APIs with an isolated HOME (prepared by
 * tests/perf/bench_calls.sh) and never modifies /opt/baidunetdisk or user HOME
 * configuration.  The engine's fork+execve of the x86 netdisk_service helper
 * lands back in this binary with that path as argv[1]; we diagnose and exit
 * 126 fast (embedded Weft has no x86-exe CLI entry) and clean up any direct
 * child processes at the end of the run.
 */
#define _GNU_SOURCE 1

#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <signal.h>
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

#define REAL_PATHS                                                             \
    "/opt/baidunetdisk:/opt/baidunetdisk/x86_64:"                              \
    "/usr/gnemul/lat-x86_64/usr/lib/x86_64-linux-gnu:"                         \
    "/usr/gnemul/lat-x86_64/usr/lib:"                                          \
    "/usr/gnemul/lat-x86_64/lib/x86_64-linux-gnu:"                             \
    "/usr/gnemul/lat-x86_64/lib"
#define EXPECTED_VERSION "1.3.7.42"
#define MAX_TRIALS 64

typedef const char *(*get_version_fn)(void);
typedef char *(*get_param_fn)(int32_t, int32_t *);
typedef uint32_t (*engine_free_fn)(const char *);

static int g_dynarec = 0;
static long long g_calls = 200;
static int g_trials = 5;
static const char *g_lib = "/opt/baidunetdisk/libbrowserengine-x86_64.so";

static void failf(const char *fmt, ...)
{
    va_list ap;
    printf("[FAIL] perf.real.dyn%d: ", g_dynarec);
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

static void sleep_ms(int ms)
{
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
    }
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

static int cleanup_direct_children(void)
{
    char path[128];
    char buf[4096];
    FILE *f;
    int found = 0;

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
    {
        char *tok = strtok(buf, " \n\t");
        while (tok != NULL) {
            pid_t pid = (pid_t)atoi(tok);
            if (pid > 1) {
                found++;
                (void)kill(pid, SIGTERM);
            }
            tok = strtok(NULL, " \n\t");
        }
    }
    if (found > 0) {
        int i;
        for (i = 0; i < 20; i++) {
            int st = 0;
            pid_t r = waitpid(-1, &st, WNOHANG);
            if (r <= 0) {
                break;
            }
            sleep_ms(10);
        }
    }
    return found;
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

int main(int argc, char **argv)
{
    weft_ctx *w = NULL;
    void *h = NULL;
    get_version_fn getver;
    get_param_fn getparam;
    engine_free_fn freefn;
    const char *err;
    const char *ver;
    int i;
    double samples[MAX_TRIALS];
    struct stats st;
    long rss_before, rss_after, rss_growth;
    int rss_loop_bad = 0;

    /* Guest fork+execve of the x86 helper re-execs this host binary with the
     * helper path as argv[1].  Fail fast and clearly; no service is needed. */
    if (argc > 1 && strcmp(argv[1], "/opt/baidunetdisk/netdisk_service") == 0) {
        fprintf(stderr,
                "[INFO] perf.real: guest execve of x86 netdisk_service is "
                "unsupported by embedded Weft (no x86-exe CLI re-exec); "
                "helper exiting\n");
        return 126;
    }

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--dynarec") == 0 && i + 1 < argc) {
            g_dynarec = atoi(argv[++i]);
        } else if (strncmp(argv[i], "--dynarec=", 10) == 0) {
            g_dynarec = atoi(argv[i] + 10);
        } else if (strcmp(argv[i], "--calls") == 0 && i + 1 < argc) {
            g_calls = atoll(argv[++i]);
        } else if (strncmp(argv[i], "--calls=", 8) == 0) {
            g_calls = atoll(argv[i] + 8);
        } else if (strcmp(argv[i], "--trials") == 0 && i + 1 < argc) {
            g_trials = atoi(argv[++i]);
        } else if (strncmp(argv[i], "--trials=", 9) == 0) {
            g_trials = atoi(argv[i] + 9);
        } else if (strcmp(argv[i], "--lib") == 0 && i + 1 < argc) {
            g_lib = argv[++i];
        } else if (strncmp(argv[i], "--lib=", 6) == 0) {
            g_lib = argv[i] + 6;
        } else if (strcmp(argv[i], "--help") == 0) {
            printf("usage: %s [--dynarec 0|1] [--lib PATH] [--calls N] "
                   "[--trials N]\n",
                   argv[0]);
            return 0;
        } else {
            fprintf(stderr, "bench_real: unknown argument: %s\n", argv[i]);
            return 2;
        }
    }
    if (g_dynarec != 0 && g_dynarec != 1) {
        fprintf(stderr, "bench_real: invalid --dynarec %d\n", g_dynarec);
        return 2;
    }
    if (g_calls < 1 || g_calls > 1000000) {
        fprintf(stderr, "bench_real: invalid --calls %lld\n", g_calls);
        return 2;
    }
    if (g_trials < 1 || g_trials > MAX_TRIALS) {
        fprintf(stderr, "bench_real: invalid --trials %d\n", g_trials);
        return 2;
    }

    {
        weft_config cfg;
        memset(&cfg, 0, sizeof(cfg));
        cfg.struct_size = sizeof(cfg);
        cfg.abi_version = WEFT_ABI_VERSION;
        cfg.library_paths = REAL_PATHS;
        cfg.dynarec = g_dynarec;
        w = weft_load(&cfg);
        if (w == NULL) {
            err = weft_dlerror(NULL);
            failf("weft_load failed: %s", err ? err : "(no error)");
            return 1;
        }
        h = weft_dlopen(w, g_lib, RTLD_NOW);
        if (h == NULL) {
            err = weft_dlerror(w);
            failf("weft_dlopen(%s) failed: %s", g_lib,
                  err ? err : "(no error)");
            (void)weft_unload(w);
            return 1;
        }
    }
    getver = (get_version_fn)weft_dlsym_with_signature(
        w, h, "browser_engine_get_version", "pFv");
    getparam = (get_param_fn)weft_dlsym_with_signature(
        w, h, "browser_engine_get_param_by_id", "pFip");
    freefn = (engine_free_fn)weft_dlsym_with_signature(
        w, h, "browser_engine_free", "IFp");
    if (getver == NULL || getparam == NULL || freefn == NULL) {
        err = weft_dlerror(w);
        failf("resolve real engine symbols failed: %s",
              err ? err : "(no error)");
        goto out_fail;
    }
    ver = getver();
    if (ver == NULL || strcmp(ver, EXPECTED_VERSION) != 0) {
        failf("unexpected browser_engine_get_version: %s",
              ver ? ver : "(null)");
        goto out_fail;
    }

    /* Warm up (validates correctness and excludes one-off allocations). */
    for (i = 0; i < 10; i++) {
        int32_t status = -1;
        char *p = getparam(0, &status);
        if (p == NULL || p[0] == '\0' || freefn(p) != 0) {
            failf("warmup get_param_by_id/free failed at iter %d", i);
            goto out_fail;
        }
    }

    for (i = 0; i < g_trials; i++) {
        long long k;
        uint64_t t0 = now_ns();
        for (k = 0; k < g_calls; k++) {
            int32_t status = -1;
            char *p = getparam(0, &status);
            if (p == NULL || p[0] == '\0') {
                failf("get_param_by_id returned NULL/empty at trial %d iter %lld",
                      i, k);
                goto out_fail;
            }
            if (freefn(p) != 0) {
                failf("browser_engine_free returned non-zero at trial %d "
                      "iter %lld",
                      i, k);
                goto out_fail;
            }
        }
        samples[i] = (double)(now_ns() - t0) / (double)g_calls;
    }
    st = compute_stats(samples, g_trials);
    if (!(st.median > 0.0) || st.median > 1e9) {
        failf("implausible real call latency %.3f ns", st.median);
        goto out_fail;
    }
    printf("[BENCH] real mode=dyn%d case=real.call.get_param_free trials=%d "
           "iters=%lld median_ns=%.2f mean_ns=%.2f min_ns=%.2f max_ns=%.2f\n",
           g_dynarec, g_trials, g_calls, st.median, st.mean, st.min, st.max);
    fflush(stdout);

    /* RSS over 1000 get_param_by_id + free pairs after warmup. */
    rss_before = read_rss_kb();
    for (i = 0; i < 1000; i++) {
        int32_t status = -1;
        char *p = getparam(0, &status);
        if (p == NULL || p[0] == '\0' || freefn(p) != 0) {
            rss_loop_bad = 1;
            break;
        }
    }
    rss_after = read_rss_kb();
    rss_growth = (rss_before > 0 && rss_after > 0)
                     ? (rss_after - rss_before)
                     : -1;
    printf("[BENCH] real mode=dyn%d case=real.rss iters=1000 "
           "rss_before_kb=%ld rss_after_kb=%ld growth_kb=%ld\n",
           g_dynarec, rss_before, rss_after, rss_growth);
    fflush(stdout);
    if (rss_loop_bad) {
        failf("get_param_by_id/free failed during RSS loop");
        goto out_fail;
    }
    if (rss_before <= 0 || rss_after <= 0 || rss_growth > 65536) {
        failf("RSS grew too much on real engine: %ld KiB (threshold 65536)",
              rss_growth);
        goto out_fail;
    }

    {
        int fd_before = count_open_fds();
        int children = cleanup_direct_children();
        int fd_after;
        (void)weft_dlclose(w, h);
        h = NULL;
        (void)weft_unload(w);
        w = NULL;
        fd_after = count_open_fds();
        printf("[BENCH] real mode=dyn%d case=real.lifecycle "
               "fd_before=%d fd_after=%d cleaned_children=%d\n",
               g_dynarec, fd_before, fd_after, children);
        fflush(stdout);
        if (fd_before >= 0 && fd_after != fd_before) {
            failf("fd count changed across engine open/close: before=%d "
                  "after=%d",
                  fd_before, fd_after);
            return 1;
        }
    }

    printf("[PASS] perf.real.dyn%d.call+rss\n", g_dynarec);
    printf("bench_real dyn%d summary: 1/1 case passed\n", g_dynarec);
    fflush(stdout);
    return 0;

out_fail:
    if (w != NULL && h != NULL) {
        (void)weft_dlclose(w, h);
    }
    if (w != NULL) {
        (void)weft_unload(w);
    }
    (void)cleanup_direct_children();
    fflush(stdout);
    return 1;
}
