/* Unit + real-engine integration tests for signal coexistence and forwarding
 * (task 6.3b, TDD).
 *
 * Covers:
 *   - public weft_handle_signal invalid argument handling;
 *   - preserving host SIGUSR1/SIGTERM across load/unload;
 *   - saving/restoring host SIGSEGV handler with conditional restore;
 *   - default engine mode chaining uncaught guest crashes and host faults to
 *     the saved host handler;
 *   - host_dispatch_signal=1 keeping the host handler and forwarding guest
 *     faults through weft_handle_signal();
 *   - crash diagnostics containing guest PC, ELF path/name and symbol/offset
 *     even when trace=0.
 *
 * Integration tests dlopen build/libweft.so and use a zig-compiled x86_64
 * guest fixture in forked child processes.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#include "weft.h"

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond)                                                        \
    do {                                                                   \
        if (cond) {                                                        \
            g_pass++;                                                      \
        } else {                                                           \
            g_fail++;                                                      \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__,        \
                    #cond);                                                \
        }                                                                  \
    } while (0)

#define CHILD_REQUIRE(cond, msg)                                           \
    do {                                                                   \
        if (!(cond)) {                                                     \
            fprintf(stderr, "child FAIL %s:%d: %s (%s)\n", __FILE__,       \
                    __LINE__, msg, strerror(errno));                       \
            _exit(1);                                                      \
        }                                                                  \
    } while (0)

typedef struct weft_api {
    void *lib;
    weft_ctx *(*load)(const weft_config *);
    int (*unload)(weft_ctx *);
    void *(*dlopen_fn)(weft_ctx *, const char *, int);
    int (*dlclose_fn)(weft_ctx *, void *);
    void *(*dlsym_fn)(weft_ctx *, void *, const char *);
    void *(*dlsym_sig_fn)(weft_ctx *, void *, const char *, const char *);
    int (*handle_signal_fn)(weft_ctx *, int, siginfo_t *, ucontext_t *);
    const char *(*dlerror_fn)(weft_ctx *);
} weft_api;

static weft_api g_api;

static void *find_lib(const char *name)
{
    const char *cands[5];
    char b1[512], b2[512];
    size_t i;

    snprintf(b1, sizeof(b1), "./%s", name);
    snprintf(b2, sizeof(b2), "build/%s", name);
    cands[0] = b1;
    cands[1] = b2;
    cands[2] = name;
    cands[3] = NULL;
    cands[4] = NULL;
    for (i = 0; cands[i]; i++) {
        void *h = dlopen(cands[i], RTLD_NOW | RTLD_LOCAL);
        if (h)
            return h;
    }
    return NULL;
}

static int load_api(void)
{
    memset(&g_api, 0, sizeof(g_api));
    g_api.lib = find_lib("libweft.so");
    if (!g_api.lib)
        return 0;
    g_api.load = (weft_ctx *(*)(const weft_config *))dlsym(g_api.lib, "weft_load");
    g_api.unload = (int (*)(weft_ctx *))dlsym(g_api.lib, "weft_unload");
    g_api.dlopen_fn = (void *(*)(weft_ctx *, const char *, int))dlsym(g_api.lib, "weft_dlopen");
    g_api.dlclose_fn = (int (*)(weft_ctx *, void *))dlsym(g_api.lib, "weft_dlclose");
    g_api.dlsym_fn = (void *(*)(weft_ctx *, void *, const char *))dlsym(g_api.lib, "weft_dlsym");
    g_api.dlsym_sig_fn = (void *(*)(weft_ctx *, void *, const char *, const char *))dlsym(g_api.lib, "weft_dlsym_with_signature");
    g_api.handle_signal_fn = (int (*)(weft_ctx *, int, siginfo_t *, ucontext_t *))dlsym(g_api.lib, "weft_handle_signal");
    g_api.dlerror_fn = (const char *(*)(weft_ctx *))dlsym(g_api.lib, "weft_dlerror");
    return g_api.load && g_api.unload && g_api.dlopen_fn && g_api.dlclose_fn &&
           g_api.dlsym_fn && g_api.dlsym_sig_fn && g_api.handle_signal_fn &&
           g_api.dlerror_fn;
}

static void default_cfg(weft_config *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->dynarec = -1;
    cfg->trace = 0;
    cfg->exit_policy = WEFT_EXIT_LINUX;
}

static int install_siginfo_handler(int sig, void (*fn)(int, siginfo_t *, void *))
{
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = fn;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    return sigaction(sig, &sa, NULL);
}

static int install_basic_handler(int sig, void (*fn)(int))
{
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = fn;
    sa.sa_flags = 0;
    sigemptyset(&sa.sa_mask);
    return sigaction(sig, &sa, NULL);
}

static volatile sig_atomic_t g_usr1;
static volatile sig_atomic_t g_term;
static volatile sig_atomic_t g_segv_exit = 42;
static weft_ctx *g_dispatch_ctx;

static void usr1_handler(int sig) { (void)sig; g_usr1++; }
static void term_handler(int sig) { (void)sig; g_term++; }
static void segv_exit_handler(int sig, siginfo_t *info, void *uc)
{
    (void)sig; (void)info; (void)uc;
    _exit((int)g_segv_exit);
}
static void segv_dispatch_handler(int sig, siginfo_t *info, void *vctx)
{
    int rc = g_api.handle_signal_fn(g_dispatch_ctx, sig, info, (ucontext_t *)vctx);
    if (rc == WEFT_SIGNAL_HANDLED)
        _exit(46);
    if (rc == WEFT_SIGNAL_UNHANDLED)
        _exit(45);
    _exit(44);
}
static void segv_replace_handler(int sig, siginfo_t *info, void *uc)
{
    (void)sig; (void)info; (void)uc;
    _exit(55);
}
static void segv_host_fault_handler(int sig, siginfo_t *info, void *uc)
{
    (void)sig; (void)info; (void)uc;
    _exit(48);
}

/* ------------------------------------------------------------------ */
/* Child cases.                                                       */
/* ------------------------------------------------------------------ */

