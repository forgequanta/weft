/*
 * Real libbrowserengine-x86_64.so smoke runner for task 7.2.
 *
 * Loads the closed-source x86_64 engine through libweft.so public APIs only
 * (weft_load/weft_dlopen/weft_dlsym_with_signature/...).  Each case runs in a
 * forked child so a crash in one real-library interaction is reported as a
 * clean [FAIL] with the offending signal.
 */
#define _GNU_SOURCE 1

#include <dlfcn.h>
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "weft.h"

#define REAL_LIB "/opt/baidunetdisk/libbrowserengine-x86_64.so"
#define REAL_PATHS                                                             \
    "/opt/baidunetdisk:/opt/baidunetdisk/x86_64:"                              \
    "/usr/gnemul/lat-x86_64/usr/lib/x86_64-linux-gnu:"                         \
    "/usr/gnemul/lat-x86_64/usr/lib:"                                          \
    "/usr/gnemul/lat-x86_64/lib/x86_64-linux-gnu:"                             \
    "/usr/gnemul/lat-x86_64/lib"
#define EXPECTED_VERSION "1.3.7.42"

typedef const char *(*get_version_fn)(void);
typedef char *(*get_param_fn)(int32_t, int32_t *);
typedef uint32_t (*engine_free_fn)(const char *);
typedef uint32_t (*global_init_fn)(void *, void *, const char *);

static const char *g_case = "real";
static int g_dynarec = 0;
static volatile sig_atomic_t g_log_cb_calls = 0;
static volatile sig_atomic_t g_event_cb_calls = 0;
static volatile sig_atomic_t g_log_cb_bad = 0;
static int g_event_first_type = -1;
static char g_event_first_payload[512];

#define CHECK(cond, ...)                                                       \
    do {                                                                       \
        if (!(cond)) {                                                         \
            printf("[FAIL] %s: ", g_case);                                     \
            printf(__VA_ARGS__);                                               \
            printf("\n");                                                      \
            fflush(stdout);                                                    \
            return 1;                                                          \
        }                                                                      \
    } while (0)

static void host_log_cb(uint32_t level, const char *msg)
{
    (void)level;
    if (!msg) {
        g_log_cb_bad = 1;
        return;
    }
    g_log_cb_calls++;
    fprintf(stderr, "[be-log:%u] %s\n", level, msg);
}

static void host_event_cb(int32_t type, const char *payload, int32_t code)
{
    (void)code;
    if (g_event_cb_calls == 0) {
        g_event_first_type = (int)type;
        snprintf(g_event_first_payload, sizeof(g_event_first_payload), "%s",
                 payload ? payload : "(null)");
    }
    g_event_cb_calls++;
}

static void sleep_ms(int ms)
{
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
    }
}

static long read_rss_kb(void)
{
    FILE *f = fopen("/proc/self/statm", "r");
    long size = 0, resident = 0;
    long page_kb = sysconf(_SC_PAGESIZE) / 1024;
    if (!f)
        return -1;
    if (fscanf(f, "%ld %ld", &size, &resident) != 2)
        resident = -1;
    fclose(f);
    if (resident < 0)
        return -1;
    return resident * page_kb;
}

typedef struct real_session {
    weft_ctx *w;
    void *h;
} real_session;

static int open_engine(real_session *s)
{
    weft_config cfg;
    const char *err;

    memset(s, 0, sizeof(*s));
    memset(&cfg, 0, sizeof(cfg));
    cfg.struct_size = sizeof(cfg);
    cfg.abi_version = WEFT_ABI_VERSION;
    cfg.library_paths = REAL_PATHS;
    cfg.dynarec = g_dynarec;
    cfg.trace = 0;
    cfg.exit_policy = WEFT_EXIT_LINUX;
    cfg.host_dispatch_signal = 0;
    cfg.guest_stack_size = 0;

    s->w = weft_load(&cfg);
    if (!s->w) {
        err = weft_dlerror(NULL);
        printf("[FAIL] %s: weft_load failed: %s\n", g_case,
               err ? err : "(no error)");
        fflush(stdout);
        return 1;
    }
    s->h = weft_dlopen(s->w, REAL_LIB, RTLD_NOW);
    if (!s->h) {
        err = weft_dlerror(s->w);
        printf("[FAIL] %s: weft_dlopen(%s) failed: %s\n", g_case, REAL_LIB,
               err ? err : "(no error)");
        fflush(stdout);
        (void)weft_unload(s->w);
        s->w = NULL;
        return 1;
    }
    return 0;
}