struct case_args {
    const char *guest;
    const char *log_path;
    const char *raw_path;
};

static int child_preserve_and_restore(void *arg)
{
    struct case_args *a = (struct case_args *)arg;
    weft_config cfg;
    weft_ctx *w;
    struct sigaction cur;

    (void)a;
    g_usr1 = 0;
    g_term = 0;
    CHILD_REQUIRE(install_basic_handler(SIGUSR1, usr1_handler) == 0, "sigusr1");
    CHILD_REQUIRE(install_basic_handler(SIGTERM, term_handler) == 0, "sigterm");
    CHILD_REQUIRE(install_siginfo_handler(SIGSEGV, segv_exit_handler) == 0, "sigsegv");

    default_cfg(&cfg);
    w = g_api.load(&cfg);
    CHILD_REQUIRE(w != NULL, "load default");
    raise(SIGUSR1);
    raise(SIGTERM);
    CHILD_REQUIRE(g_usr1 == 1 && g_term == 1, "usr/term during load");
    CHILD_REQUIRE(sigaction(SIGSEGV, NULL, &cur) == 0, "query segv");
    CHILD_REQUIRE(!((cur.sa_flags & SA_SIGINFO) && cur.sa_sigaction == segv_exit_handler),
                  "engine should install sync handler in default mode");
    CHILD_REQUIRE(g_api.unload(w) == WEFT_OK, "unload");
    CHILD_REQUIRE(sigaction(SIGSEGV, NULL, &cur) == 0 &&
                      (cur.sa_flags & SA_SIGINFO) != 0 &&
                      cur.sa_sigaction == segv_exit_handler,
                  "host SIGSEGV handler restored after unload");
    CHILD_REQUIRE(sigaction(SIGUSR1, NULL, &cur) == 0 && cur.sa_handler == usr1_handler,
                  "sigusr1 preserved");
    CHILD_REQUIRE(sigaction(SIGTERM, NULL, &cur) == 0 && cur.sa_handler == term_handler,
                  "sigterm preserved");
    raise(SIGUSR1);
    raise(SIGTERM);
    CHILD_REQUIRE(g_usr1 == 2 && g_term == 2, "usr/term after unload");
    return 0;
}

static int child_conditional_restore(void *arg)
{
    struct case_args *a = (struct case_args *)arg;
    weft_config cfg;
    weft_ctx *w;
    struct sigaction cur;

    (void)a;
    CHILD_REQUIRE(install_siginfo_handler(SIGSEGV, segv_exit_handler) == 0, "install segv");
    default_cfg(&cfg);
    w = g_api.load(&cfg);
    CHILD_REQUIRE(w != NULL, "load default");
    CHILD_REQUIRE(install_siginfo_handler(SIGSEGV, segv_replace_handler) == 0, "replace segv");
    CHILD_REQUIRE(g_api.unload(w) == WEFT_OK, "unload");
    CHILD_REQUIRE(sigaction(SIGSEGV, NULL, &cur) == 0 &&
                      (cur.sa_flags & SA_SIGINFO) != 0 &&
                      cur.sa_sigaction == segv_replace_handler,
                  "cleanup must not overwrite a handler replaced by the host");
    return 0;
}

static int child_restore_after_guest_sync_handler(void *arg)
{
    struct case_args *a = (struct case_args *)arg;
    weft_config cfg;
    weft_ctx *w;
    void *h, *stub;
    int (*fn)(void);
    struct sigaction cur;
    int ret;

    CHILD_REQUIRE(install_siginfo_handler(SIGSEGV, segv_exit_handler) == 0, "install segv");
    default_cfg(&cfg);
    w = g_api.load(&cfg);
    CHILD_REQUIRE(w != NULL, "load default");
    h = g_api.dlopen_fn(w, a->guest, RTLD_NOW);
    CHILD_REQUIRE(h != NULL, "dlopen guest");
    stub = g_api.dlsym_sig_fn(w, h, "guest_install_segv_handler", "iFv");
    CHILD_REQUIRE(stub != NULL, "dlsym guest_install_segv_handler");
    memcpy(&fn, &stub, sizeof(fn));
    ret = fn();
    CHILD_REQUIRE(ret == 0, "guest sigaction(SIGSEGV) failed");
    CHILD_REQUIRE(g_api.unload(w) == WEFT_OK, "unload");
    CHILD_REQUIRE(sigaction(SIGSEGV, NULL, &cur) == 0 &&
                      (cur.sa_flags & SA_SIGINFO) != 0 &&
                      cur.sa_sigaction == segv_exit_handler,
                  "host handler restored after guest sync handler and unload");
    return 0;
}

static int child_host_dispatch_mode(void *arg)
{
    struct case_args *a = (struct case_args *)arg;
    weft_config cfg;
    weft_ctx *w;
    struct sigaction cur;
    siginfo_t si;
    ucontext_t uc;
    int rc;

    g_dispatch_ctx = NULL;
    CHILD_REQUIRE(install_siginfo_handler(SIGSEGV, segv_dispatch_handler) == 0, "install dispatch");
    default_cfg(&cfg);
    cfg.host_dispatch_signal = 1;
    cfg.log_path = a->log_path;
    w = g_api.load(&cfg);
    CHILD_REQUIRE(w != NULL, "load host dispatch");
    g_dispatch_ctx = w;
    CHILD_REQUIRE(sigaction(SIGSEGV, NULL, &cur) == 0 &&
                      (cur.sa_flags & SA_SIGINFO) != 0 &&
                      cur.sa_sigaction == segv_dispatch_handler,
                  "host_dispatch must not replace host handler");
    memset(&si, 0, sizeof(si));
    si.si_signo = SIGSEGV;
    si.si_code = SEGV_MAPERR;
    si.si_addr = (void *)(uintptr_t)0x10;
    memset(&uc, 0, sizeof(uc));
    CHILD_REQUIRE(getcontext(&uc) == 0, "getcontext");
    rc = g_api.handle_signal_fn(w, SIGSEGV, &si, &uc);
    CHILD_REQUIRE(rc == WEFT_SIGNAL_UNHANDLED, "host-context forward returns UNHANDLED");

    /* Forward a real guest crash from the host handler: expected exit 45. */
    {
        void *h = g_api.dlopen_fn(w, a->guest, RTLD_NOW);
        void *stub;
        void (*fn)(void);
        CHILD_REQUIRE(h != NULL, "dlopen guest");
        stub = g_api.dlsym_sig_fn(w, h, "guest_crash_invalid_access", "vFv");
        CHILD_REQUIRE(stub != NULL, "dlsym guest crash");
        memcpy(&fn, &stub, sizeof(fn));
        fn();
    }
    return 0;
}