static void close_engine(real_session *s)
{
    if (!s)
        return;
    if (s->w && s->h)
        (void)weft_dlclose(s->w, s->h);
    if (s->w)
        (void)weft_unload(s->w);
    s->h = NULL;
    s->w = NULL;
}

static int case_version(void)
{
    real_session s;
    get_version_fn getver;
    get_param_fn getparam;
    const char *ver;
    const char *err;
    char *param;
    int32_t status = -1;

    if (open_engine(&s))
        return 1;

    getver = (get_version_fn)weft_dlsym_with_signature(
        s.w, s.h, "browser_engine_get_version", "pFv");
    if (!getver) {
        err = weft_dlerror(s.w);
        printf("[FAIL] %s: resolve get_version failed: %s\n", g_case,
               err ? err : "(no error)");
        fflush(stdout);
        close_engine(&s);
        return 1;
    }
    ver = getver();
    CHECK(ver != NULL && strcmp(ver, EXPECTED_VERSION) == 0,
          "browser_engine_get_version expected %s got %s", EXPECTED_VERSION,
          ver ? ver : "(null)");

    getparam = (get_param_fn)weft_dlsym_with_signature(
        s.w, s.h, "browser_engine_get_param_by_id", "pFip");
    if (!getparam) {
        err = weft_dlerror(s.w);
        printf("[FAIL] %s: resolve get_param_by_id failed: %s\n", g_case,
               err ? err : "(no error)");
        fflush(stdout);
        close_engine(&s);
        return 1;
    }
    param = getparam(0, &status);
    CHECK(param != NULL && param[0] != '\0',
          "get_param_by_id(0) returned NULL/empty (status=%d)", status);
    printf("[INFO] %s.version=%s status=%d param0=%s\n", g_case, ver, status,
           param[0] ? param : "");
    fflush(stdout);
    {
        engine_free_fn freefn = (engine_free_fn)weft_dlsym_with_signature(
            s.w, s.h, "browser_engine_free", "IFp");
        const char *ferr = freefn ? NULL : weft_dlerror(s.w);
        CHECK(freefn != NULL, "resolve browser_engine_free failed: %s",
              ferr ? ferr : "(no error)");
        (void)freefn(param);
    }
    close_engine(&s);
    printf("[PASS] %s\n", g_case);
    fflush(stdout);
    return 0;
}

static int case_free_loop(void)
{
    real_session s;
    get_param_fn getparam;
    engine_free_fn freefn;
    const char *err;
    int32_t status = -1;
    long rss_before;
    long rss_after;
    long growth;
    int i;

    if (open_engine(&s))
        return 1;

    getparam = (get_param_fn)weft_dlsym_with_signature(
        s.w, s.h, "browser_engine_get_param_by_id", "pFip");
    freefn = (engine_free_fn)weft_dlsym_with_signature(
        s.w, s.h, "browser_engine_free", "IFp");
    if (!getparam || !freefn) {
        err = weft_dlerror(s.w);
        printf("[FAIL] %s: resolve get_param_by_id/free failed: %s\n", g_case,
               err ? err : "(no error)");
        fflush(stdout);
        close_engine(&s);
        return 1;
    }

    /* Warm up one call so one-off allocations are excluded from RSS delta. */
    {
        char *warm = getparam(0, &status);
        CHECK(warm != NULL, "warmup get_param_by_id(0) returned NULL");
        CHECK(freefn(warm) == 0, "warmup browser_engine_free returned non-zero");
    }

    rss_before = read_rss_kb();
    for (i = 0; i < 1000; i++) {
        char *p;
        uint32_t rc;
        status = -1;
        p = getparam(0, &status);
        if (!p) {
            printf("[FAIL] %s: get_param_by_id(0) returned NULL at iter %d\n",
                   g_case, i);
            fflush(stdout);
            close_engine(&s);
            return 1;
        }
        if (p[0] == '\0') {
            printf("[FAIL] %s: empty string at iter %d\n", g_case, i);
            fflush(stdout);
            close_engine(&s);
            return 1;
        }
        rc = freefn(p);
        if (rc != 0) {
            printf("[FAIL] %s: browser_engine_free returned %u at iter %d\n",
                   g_case, rc, i);
            fflush(stdout);
            close_engine(&s);
            return 1;
        }
    }
    rss_after = read_rss_kb();
    growth = (rss_before > 0 && rss_after > 0) ? (rss_after - rss_before) : -1;
    printf("[INFO] %s.free_loop iterations=1000 rss_before_kb=%ld "
           "rss_after_kb=%ld rss_growth_kb=%ld\n",
           g_case, rss_before, rss_after, growth);
    fflush(stdout);
    CHECK(growth >= 0 && growth < 64 * 1024,
          "RSS grew by %ld KiB over 1000 get_param/free iterations",
          growth);

    close_engine(&s);
    printf("[PASS] %s\n", g_case);
    fflush(stdout);
    return 0;
}