static int child_host_chain_guest_crash(void *arg)
{
    struct case_args *a = (struct case_args *)arg;
    weft_config cfg;
    weft_ctx *w;
    void *h, *stub;
    void (*fn)(void);

    g_segv_exit = 42;
    CHILD_REQUIRE(install_siginfo_handler(SIGSEGV, segv_exit_handler) == 0, "install segv");
    default_cfg(&cfg);
    cfg.log_path = a->log_path;
    w = g_api.load(&cfg);
    CHILD_REQUIRE(w != NULL, "load default");
    h = g_api.dlopen_fn(w, a->guest, RTLD_NOW);
    CHILD_REQUIRE(h != NULL, "dlopen guest");
    stub = g_api.dlsym_sig_fn(w, h, "guest_crash_invalid_access", "vFv");
    CHILD_REQUIRE(stub != NULL, "dlsym crash");
    memcpy(&fn, &stub, sizeof(fn));
    fn();
    return 0;
}

static int child_host_chain_host_fault(void *arg)
{
    struct case_args *a = (struct case_args *)arg;
    weft_config cfg;
    weft_ctx *w;
    volatile int *bad;

    (void)a;
    CHILD_REQUIRE(install_siginfo_handler(SIGSEGV, segv_host_fault_handler) == 0, "install segv");
    default_cfg(&cfg);
    w = g_api.load(&cfg);
    CHILD_REQUIRE(w != NULL, "load default");
    bad = (volatile int *)(uintptr_t)0x1000;
    *bad = 1;
    return 0;
}

static void write_raw_address(const char *path, const void *addr)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    char buf[64];
    int n;
    if (fd < 0)
        return;
    n = snprintf(buf, sizeof(buf), "%llx\n", (unsigned long long)(uintptr_t)addr);
    if (n > 0) {
        ssize_t ignored = write(fd, buf, (size_t)n);
        (void)ignored;
    }
    close(fd);
}

static int child_crash_diagnostics(void *arg)
{
    struct case_args *a = (struct case_args *)arg;
    weft_config cfg;
    weft_ctx *w;
    void *h, *stub, *raw;
    void (*fn)(void);

    default_cfg(&cfg);
    cfg.trace = 0;
    cfg.log_path = a->log_path;
    w = g_api.load(&cfg);
    CHILD_REQUIRE(w != NULL, "load default");
    h = g_api.dlopen_fn(w, a->guest, RTLD_NOW);
    CHILD_REQUIRE(h != NULL, "dlopen guest");
    raw = g_api.dlsym_fn(w, h, "guest_crash_invalid_access");
    CHILD_REQUIRE(raw != NULL, "dlsym raw");
    write_raw_address(a->raw_path, raw);
    stub = g_api.dlsym_sig_fn(w, h, "guest_crash_invalid_access", "vFv");
    CHILD_REQUIRE(stub != NULL, "dlsym stub");
    memcpy(&fn, &stub, sizeof(fn));
    fn();
    return 0;
}

/* ------------------------------------------------------------------ */
/* Parent helpers.                                                    */
/* ------------------------------------------------------------------ */

static int wait_limited(pid_t pid, int *status)
{
    struct timespec start, now;
    struct timespec pause_ts = {0, 10 * 1000 * 1000};
    clock_gettime(CLOCK_MONOTONIC, &start);
    for (;;) {
        pid_t r = waitpid(pid, status, WNOHANG);
        if (r == pid)
            return 0;
        if (r < 0)
            return -1;
        clock_gettime(CLOCK_MONOTONIC, &now);
        if ((now.tv_sec - start.tv_sec) >= 15) {
            kill(pid, SIGKILL);
            waitpid(pid, status, 0);
            return 1;
        }
        nanosleep(&pause_ts, NULL);
    }
}

static int run_child_expect_result(int (*fn)(void *), void *arg,
                                   int expect_kind, int expect_code)
{
    pid_t pid;
    int status = 0;
    int rc;

    fflush(stdout);
    pid = fork();
    CHILD_REQUIRE(pid >= 0, "fork");
    if (pid == 0) {
        int r = fn(arg);
        _exit(r == 0 ? 0 : 1);
    }
    rc = wait_limited(pid, &status);
    if (rc != 0)
        return -1;
    if (expect_kind == 0) /* normal exit 0 */
        return WIFEXITED(status) && WEXITSTATUS(status) == 0 ? 1 : 0;
    if (expect_kind == 1) /* expect exit code */
        return WIFEXITED(status) && WEXITSTATUS(status) == expect_code ? 1 : 0;
    /* expected signal */
    return WIFSIGNALED(status) && WTERMSIG(status) == expect_code ? 1 : 0;
}

static char *read_file(const char *path, size_t *out_len)
{
    FILE *f = fopen(path, "rb");
    char *buf;
    long sz;
    size_t n;
    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    sz = ftell(f);
    if (sz < 0) {
        fclose(f);
        return NULL;
    }
    rewind(f);
    buf = (char *)malloc((size_t)sz + 1);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    n = fread(buf, 1, (size_t)sz, f);
    buf[n] = '\0';
    fclose(f);
    if (out_len)
        *out_len = n;
    return buf;
}