/* Reap/kill only direct children of this test process.  The real engine may
 * fork+execve the x86 netdisk_service helper; embedded Weft has no x86-exe
 * re-exec CLI, so the helper is expected to fail fast with our diagnostic, but
 * we still make sure the test never leaves a child behind. */
static int cleanup_direct_children(void)
{
    char path[128];
    char buf[4096];
    FILE *f;
    int found = 0;

    snprintf(path, sizeof(path), "/proc/%d/task/%d/children", (int)getpid(),
             (int)getpid());
    f = fopen(path, "r");
    if (!f)
        return 0;
    buf[0] = '\0';
    if (!fgets(buf, sizeof(buf), f)) {
        fclose(f);
        return 0;
    }
    fclose(f);
    {
        char *tok = strtok(buf, " \n\t");
        while (tok) {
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
            if (r <= 0)
                break;
            sleep_ms(10);
        }
    }
    return found;
}

static int case_global_init_callback(void)
{
    real_session s;
    global_init_fn ginit;
    uint32_t (*guninit)(void *);
    const char *err;
    char log_name[96];
    char ev_name[96];
    uint32_t rc;
    uint32_t urc;
    int waited;
    int leftover;

    if (open_engine(&s))
        return 1;

    snprintf(log_name, sizeof(log_name), "weft_real_log_cb_%llx",
             (unsigned long long)(uintptr_t)&host_log_cb);
    snprintf(ev_name, sizeof(ev_name), "weft_real_event_cb_%llx",
             (unsigned long long)(uintptr_t)&host_event_cb);

    if (weft_register_hostfunc(s.w, (const void *)&host_log_cb, log_name,
                               "vFIp") != WEFT_OK) {
        err = weft_dlerror(s.w);
        printf("[FAIL] %s: register log callback failed: %s\n", g_case,
               err ? err : "(no error)");
        fflush(stdout);
        close_engine(&s);
        return 1;
    }
    if (weft_register_hostfunc(s.w, (const void *)&host_event_cb, ev_name,
                               "vFipi") != WEFT_OK) {
        err = weft_dlerror(s.w);
        printf("[FAIL] %s: register event callback failed: %s\n", g_case,
               err ? err : "(no error)");
        fflush(stdout);
        close_engine(&s);
        return 1;
    }

    ginit = (global_init_fn)weft_dlsym_with_signature(
        s.w, s.h, "browser_engine_global_init", "IFppp");
    guninit = (uint32_t (*)(void *))weft_dlsym_with_signature(
        s.w, s.h, "browser_engine_global_uninit", "IFp");
    if (!ginit || !guninit) {
        err = weft_dlerror(s.w);
        printf("[FAIL] %s: resolve global_init/global_uninit failed: %s\n",
               g_case, err ? err : "(no error)");
        fflush(stdout);
        close_engine(&s);
        return 1;
    }

    rc = ginit((void *)&host_log_cb, (void *)&host_event_cb,
               "baidunetdisk|--no-sandbox|--type=renderer|--lang=zh-CN");
    CHECK(rc == 0, "browser_engine_global_init returned %u", rc);

    /* The log callback only fires on the optional stat-log branch and the
     * common event callback only on specific business events.  global_uninit()
     * deterministically emits a real common event (observed type 58,
     * {"status":"0","text":"百度网盘"}) through the callback object stored by
     * global_init(), which exercises the host<->guest callback bridge. */
    sleep_ms(100);
    urc = guninit(NULL);
    CHECK(urc == 0, "browser_engine_global_uninit returned %u", urc);

    for (waited = 0; waited < 100; waited++) {
        if (g_event_cb_calls > 0)
            break;
        sleep_ms(50);
    }
    printf("[INFO] %s.global_init rc=%u global_uninit=%u log_cb_calls=%d "
           "event_cb_calls=%d event_type=%d event_payload=%s bad_log_cb=%d "
           "waited_ms=%d\n",
           g_case, rc, urc, (int)g_log_cb_calls, (int)g_event_cb_calls,
           g_event_first_type,
           g_event_cb_calls > 0 ? g_event_first_payload : "(none)",
           (int)g_log_cb_bad, waited * 50);
    fflush(stdout);
    CHECK(g_event_cb_calls > 0,
          "global_uninit returned 0 but registered common-event callback was "
          "not invoked within 5s");
    CHECK(g_event_first_type == 58,
          "expected common event type 58 from global_uninit, got %d",
          g_event_first_type);
    CHECK(g_event_first_payload[0] != '\0',
          "common event callback received empty payload");
    CHECK(g_log_cb_bad == 0, "log callback received NULL message");

    leftover = cleanup_direct_children();
    if (leftover > 0)
        printf("[INFO] %s: cleaned up %d helper child process(es)\n", g_case,
               leftover);
    printf("[PASS] %s\n", g_case);
    fflush(stdout);
    fflush(stderr);
    _exit(0);
}