static int log_has_addr_range(const char *log, unsigned long long lo,
                              unsigned long long hi)
{
    const char *p = log;
    while (*p) {
        if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
            char *end = NULL;
            unsigned long long v = strtoull(p, &end, 16);
            if (end && end > p + 2 && v >= lo && v < hi)
                return 1;
        }
        p++;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Pure/local argument validation tests.                              */
/* ------------------------------------------------------------------ */

static void test_invalid_args(void)
{
    siginfo_t si;
    ucontext_t uc;
    const char *err;

    memset(&si, 0, sizeof(si));
    memset(&uc, 0, sizeof(uc));
    si.si_signo = SIGSEGV;

    CHECK(weft_handle_signal(NULL, SIGSEGV, &si, &uc) == WEFT_SIGNAL_INVALID);
    err = weft_dlerror(NULL);
    CHECK(err != NULL && err[0] != '\0');

    /* A fabricated pointer must never be dereferenced. */
    CHECK(weft_handle_signal((weft_ctx *)(uintptr_t)0x1000, SIGSEGV, &si,
                             &uc) == WEFT_SIGNAL_INVALID);
    err = weft_dlerror((weft_ctx *)(uintptr_t)0x1000);
    CHECK(err != NULL && err[0] != '\0');

    CHECK(weft_handle_signal(NULL, 0, &si, &uc) == WEFT_SIGNAL_INVALID);
    CHECK(weft_handle_signal(NULL, SIGSEGV, NULL, &uc) == WEFT_SIGNAL_INVALID);
    CHECK(weft_handle_signal(NULL, SIGSEGV, &si, NULL) == WEFT_SIGNAL_INVALID);
}

int main(void)
{
    char tmp_template[] = "/tmp/weft-signal-unit.XXXXXX";
    char *tmpdir;
    char guest_src[512], guest_so[512], log_path[512], raw_path[512];
    char cmd[2048];
    struct case_args args;
    int executable = 1;

    test_invalid_args();

    if (!load_api()) {
        fprintf(stderr, "FAIL: cannot load libweft.so/A PI from build dir\n");
        return 1;
    }
    tmpdir = mkdtemp(tmp_template);
    if (!tmpdir) {
        fprintf(stderr, "FAIL: mkdtemp: %s\n", strerror(errno));
        return 1;
    }
    snprintf(guest_src, sizeof(guest_src), "%s/guest_signal.c", tmpdir);
    snprintf(guest_so, sizeof(guest_so), "%s/guest_signal.so", tmpdir);
    snprintf(log_path, sizeof(log_path), "%s/crash.log", tmpdir);
    snprintf(raw_path, sizeof(raw_path), "%s/raw.txt", tmpdir);
    {
        FILE *f = fopen(guest_src, "w");
        if (!f) {
            fprintf(stderr, "FAIL: cannot create guest source\n");
            return 1;
        }
        fputs("#include <signal.h>\n"
              "#include <stdint.h>\n"
              "#include <string.h>\n"
              "volatile uintptr_t guest_crash_target = 0x1000;\n"
              "__attribute__((noinline, visibility(\"default\")))\n"
              "void guest_crash_invalid_access(void) {\n"
              "    volatile int *p = (volatile int *)guest_crash_target;\n"
              "    *p = 0x41424344;\n"
              "}\n"
              "static void guest_segv_dummy(int sig) { (void)sig; }\n"
              "__attribute__((noinline, visibility(\"default\")))\n"
              "int guest_install_segv_handler(void) {\n"
              "    struct sigaction sa;\n"
              "    memset(&sa, 0, sizeof(sa));\n"
              "    sa.sa_handler = guest_segv_dummy;\n"
              "    sigemptyset(&sa.sa_mask);\n"
              "    return sigaction(SIGSEGV, &sa, 0);\n"
              "}\n", f);
        fclose(f);
    }
    snprintf(cmd, sizeof(cmd),
             "zig cc -target x86_64-linux-gnu -shared -fPIC -O2 -o '%s' '%s' 2>/dev/null",
             guest_so, guest_src);
    if (system(cmd) != 0) {
        fprintf(stderr, "SKIP: zig cc unavailable for signal integration tests\n");
        executable = 0;
    }

    if (executable) {
        args.guest = guest_so;
        args.log_path = log_path;
        args.raw_path = raw_path;

        CHECK(run_child_expect_result(child_preserve_and_restore, &args, 0, 0) == 1);
        CHECK(run_child_expect_result(child_conditional_restore, &args, 0, 0) == 1);
        CHECK(run_child_expect_result(child_restore_after_guest_sync_handler, &args, 0, 0) == 1);
        CHECK(run_child_expect_result(child_host_dispatch_mode, &args, 1, 45) == 1);
        CHECK(run_child_expect_result(child_host_chain_host_fault, &args, 1, 48) == 1);
        CHECK(run_child_expect_result(child_host_chain_guest_crash, &args, 1, 42) == 1);
        CHECK(run_child_expect_result(child_host_chain_guest_crash, &args, 1, 42) == 1);

        unlink(log_path);
        unlink(raw_path);
        {
            int ok = run_child_expect_result(child_crash_diagnostics, &args, 2, SIGSEGV);
            char *log = NULL, *raw = NULL;
            size_t log_len = 0;
            unsigned long long raw_addr = 0;
            CHECK(ok == 1);
            log = read_file(log_path, &log_len);
            raw = read_file(raw_path, NULL);
            CHECK(log != NULL && log_len > 0);
            if (raw && raw[0]) {
                raw_addr = strtoull(raw, NULL, 16);
            }
            CHECK(raw_addr != 0);
            if (log) {
                CHECK(strstr(log, "guest_signal") != NULL);
                CHECK(log_has_addr_range(log, raw_addr, raw_addr + 0x1000));
                CHECK(strstr(log, "guest_crash_invalid_access") != NULL ||
                      strstr(log, "offset") != NULL || strstr(log, "+0x") != NULL);
                free(log);
            }
            free(raw);
        }
    }

    {
        char rm_cmd[1024];
        snprintf(rm_cmd, sizeof(rm_cmd), "rm -rf '%s'", tmpdir);
        (void)system(rm_cmd);
    }

    printf("signal forward tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