typedef int (*case_fn)(void);

static int run_case(const char *name, case_fn fn, int no_fork)
{
    g_case = name;
    if (no_fork) {
        int rc = fn();
        return rc == 0 ? 0 : 1;
    }
    fflush(stdout);
    fflush(stderr);
    {
        pid_t pid = fork();
        int st = 0;
        if (pid < 0) {
            printf("[FAIL] %s: fork failed: %s\n", name, strerror(errno));
            fflush(stdout);
            return 1;
        }
        if (pid == 0) {
            int rc = fn();
            fflush(stdout);
            fflush(stderr);
            _exit(rc == 0 ? 0 : 1);
        }
        while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {
        }
        if (WIFEXITED(st) && WEXITSTATUS(st) == 0)
            return 0;
        if (WIFSIGNALED(st)) {
            printf("[FAIL] %s: child killed by signal %d (%s)\n", name,
                   WTERMSIG(st), strsignal(WTERMSIG(st)));
        } else if (WIFEXITED(st)) {
            printf("[FAIL] %s: child exited with code %d\n", name,
                   WEXITSTATUS(st));
        } else {
            printf("[FAIL] %s: child ended abnormally (status=0x%x)\n", name,
                   st);
        }
        fflush(stdout);
        return 1;
    }
}

int main(int argc, char **argv)
{
    int no_fork = 0;
    const char *which = "all";
    int i;

    /* box64's execve wrapper re-execs my_context->box64path for x86_64 ELF
     * children.  Weft's embedded engine has no x86 executable CLI entry, so
     * the engine's fork+execve of /opt/baidunetdisk/netdisk_service lands here
     * with that path as argv[1].  Fail fast and clearly; the smoke test does
     * not depend on the background service. */
    if (argc > 1 && strcmp(argv[1], "/opt/baidunetdisk/netdisk_service") == 0) {
        fprintf(stderr,
                "[INFO] real: guest execve of x86 netdisk_service is unsupported "
                "by embedded Weft (no x86-exe CLI re-exec); helper exiting\n");
        return 126;
    }

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--no-fork") == 0) {
            no_fork = 1;
        } else if (strcmp(argv[i], "--dynarec") == 0 && i + 1 < argc) {
            g_dynarec = atoi(argv[++i]);
        } else if (strncmp(argv[i], "--dynarec=", 10) == 0) {
            g_dynarec = atoi(argv[i] + 10);
        } else if (strcmp(argv[i], "--case") == 0 && i + 1 < argc) {
            which = argv[++i];
        } else if (strcmp(argv[i], "--help") == 0) {
            printf("usage: %s [--dynarec 0|1] [--no-fork] "
                   "[--case all|version|free_loop|global_init_callback]\n",
                   argv[0]);
            return 0;
        } else {
            fprintf(stderr, "unknown argument: %s\n", argv[i]);
            return 2;
        }
    }
    if (g_dynarec != 0 && g_dynarec != 1) {
        fprintf(stderr, "invalid --dynarec %d (expected 0 or 1)\n", g_dynarec);
        return 2;
    }

    {
        char name[128];
        int fails = 0;

#define RUN_ONE(tag, fn)                                                       \
        do {                                                                   \
            snprintf(name, sizeof(name), "real.%s.dyn%d", (tag), g_dynarec);   \
            fails += run_case(name, (fn), no_fork);                            \
        } while (0)

        if (strcmp(which, "all") == 0 || strcmp(which, "version") == 0)
            RUN_ONE("version", case_version);
        if (strcmp(which, "all") == 0 || strcmp(which, "free_loop") == 0)
            RUN_ONE("free_loop", case_free_loop);
        if (strcmp(which, "all") == 0 || strcmp(which, "global_init_callback") == 0)
            RUN_ONE("global_init_callback", case_global_init_callback);
        if (strcmp(which, "all") != 0 && strcmp(which, "version") != 0 &&
            strcmp(which, "free_loop") != 0 &&
            strcmp(which, "global_init_callback") != 0) {
            fprintf(stderr, "unknown case: %s\n", which);
            return 2;
        }
        return fails == 0 ? 0 : 1;
    }
}
