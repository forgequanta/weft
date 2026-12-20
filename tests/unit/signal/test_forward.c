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
#include <stdarg.h>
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
#include "runtime/weft_runtime.h"
#include "signal/forward.h"
#include "../../fixtures/mock_engine/mock_engine_test_helpers.h"

static int g_pass = 0;
static int g_fail = 0;
static int g_skipped = 0;

#ifndef WEFT_TEST_SKIP_RETURN_CODE
#define WEFT_TEST_SKIP_RETURN_CODE 77
#endif

/*
 * Task 6.3 red-test instrumentation.
 *
 * These interposers only count/fail while the corresponding test flag is set;
 * all other libc calls are forwarded unchanged. They let the unit test observe
 * whether the signal fast/error paths attempt an engine dlopen or call the
 * non-async-signal-safe libc vsnprintf().
 */
static volatile int g_test_fail_engine_dlopen;
static volatile int g_test_engine_dlopen_calls;
static volatile int g_test_track_vsnprintf;
static volatile int g_test_vsnprintf_calls;
static void *(*g_test_real_dlopen)(const char *, int);
static int (*g_test_real_vsnprintf)(char *, size_t, const char *, va_list);

void *dlopen(const char *filename, int flags)
{
    if (g_test_fail_engine_dlopen && filename != NULL &&
        strstr(filename, "libweft-engine.so") != NULL) {
        __atomic_add_fetch(&g_test_engine_dlopen_calls, 1, __ATOMIC_RELAXED);
        return NULL;
    }
    if (g_test_real_dlopen == NULL)
        g_test_real_dlopen = (void *(*)(const char *, int))dlsym(
            RTLD_NEXT, "dlopen");
    if (g_test_real_dlopen == NULL)
        return NULL;
    return g_test_real_dlopen(filename, flags);
}

int vsnprintf(char *buf, size_t size, const char *fmt, va_list ap)
{
    if (g_test_track_vsnprintf)
        __atomic_add_fetch(&g_test_vsnprintf_calls, 1, __ATOMIC_RELAXED);
    if (g_test_real_vsnprintf == NULL)
        g_test_real_vsnprintf =
            (int (*)(char *, size_t, const char *, va_list))dlsym(
                RTLD_NEXT, "vsnprintf");
    if (g_test_real_vsnprintf == NULL)
        return 0;
    return g_test_real_vsnprintf(buf, size, fmt, ap);
}

static int test_call_vsnprintf(char *buf, size_t size, const char *fmt, ...)
{
    va_list ap;
    int rc;

    va_start(ap, fmt);
    rc = vsnprintf(buf, size, fmt, ap);
    va_end(ap);
    return rc;
}

static int test_force_no_engine(void)
{
    const char *v = getenv("WEFT_FORCE_NO_ENGINE");
    return v != NULL && v[0] != '\0' && strcmp(v, "0") != 0;
}

static int test_force_no_zig(void)
{
    const char *v = getenv("WEFT_FORCE_NO_ZIG");
    return v != NULL && v[0] != '\0' && strcmp(v, "0") != 0;
}

static int test_zig_available(void)
{
    if (test_force_no_zig())
        return 0;
    return system("command -v zig >/dev/null 2>&1") == 0;
}

static int test_engine_available(char *reason, size_t cap)
{
    const char *envp;
    const char *cands[5];
    int n = 0;

    if (test_force_no_engine()) {
        snprintf(reason, cap,
                 "WEFT_FORCE_NO_ENGINE is set; engine integration not run");
        return 0;
    }
    envp = getenv("WEFT_ENGINE_PATH");
    if (envp != NULL && envp[0] != '\0')
        cands[n++] = envp;
    cands[n++] = "./libweft-engine.so";
    cands[n++] = "build/libweft-engine.so";
    cands[n++] = "libweft-engine.so";
    cands[n] = NULL;
    for (int i = 0; cands[i] != NULL; ++i) {
        void *lib = dlopen(cands[i], RTLD_NOW | RTLD_LOCAL);
        if (lib != NULL) {
            dlclose(lib);
            return 1;
        }
    }
    snprintf(reason, cap, "libweft-engine.so not available (%s)", dlerror());
    return 0;
}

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
    int (*register_hostfunc_fn)(weft_ctx *, const void *, const char *,
                                const char *);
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
    g_api.register_hostfunc_fn = (int (*)(weft_ctx *, const void *,
                                          const char *, const char *))dlsym(
        g_api.lib, "weft_register_hostfunc");
    g_api.handle_signal_fn = (int (*)(weft_ctx *, int, siginfo_t *, ucontext_t *))dlsym(g_api.lib, "weft_handle_signal");
    g_api.dlerror_fn = (const char *(*)(weft_ctx *))dlsym(g_api.lib, "weft_dlerror");
    return g_api.load && g_api.unload && g_api.dlopen_fn && g_api.dlclose_fn &&
           g_api.dlsym_fn && g_api.dlsym_sig_fn &&
           g_api.register_hostfunc_fn && g_api.handle_signal_fn &&
           g_api.dlerror_fn;
}

static void default_cfg(weft_config *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->dynarec = -1;
    cfg->trace = 0;
    cfg->exit_policy = WEFT_EXIT_LINUX;
    cfg->struct_size = sizeof(*cfg);
    cfg->abi_version = WEFT_ABI_VERSION;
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

static uintptr_t g_expected_ud2_pc;
static volatile unsigned long *g_expected_ud2_sp;
static const uint64_t k_expected_ud2_rax = 0x1122334455667788ULL;

static uint64_t host_uc_pc(const ucontext_t *uc)
{
#if defined(__x86_64__)
    return (uint64_t)uc->uc_mcontext.gregs[REG_RIP];
#elif defined(__loongarch64) || defined(LA64)
    return (uint64_t)uc->uc_mcontext.__pc;
#else
    return 0;
#endif
}

static uint64_t host_uc_sp(const ucontext_t *uc)
{
#if defined(__x86_64__)
    return (uint64_t)uc->uc_mcontext.gregs[REG_RSP];
#elif defined(__loongarch64) || defined(LA64)
    return (uint64_t)uc->uc_mcontext.__gregs[3];
#else
    return 0;
#endif
}

static uint64_t host_uc_rax(const ucontext_t *uc)
{
#if defined(__x86_64__)
    return (uint64_t)uc->uc_mcontext.gregs[REG_RAX];
#elif defined(__loongarch64) || defined(LA64)
    /* box64 LA64 dynarec mapping for guest RAX. */
    return (uint64_t)uc->uc_mcontext.__gregs[12];
#else
    return 0;
#endif
}

static void usr1_handler(int sig) { (void)sig; g_usr1++; }
static void term_handler(int sig) { (void)sig; g_term++; }
static void segv_exit_handler(int sig, siginfo_t *info, void *uc)
{
    (void)sig;
    if (info == NULL || uc == NULL)
        _exit(56);
    _exit((int)g_segv_exit);
}

/* Task 6.1: EmitSignal/chain_host must deliver a non-NULL ucontext to an
 * SA_SIGINFO host handler with guest PC/SP/RAX state.  Exit codes distinguish
 * valid context (60), NULL ucontext (61), bad siginfo (62), and bad
 * PC/SP/RAX (63/64/65). */
static void sigill_ucontext_handler(int sig, siginfo_t *info, void *uc)
{
    ucontext_t *ctx = (ucontext_t *)uc;
    if (sig != SIGILL || info == NULL)
        _exit(62);
    if (ctx == NULL)
        _exit(61);
#if defined(__x86_64__) || defined(__loongarch64) || defined(LA64)
    if (g_expected_ud2_pc != 0) {
        uint64_t pc = host_uc_pc(ctx);
        if (pc < (uint64_t)g_expected_ud2_pc ||
            pc >= (uint64_t)g_expected_ud2_pc + 256u)
            _exit(63);
        if (g_expected_ud2_sp == NULL ||
            host_uc_sp(ctx) != (uint64_t)*g_expected_ud2_sp)
            _exit(64);
        if (host_uc_rax(ctx) != k_expected_ud2_rax)
            _exit(65);
    }
#endif
    _exit(60);
}

static void trap_old_handler(int sig) { (void)sig; _exit(71); }
static void trap_new_handler(int sig) { (void)sig; _exit(73); }
static void segv_dispatch_handler(int sig, siginfo_t *info, void *vctx)
{
    int rc;
    if (info == NULL || vctx == NULL)
        _exit(44);
    rc = g_api.handle_signal_fn(g_dispatch_ctx, sig, info, (ucontext_t *)vctx);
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
    const char *guest_reenter;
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

static int child_guest_async_handler_restored(void *arg)
{
    struct case_args *a = (struct case_args *)arg;
    weft_config cfg;
    weft_ctx *w;
    void *h, *stub;
    int (*fn)(void);
    struct sigaction cur;
    int ret;

    g_usr1 = 0;
    g_term = 0;
    CHILD_REQUIRE(install_basic_handler(SIGUSR1, usr1_handler) == 0,
                  "install host SIGUSR1");
    CHILD_REQUIRE(install_basic_handler(SIGTERM, term_handler) == 0,
                  "install host SIGTERM");

    default_cfg(&cfg);
    w = g_api.load(&cfg);
    CHILD_REQUIRE(w != NULL, "weft_load");
    h = g_api.dlopen_fn(w, a->guest, RTLD_NOW);
    CHILD_REQUIRE(h != NULL, "dlopen guest");
    stub = g_api.dlsym_sig_fn(w, h, "guest_install_usr1_leave_handler", "iFv");
    CHILD_REQUIRE(stub != NULL, "dlsym guest_install_usr1_leave_handler");
    memcpy(&fn, &stub, sizeof(fn));
    ret = fn();
    CHILD_REQUIRE(ret == 0, "guest sigaction(SIGUSR1) failed");

    /* Ensure the guest really replaced the host disposition before unload. */
    CHILD_REQUIRE(sigaction(SIGUSR1, NULL, &cur) == 0, "query SIGUSR1");
    CHILD_REQUIRE(!((cur.sa_flags & SA_SIGINFO) == 0 &&
                    cur.sa_handler == usr1_handler),
                  "guest did not change SIGUSR1 disposition");

    CHILD_REQUIRE(g_api.dlclose_fn(w, h) == WEFT_OK, "dlclose guest");
    CHILD_REQUIRE(g_api.unload(w) == WEFT_OK, "unload");

    CHILD_REQUIRE(sigaction(SIGUSR1, NULL, &cur) == 0, "query SIGUSR1 after");
    CHILD_REQUIRE((cur.sa_flags & SA_SIGINFO) == 0 &&
                      cur.sa_handler == usr1_handler,
                  "host original SIGUSR1 handler was not restored after unload");
    CHILD_REQUIRE(sigaction(SIGTERM, NULL, &cur) == 0,
                  "query SIGTERM after");
    CHILD_REQUIRE((cur.sa_flags & SA_SIGINFO) == 0 &&
                      cur.sa_handler == term_handler,
                  "untouched SIGTERM handler changed by unload");
    raise(SIGUSR1);
    raise(SIGTERM);
    CHILD_REQUIRE(g_usr1 == 1 && g_term == 1,
                  "host async handlers did not run after unload");
    return 0;
}

static int child_emit_signal_common(void *arg, int host_dispatch)
{
    struct case_args *a = (struct case_args *)arg;
    weft_config cfg;
    weft_ctx *w;
    void *h, *stub, *raw_ud2, *raw_rsp;
    void (*fn)(void);

    CHILD_REQUIRE(install_siginfo_handler(SIGILL, sigill_ucontext_handler) == 0,
                  "install host SA_SIGINFO SIGILL handler");
    default_cfg(&cfg);
    cfg.dynarec = 0; /* interpreter UD2 path calls EmitSignal() */
    cfg.host_dispatch_signal = host_dispatch;
    cfg.log_path = a->log_path;
    w = g_api.load(&cfg);
    CHILD_REQUIRE(w != NULL, "weft_load");
    h = g_api.dlopen_fn(w, a->guest, RTLD_NOW);
    CHILD_REQUIRE(h != NULL, "dlopen guest");
    raw_ud2 = g_api.dlsym_fn(w, h, "guest_exec_ud2");
    raw_rsp = g_api.dlsym_fn(w, h, "guest_ud2_rsp");
    CHILD_REQUIRE(raw_ud2 != NULL && raw_rsp != NULL,
                  "dlsym raw guest_exec_ud2/guest_ud2_rsp");
    g_expected_ud2_pc = (uintptr_t)raw_ud2;
    g_expected_ud2_sp = (volatile unsigned long *)raw_rsp;
    stub = g_api.dlsym_sig_fn(w, h, "guest_exec_ud2", "vFv");
    CHILD_REQUIRE(stub != NULL, "dlsym guest_exec_ud2");
    memcpy(&fn, &stub, sizeof(fn));
    fn();
    CHILD_REQUIRE(0, "guest_exec_ud2 returned without EmitSignal");
    return 0;
}

static int child_guest_siginfo_null_restored(void *arg)
{
    struct case_args *a = (struct case_args *)arg;
    weft_config cfg;
    weft_ctx *w;
    void *h, *stub;
    int (*fn)(void);
    struct sigaction cur;
    int ret;

    CHILD_REQUIRE(install_basic_handler(SIGUSR1, usr1_handler) == 0,
                  "install host SIGUSR1");
    default_cfg(&cfg);
    w = g_api.load(&cfg);
    CHILD_REQUIRE(w != NULL, "load default");
    h = g_api.dlopen_fn(w, a->guest, RTLD_NOW);
    CHILD_REQUIRE(h != NULL, "dlopen guest");
    stub = g_api.dlsym_sig_fn(w, h, "guest_set_usr1_siginfo_null", "iFv");
    CHILD_REQUIRE(stub != NULL, "dlsym guest_set_usr1_siginfo_null");
    memcpy(&fn, &stub, sizeof(fn));
    ret = fn();
    CHILD_REQUIRE(ret == 0, "guest SA_SIGINFO+NULL sigaction failed");
    CHILD_REQUIRE(sigaction(SIGUSR1, NULL, &cur) == 0,
                  "query SIGUSR1");
    CHILD_REQUIRE((cur.sa_flags & SA_SIGINFO) != 0 && cur.sa_sigaction == NULL,
                  "guest SA_SIGINFO+NULL disposition not visible");
    CHILD_REQUIRE(g_api.dlclose_fn(w, h) == WEFT_OK, "dlclose guest");
    CHILD_REQUIRE(g_api.unload(w) == WEFT_OK, "unload");
    CHILD_REQUIRE(sigaction(SIGUSR1, NULL, &cur) == 0,
                  "query SIGUSR1 after unload");
    CHILD_REQUIRE((cur.sa_flags & SA_SIGINFO) == 0 &&
                      cur.sa_handler == usr1_handler,
                  "SA_SIGINFO+NULL guest write did not restore host handler");
    return 0;
}

static int child_host_flags_mask_preserved(void *arg)
{
    struct case_args *a = (struct case_args *)arg;
    weft_config cfg;
    weft_ctx *w;
    void *h, *stub;
    int (*fn)(void);
    struct sigaction host_sa;
    struct sigaction cur;
    int ret;

    struct sigaction segv_cur;
    struct sigaction segv_edited;
    struct sigaction segv_after;

    CHILD_REQUIRE(install_basic_handler(SIGUSR1, usr1_handler) == 0,
                  "install host SIGUSR1");
    CHILD_REQUIRE(install_siginfo_handler(SIGSEGV, segv_exit_handler) == 0,
                  "install host SIGSEGV");
    default_cfg(&cfg);
    w = g_api.load(&cfg);
    CHILD_REQUIRE(w != NULL, "load default");
    h = g_api.dlopen_fn(w, a->guest, RTLD_NOW);
    CHILD_REQUIRE(h != NULL, "dlopen guest");
    stub = g_api.dlsym_sig_fn(w, h, "guest_set_usr1_siginfo_null", "iFv");
    CHILD_REQUIRE(stub != NULL, "dlsym guest_set_usr1_siginfo_null");
    memcpy(&fn, &stub, sizeof(fn));
    ret = fn();
    CHILD_REQUIRE(ret == 0, "guest sigaction failed");

    /* Host keeps the same Weft-written handler value (SA_SIGINFO+NULL) but
     * changes flags and mask; unload must leave these host edits intact. */
    memset(&host_sa, 0, sizeof(host_sa));
    host_sa.sa_sigaction = NULL;
    host_sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigemptyset(&host_sa.sa_mask);
    sigaddset(&host_sa.sa_mask, SIGUSR2);
    CHILD_REQUIRE(sigaction(SIGUSR1, &host_sa, NULL) == 0,
                  "host re-install SIGUSR1");
    CHILD_REQUIRE(sigaction(SIGUSR1, NULL, &cur) == 0,
                  "query host-edited SIGUSR1");
    CHILD_REQUIRE((cur.sa_flags & SA_SIGINFO) != 0 && cur.sa_sigaction == NULL &&
                      (cur.sa_flags & SA_RESTART) != 0 &&
                      sigismember(&cur.sa_mask, SIGUSR2) == 1,
                  "host SIGUSR1 edit not visible before unload");

    /* Same non-NULL handler pointer as the engine-installed one, but host
     * changed flags/mask: old full-disposition mismatch must prevent restore. */
    memset(&segv_cur, 0, sizeof(segv_cur));
    CHILD_REQUIRE(sigaction(SIGSEGV, NULL, &segv_cur) == 0,
                  "query engine SIGSEGV disposition");
    CHILD_REQUIRE((segv_cur.sa_flags & SA_SIGINFO) != 0 &&
                      segv_cur.sa_sigaction != NULL,
                  "engine SIGSEGV handler not SA_SIGINFO");
    segv_edited = segv_cur;
    segv_edited.sa_flags &= ~SA_RESTART;
    sigemptyset(&segv_edited.sa_mask);
    sigaddset(&segv_edited.sa_mask, SIGUSR2);
    CHILD_REQUIRE(sigaction(SIGSEGV, &segv_edited, NULL) == 0,
                  "host edit engine SIGSEGV flags/mask");

    CHILD_REQUIRE(g_api.dlclose_fn(w, h) == WEFT_OK, "dlclose guest");
    CHILD_REQUIRE(g_api.unload(w) == WEFT_OK, "unload");
    memset(&cur, 0, sizeof(cur));
    CHILD_REQUIRE(sigaction(SIGUSR1, NULL, &cur) == 0,
                  "query SIGUSR1 after unload");
    CHILD_REQUIRE((cur.sa_flags & SA_SIGINFO) != 0 && cur.sa_sigaction == NULL &&
                      (cur.sa_flags & SA_RESTART) != 0 &&
                      sigismember(&cur.sa_mask, SIGUSR2) == 1,
                  "unload overwrote host flags/mask change");
    memset(&segv_after, 0, sizeof(segv_after));
    CHILD_REQUIRE(sigaction(SIGSEGV, NULL, &segv_after) == 0,
                  "query SIGSEGV after unload");
    CHILD_REQUIRE((segv_after.sa_flags & SA_SIGINFO) != 0 &&
                      segv_after.sa_sigaction == segv_cur.sa_sigaction &&
                      (segv_after.sa_flags & SA_RESTART) == 0 &&
                      sigismember(&segv_after.sa_mask, SIGUSR2) == 1,
                  "unload overwrote host engine-handler flags/mask edit");
    return 0;
}

static int child_host_dispatch_live_handler(void *arg)
{
    struct case_args *a = (struct case_args *)arg;
    weft_config cfg;
    weft_ctx *w;
    void *h, *stub;
    int (*prep_fn)(void);
    void (*trap_fn)(void);
    int ret;

    CHILD_REQUIRE(install_basic_handler(SIGTRAP, trap_old_handler) == 0,
                  "install old SIGTRAP handler");
    default_cfg(&cfg);
    cfg.host_dispatch_signal = 1;
    cfg.dynarec = 0;
    w = g_api.load(&cfg);
    CHILD_REQUIRE(w != NULL, "load host_dispatch");
    h = g_api.dlopen_fn(w, a->guest, RTLD_NOW);
    CHILD_REQUIRE(h != NULL, "dlopen guest");
    stub = g_api.dlsym_sig_fn(w, h, "guest_prepare_sigtrap_default", "iFv");
    CHILD_REQUIRE(stub != NULL, "dlsym guest_prepare_sigtrap_default");
    memcpy(&prep_fn, &stub, sizeof(prep_fn));
    ret = prep_fn();
    CHILD_REQUIRE(ret == 0, "guest SIGTRAP modify/restore failed");

    CHILD_REQUIRE(install_basic_handler(SIGTRAP, trap_new_handler) == 0,
                  "install new SIGTRAP handler");
    stub = g_api.dlsym_sig_fn(w, h, "guest_exec_trap", "vFv");
    CHILD_REQUIRE(stub != NULL, "dlsym guest_exec_trap");
    memcpy(&trap_fn, &stub, sizeof(trap_fn));
    trap_fn();
    CHILD_REQUIRE(0, "guest_exec_trap returned without EmitSignal");
    return 0;
}

static int child_guest_siginfo_handler_uc(void *arg)
{
    struct case_args *a = (struct case_args *)arg;
    weft_config cfg;
    weft_ctx *w;
    void *h, *stub;
    int (*fn)(void);

    default_cfg(&cfg);
    cfg.dynarec = 0; /* interpreter UD2 path builds guest ucontext */
    w = g_api.load(&cfg);
    CHILD_REQUIRE(w != NULL, "load default");
    h = g_api.dlopen_fn(w, a->guest, RTLD_NOW);
    CHILD_REQUIRE(h != NULL, "dlopen guest");
    stub = g_api.dlsym_sig_fn(w, h, "guest_ud2_with_siginfo_handler", "iFv");
    CHILD_REQUIRE(stub != NULL, "dlsym guest_ud2_with_siginfo_handler");
    memcpy(&fn, &stub, sizeof(fn));
    fn();
    CHILD_REQUIRE(0, "guest_ud2_with_siginfo_handler returned without handler");
    return 0;
}

static int child_emit_signal_default(void *arg)
{
    return child_emit_signal_common(arg, 0);
}

static int child_emit_signal_host_dispatch(void *arg)
{
    return child_emit_signal_common(arg, 1);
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

/* Final-unload teardown must reject new public load/resolve/register entries
 * while still allowing an in-progress guest fini callback to run. */
static weft_ctx *g_reenter_ctx;
static int g_reenter_probe_calls;
static int g_reenter_register_rc;
static int g_reenter_dlopen_rejected;
static int g_reenter_dlsym_rejected;

static int host_reenter_probe(void)
{
    g_reenter_probe_calls++;
    g_reenter_register_rc = g_api.register_hostfunc_fn(
        g_reenter_ctx, (const void *)host_reenter_probe,
        "guest_host_reenter_second", "iFv");
    g_reenter_dlopen_rejected =
        g_api.dlopen_fn(g_reenter_ctx, "teardown_must_not_load.so",
                        RTLD_NOW) == NULL;
    g_reenter_dlsym_rejected =
        g_api.dlsym_sig_fn(g_reenter_ctx, RTLD_DEFAULT,
                           "guest_host_reenter_probe", "iFv") == NULL;
    return 0;
}

static int child_teardown_rejects_public_entries(void *arg)
{
    struct case_args *a = (struct case_args *)arg;
    weft_config cfg;
    weft_ctx *w;
    void *h, *stub;
    void (*enable_fn)(void);

    default_cfg(&cfg);
    cfg.dynarec = 0;
    w = g_api.load(&cfg);
    CHILD_REQUIRE(w != NULL, "weft_load");
    g_reenter_ctx = w;
    g_reenter_probe_calls = 0;
    g_reenter_register_rc = WEFT_OK;
    g_reenter_dlopen_rejected = 0;
    g_reenter_dlsym_rejected = 0;
    CHILD_REQUIRE(g_api.register_hostfunc_fn(
                      w, (const void *)host_reenter_probe,
                      "guest_host_reenter_probe", "iFv") == WEFT_OK,
                  "register fini reentry probe");
    h = g_api.dlopen_fn(w, a->guest_reenter, RTLD_NOW);
    CHILD_REQUIRE(h != NULL, "dlopen reentry guest");
    stub = g_api.dlsym_sig_fn(w, h, "guest_enable_fini_reenter", "vFv");
    CHILD_REQUIRE(stub != NULL, "dlsym guest_enable_fini_reenter");
    memcpy(&enable_fn, &stub, sizeof(enable_fn));
    enable_fn();
    /* Leave the handle open so the destructor runs inside final teardown. */
    CHILD_REQUIRE(g_api.unload(w) == WEFT_OK,
                  "unload with fini reentry must succeed");
    CHILD_REQUIRE(g_reenter_probe_calls == 1,
                  "guest fini host callback was not invoked");
    CHILD_REQUIRE(g_reenter_register_rc != WEFT_OK,
                  "register_hostfunc succeeded during teardown");
    CHILD_REQUIRE(g_reenter_dlopen_rejected == 1,
                  "dlopen succeeded during teardown");
    CHILD_REQUIRE(g_reenter_dlsym_rejected == 1,
                  "dlsym_with_signature succeeded during teardown");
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

static int run_child_expect_exit_diag(int (*fn)(void *), void *arg,
                                      int expected_code, const char *label)
{
    pid_t pid;
    int status = 0;
    int rc;

    fflush(stdout);
    pid = fork();
    if (pid < 0) {
        fprintf(stderr, "FAIL %s: fork failed: %s\n", label,
                strerror(errno));
        return 0;
    }
    if (pid == 0) {
        int r = fn(arg);
        fflush(stdout);
        _exit(r == 0 ? 0 : 1);
    }
    rc = wait_limited(pid, &status);
    if (rc != 0) {
        fprintf(stderr, "FAIL %s: child wait failed/timed out\n", label);
        return 0;
    }
    if (WIFSIGNALED(status)) {
        fprintf(stderr,
                "FAIL %s: child killed by signal %d (%s), expected controlled "
                "handler exit %d\n",
                label, WTERMSIG(status), strsignal(WTERMSIG(status)),
                expected_code);
        return 0;
    }
    if (!WIFEXITED(status)) {
        fprintf(stderr, "FAIL %s: child did not exit normally (status=0x%x)\n",
                label, status);
        return 0;
    }
    if (WEXITSTATUS(status) == expected_code)
        return 1;
    if (WEXITSTATUS(status) == 1) {
        fprintf(stderr, "FAIL %s: child reported failure (exit 1)\n", label);
        return 0;
    }
    fprintf(stderr,
            "FAIL %s: child exit %d, expected controlled handler exit %d\n",
            label, WEXITSTATUS(status), expected_code);
    return 0;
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

/* Lock-order tracking is compiled in for debug builds and compiled out for
 * release builds; the observable behavior must match WEFT_LOCK_ORDER_CHECKS. */
static void test_lock_order_config(void)
{
#if WEFT_LOCK_ORDER_CHECKS
    pid_t pid;
    int status = 0;

    CHECK(weft_runtime_lock_order_depth() == 0);
    weft_runtime_lock_order_enter(WEFT_LOCK_LEVEL_STATE);
    CHECK(weft_runtime_lock_order_depth() == 1);
    weft_runtime_lock_order_enter(WEFT_LOCK_LEVEL_MODULE);
    CHECK(weft_runtime_lock_order_depth() == 2);
    weft_runtime_lock_order_leave();
    weft_runtime_lock_order_leave();
    CHECK(weft_runtime_lock_order_depth() == 0);
    CHECK(weft_runtime_lock_order_require_none("unit test") == 1);

    /* Fork reset clears inherited lock tracking state. */
    weft_runtime_lock_order_enter(WEFT_LOCK_LEVEL_STATE);
    weft_runtime_lock_order_after_fork();
    CHECK(weft_runtime_lock_order_depth() == 0);

    /* Acquiring a lower level while holding a higher one aborts in debug. */
    fflush(NULL);
    pid = fork();
    if (pid == 0) {
        weft_runtime_lock_order_enter(WEFT_LOCK_LEVEL_MODULE);
        weft_runtime_lock_order_enter(WEFT_LOCK_LEVEL_STATE);
        _exit(0);
    }
    CHECK(pid >= 0);
    if (pid > 0) {
        CHECK(waitpid(pid, &status, 0) == pid);
        CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT);
    }
#else
    /* Release builds compile the tracker out: calls are safe no-ops. */
    weft_runtime_lock_order_enter(WEFT_LOCK_LEVEL_STATE);
    CHECK(weft_runtime_lock_order_depth() == 0);
    weft_runtime_lock_order_enter(WEFT_LOCK_LEVEL_MODULE);
    CHECK(weft_runtime_lock_order_depth() == 0);
    CHECK(weft_runtime_lock_order_require_none("unit test") == 1);
    weft_runtime_lock_order_leave();
    weft_runtime_lock_order_leave();
    weft_runtime_lock_order_after_fork();
    CHECK(weft_runtime_lock_order_depth() == 0);
#endif
}

/* ------------------------------------------------------------------------- */
/* Task 2.1 red contract (design D2): signal module uses centralized bridge  */
/* ------------------------------------------------------------------------- */

typedef weft_ctx *(*d2sig_load_fn)(const weft_config *);
typedef int (*d2sig_unload_fn)(weft_ctx *);
typedef int (*d2sig_handle_signal_fn)(weft_ctx *, int, siginfo_t *,
                                      ucontext_t *);
typedef const char *(*d2sig_dlerror_fn)(weft_ctx *);
typedef int (*d2sig_counter_fn)(void);

/*
 * Scenario A: missing engine at weft_load fails, complete 13-symbol mock
 * engine appears and retrying weft_load succeeds. After unlinking the engine
 * file, the signal hook resolved at load time remains usable (no per-call
 * dlopen / unified table).
 */
static int d2sig_child_signal_bridge_contract(const char *dir,
                                              const char *engine_backup)
{
    char libpath[1200];
    char engine_dest[1200];
    void *lh;
    d2sig_load_fn load_fn;
    d2sig_unload_fn unload_fn;
    d2sig_handle_signal_fn handle_fn;
    d2sig_dlerror_fn dlerror_fn;
    weft_ctx *w;
    siginfo_t si;
    ucontext_t uc;
    int rc;

    alarm(25);
    snprintf(libpath, sizeof(libpath), "%s/libweft.so", dir);
    snprintf(engine_dest, sizeof(engine_dest), "%s/libweft-engine.so", dir);
    lh = dlopen(libpath, RTLD_NOW | RTLD_LOCAL);
    if (lh == NULL) {
        fprintf(stderr, "signal D2 child: dlopen %s failed: %s\n", libpath,
                dlerror());
        return 1;
    }
    load_fn = (d2sig_load_fn)dlsym(lh, "weft_load");
    unload_fn = (d2sig_unload_fn)dlsym(lh, "weft_unload");
    handle_fn = (d2sig_handle_signal_fn)dlsym(lh, "weft_handle_signal");
    dlerror_fn = (d2sig_dlerror_fn)dlsym(lh, "weft_dlerror");
    if (!load_fn || !unload_fn || !handle_fn || !dlerror_fn) {
        fprintf(stderr, "signal D2 child: missing libweft API symbols\n");
        return 2;
    }
    w = load_fn(NULL);
    if (w != NULL) {
        fprintf(stderr,
                "signal D2 child: weft_load unexpectedly succeeded without "
                "any engine library\n");
        unload_fn(w);
        return 3;
    }
    if (mock_copy_file(engine_backup, engine_dest) != 0) {
        fprintf(stderr, "signal D2 child: cannot install full mock engine\n");
        return 4;
    }
    w = load_fn(NULL);
    if (w == NULL) {
        fprintf(stderr,
                "signal_forward D2 RED: weft_load did not retry after engine "
                "library appeared: %s\n",
                dlerror_fn(NULL) ? dlerror_fn(NULL) : "(no dlerror)");
        return 10;
    }
    if (unlink(engine_dest) != 0) {
        fprintf(stderr, "signal D2 child: cannot unlink engine: %s\n",
                strerror(errno));
        return 5;
    }
    memset(&si, 0, sizeof(si));
    memset(&uc, 0, sizeof(uc));
    si.si_signo = SIGSEGV;
    rc = handle_fn(w, SIGSEGV, &si, &uc);
    if (rc != WEFT_SIGNAL_HANDLED) {
        const char *err = dlerror_fn(w);
        fprintf(stderr,
                "signal_forward D2 RED: signal hook was not preserved from "
                "the unified load-time engine table after engine file "
                "removal (rc=%d): %s\n",
                rc, err ? err : "(no dlerror)");
        unload_fn(w);
        return 20;
    }
    if (unload_fn(w) != WEFT_OK) {
        fprintf(stderr, "signal D2 child: weft_unload failed\n");
        return 6;
    }
    dlclose(lh);
    return 0;
}

/*
 * Scenario B: partial engine missing weft_engine_call must be rejected by the
 * full-table bridge at weft_load, and its weft_engine_handle_signal must not
 * be invoked. Current implementation lets weft_load succeed with only
 * init/cleanup/dlerror and then forward resolves/calls handle_signal.
 */
static int d2sig_child_incomplete_engine(const char *dir)
{
    char libpath[1200];
    char engpath[1200];
    void *lh;
    void *eh;
    d2sig_load_fn load_fn;
    d2sig_unload_fn unload_fn;
    d2sig_handle_signal_fn handle_fn;
    d2sig_dlerror_fn dlerror_fn;
    d2sig_counter_fn counter_fn = NULL;
    weft_ctx *w;
    siginfo_t si;
    ucontext_t uc;
    int rc;
    int calls = -1;

    alarm(25);
    snprintf(libpath, sizeof(libpath), "%s/libweft.so", dir);
    snprintf(engpath, sizeof(engpath), "%s/libweft-engine.so", dir);
    lh = dlopen(libpath, RTLD_NOW | RTLD_LOCAL);
    if (lh == NULL) {
        fprintf(stderr, "signal incomplete child: dlopen %s failed: %s\n",
                libpath, dlerror());
        return 1;
    }
    load_fn = (d2sig_load_fn)dlsym(lh, "weft_load");
    unload_fn = (d2sig_unload_fn)dlsym(lh, "weft_unload");
    handle_fn = (d2sig_handle_signal_fn)dlsym(lh, "weft_handle_signal");
    dlerror_fn = (d2sig_dlerror_fn)dlsym(lh, "weft_dlerror");
    if (!load_fn || !unload_fn || !handle_fn || !dlerror_fn) {
        fprintf(stderr,
                "signal incomplete child: missing libweft API symbols\n");
        return 2;
    }

    memset(&si, 0, sizeof(si));
    memset(&uc, 0, sizeof(uc));
    si.si_signo = SIGSEGV;
    w = load_fn(NULL);
    if (w != NULL) {
        rc = handle_fn(w, SIGSEGV, &si, &uc);
        fprintf(stderr,
                "signal_forward D2 RED: incomplete mock engine missing "
                "weft_engine_call was accepted at weft_load and "
                "weft_handle_signal returned rc=%d instead of rejecting the "
                "incomplete engine table\n", rc);
        unload_fn(w);
        return 30;
    }

    eh = dlopen(engpath, RTLD_NOW | RTLD_LOCAL);
    if (eh != NULL) {
        counter_fn =
            (d2sig_counter_fn)dlsym(eh, "mock_engine_handle_signal_calls");
        if (counter_fn != NULL)
            calls = counter_fn();
    }
    if (calls > 0) {
        fprintf(stderr,
                "signal_forward D2 RED: mock weft_engine_handle_signal was "
                "called %d time(s) despite incomplete engine table\n", calls);
        if (eh)
            dlclose(eh);
        return 31;
    }
    {
        const char *err = dlerror_fn(NULL);
        if (err == NULL || err[0] == '\0') {
            fprintf(stderr,
                    "signal incomplete child: load failure had no diagnostic\n");
            if (eh)
                dlclose(eh);
            return 32;
        }
    }
    if (eh)
        dlclose(eh);
    dlclose(lh);
    return 0;
}

static void test_d2_signal_engine_bridge_contract(void)
{
    char tmpdir[512];
    char cache_dir[1200];
    char incomplete_dir[1200];
    char libweft_src[1024];
    char engine_src[1200];
    char engine_backup[1200];
    char incomplete_so[1200];
    char dest[1200];
    const char *root = mock_repo_root();
    pid_t pid;
    int status;

    if (!mock_make_tmpdir("weft_sig_d2", tmpdir, sizeof(tmpdir))) {
        fprintf(stderr,
                "signal D2 setup: cannot create temp dir under TMPDIR=%s\n",
                getenv("TMPDIR") ? getenv("TMPDIR") : "(unset)");
        CHECK(0);
        return;
    }
    snprintf(cache_dir, sizeof(cache_dir), "%s/cache", tmpdir);
    snprintf(incomplete_dir, sizeof(incomplete_dir), "%s/incomplete", tmpdir);
    if (mkdir(cache_dir, 0700) != 0 || mkdir(incomplete_dir, 0700) != 0) {
        fprintf(stderr,
                "signal D2 setup: mkdir failed under TMPDIR=%s: %s\n",
                getenv("TMPDIR") ? getenv("TMPDIR") : "(unset)",
                strerror(errno));
        CHECK(0);
        mock_remove_tree(tmpdir);
        return;
    }
    if (!mock_find_build_file("libweft.so", libweft_src,
                              sizeof(libweft_src))) {
        fprintf(stderr, "signal D2 setup: libweft.so not found\n");
        CHECK(0);
        mock_remove_tree(tmpdir);
        return;
    }
    snprintf(engine_src, sizeof(engine_src),
             "%s/tests/fixtures/mock_engine/mock_engine.c", root);
    snprintf(engine_backup, sizeof(engine_backup), "%s/full_engine.so", tmpdir);
    snprintf(incomplete_so, sizeof(incomplete_so), "%s/incomplete_engine.so",
             tmpdir);
    if (mock_compile_shared(engine_src, engine_backup, "") != 0 ||
        mock_compile_shared(engine_src, incomplete_so, "-DMOCK_OMIT_CALL") !=
            0) {
        fprintf(stderr,
                "signal D2 setup: failed to compile mock engine fixtures\n");
        CHECK(0);
        mock_remove_tree(tmpdir);
        return;
    }
    snprintf(dest, sizeof(dest), "%s/libweft.so", cache_dir);
    if (mock_copy_file(libweft_src, dest) != 0) {
        CHECK(0);
        mock_remove_tree(tmpdir);
        return;
    }
    snprintf(dest, sizeof(dest), "%s/libweft.so", incomplete_dir);
    if (mock_copy_file(libweft_src, dest) != 0) {
        CHECK(0);
        mock_remove_tree(tmpdir);
        return;
    }
    snprintf(dest, sizeof(dest), "%s/libweft-engine.so", incomplete_dir);
    if (mock_copy_file(incomplete_so, dest) != 0) {
        CHECK(0);
        mock_remove_tree(tmpdir);
        return;
    }

    fflush(NULL);
    pid = fork();
    if (pid == 0)
        _exit(d2sig_child_signal_bridge_contract(cache_dir, engine_backup));
    status = mock_wait_child(pid, 30000);
    if (status == -2)
        fprintf(stderr, "D2 signal bridge: child timed out\n");
    else if (status >= 0 && WIFSIGNALED(status))
        fprintf(stderr, "D2 signal bridge: child died by signal %d\n",
                WTERMSIG(status));
    CHECK(mock_status_ok(status));

    fflush(NULL);
    pid = fork();
    if (pid == 0)
        _exit(d2sig_child_incomplete_engine(incomplete_dir));
    status = mock_wait_child(pid, 30000);
    if (status == -2)
        fprintf(stderr, "D2 signal incomplete: child timed out\n");
    else if (status >= 0 && WIFSIGNALED(status))
        fprintf(stderr, "D2 signal incomplete: child died by signal %d\n",
                WTERMSIG(status));
    CHECK(mock_status_ok(status));

    mock_remove_tree(tmpdir);
}

/* ------------------------------------------------------------------ */
/* Task 6.3 red contracts: signal fast-path async safety and          */
/* pre-resolution/failure caching.                                    */
/* ------------------------------------------------------------------ */

static int child_resolve_failure_retry(void *arg)
{
    int r1, r2, c1, c2;

    (void)arg;
    g_test_engine_dlopen_calls = 0;
    g_test_fail_engine_dlopen = 1;
    r1 = weft_signal_forward_resolve();
    c1 = __atomic_load_n(&g_test_engine_dlopen_calls, __ATOMIC_RELAXED);
    r2 = weft_signal_forward_resolve();
    c2 = __atomic_load_n(&g_test_engine_dlopen_calls, __ATOMIC_RELAXED);
    g_test_fail_engine_dlopen = 0;

    if (r1 != 0 || r2 != 0) {
        fprintf(stderr,
                "signal.resolve_failure_retry setup: resolve unexpectedly "
                "returned %d/%d with no engine available\n", r1, r2);
        return 1;
    }
    if (c1 <= 0) {
        fprintf(stderr,
                "signal.resolve_failure_retry setup: engine dlopen was not "
                "attempted on the first resolve (c1=%d)\n", c1);
        return 1;
    }
    if (c2 != c1) {
        fprintf(stderr,
                "RED signal.resolve_failure_retry: failed engine resolution "
                "was retried on every call (dlopen attempts first=%d, "
                "after second=%d)\n", c1, c2);
        return 1;
    }
    return 0;
}

static int child_error_path_async_safety(void *arg)
{
    char warm[8];
    siginfo_t si;
    ucontext_t uc;
    int rc, vsnprintf_calls, dlopen_calls;

    (void)arg;
    /* Resolve the real vsnprintf once before enabling the probe so lazy
     * dynamic symbol resolution is not attributed to Weft. */
    (void)test_call_vsnprintf(warm, sizeof(warm), "%d", 1);
    memset(&si, 0, sizeof(si));
    memset(&uc, 0, sizeof(uc));
    si.si_signo = SIGSEGV;

    g_test_engine_dlopen_calls = 0;
    g_test_fail_engine_dlopen = 1;
    g_test_vsnprintf_calls = 0;
    g_test_track_vsnprintf = 1;
    rc = weft_handle_signal(NULL, SIGSEGV, &si, &uc);
    g_test_track_vsnprintf = 0;
    vsnprintf_calls =
        __atomic_load_n(&g_test_vsnprintf_calls, __ATOMIC_RELAXED);
    dlopen_calls =
        __atomic_load_n(&g_test_engine_dlopen_calls, __ATOMIC_RELAXED);
    g_test_fail_engine_dlopen = 0;

    if (rc != WEFT_SIGNAL_INVALID) {
        fprintf(stderr,
                "signal.error_path_async_safety setup: invalid call returned "
                "%d (expected WEFT_SIGNAL_INVALID)\n", rc);
        return 1;
    }
    if (dlopen_calls != 0) {
        fprintf(stderr,
                "RED signal.error_path_async_safety: invalid-argument signal "
                "path attempted %d engine dlopen call(s)\n", dlopen_calls);
        return 1;
    }
    if (vsnprintf_calls != 0) {
        fprintf(stderr,
                "RED signal.error_path_async_safety: invalid-argument signal "
                "path called non-async-signal-safe vsnprintf %d time(s)\n",
                vsnprintf_calls);
        return 1;
    }
    return 0;
}

static void test_signal_fastpath_contract_63(void)
{
    int ok;

    ok = run_child_expect_result(child_resolve_failure_retry, NULL, 0, 0);
    if (!ok) {
        fprintf(stderr,
                "FAIL signal.resolve_failure_retry: red test failed (see "
                "child diagnostic above)\n");
    }
    CHECK(ok == 1);

    ok = run_child_expect_result(child_error_path_async_safety, NULL, 0, 0);
    if (!ok) {
        fprintf(stderr,
                "FAIL signal.error_path_async_safety: red test failed (see "
                "child diagnostic above)\n");
    }
    CHECK(ok == 1);
}

int main(void)
{
    char tmp_template[] = "/tmp/weft-signal-unit.XXXXXX";
    char *tmpdir;
    char guest_src[512], guest_so[512], log_path[512], raw_path[512];
    char guest_reenter_src[512], guest_reenter_so[512];
    char cmd[2048];
    struct case_args args;
    int executable = 1;
    char skip_reason[512];

    test_invalid_args();
    test_lock_order_config();
    test_signal_fastpath_contract_63();
    test_d2_signal_engine_bridge_contract();

    if (!load_api()) {
        fprintf(stderr, "FAIL: cannot load libweft.so/A PI from build dir\n");
        return 1;
    }
    tmpdir = mkdtemp(tmp_template);
    if (!tmpdir) {
        fprintf(stderr, "FAIL: mkdtemp: %s\n", strerror(errno));
        return 1;
    }
    if (!test_engine_available(skip_reason, sizeof(skip_reason))) {
        printf("[SKIP] signal.forward: %s\n", skip_reason);
        g_skipped++;
        executable = 0;
    } else if (!test_zig_available()) {
        printf("[SKIP] signal.forward: zig not available (set "
               "WEFT_FORCE_NO_ZIG to force)\n");
        g_skipped++;
        executable = 0;
    }
    snprintf(guest_src, sizeof(guest_src), "%s/guest_signal.c", tmpdir);
    snprintf(guest_so, sizeof(guest_so), "%s/guest_signal.so", tmpdir);
    snprintf(guest_reenter_src, sizeof(guest_reenter_src),
             "%s/guest_reenter.c", tmpdir);
    snprintf(guest_reenter_so, sizeof(guest_reenter_so),
             "%s/guest_reenter.so", tmpdir);
    snprintf(log_path, sizeof(log_path), "%s/crash.log", tmpdir);
    snprintf(raw_path, sizeof(raw_path), "%s/raw.txt", tmpdir);
    if (executable) {
    {
        FILE *f = fopen(guest_src, "w");
        if (!f) {
            fprintf(stderr, "FAIL: cannot create guest source\n");
            return 1;
        }
        fputs("#define _GNU_SOURCE\n"
              "#include <errno.h>\n"
              "#include <signal.h>\n"
              "#include <stdint.h>\n"
              "#include <string.h>\n"
              "#include <ucontext.h>\n"
              "#include <unistd.h>\n"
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
              "}\n"
              "static void guest_usr1_leave_dummy(int sig) { (void)sig; }\n"
              "__attribute__((noinline, visibility(\"default\")))\n"
              "int guest_install_usr1_leave_handler(void) {\n"
              "    struct sigaction sa;\n"
              "    memset(&sa, 0, sizeof(sa));\n"
              "    sa.sa_handler = guest_usr1_leave_dummy;\n"
              "    sigemptyset(&sa.sa_mask);\n"
              "    return sigaction(SIGUSR1, &sa, 0);\n"
              "}\n"
              "volatile unsigned long guest_ud2_rsp;\n"
              "__attribute__((noinline, visibility(\"default\")))\n"
              "void guest_exec_ud2(void) {\n"
              "    unsigned long sp;\n"
              "    __asm__ __volatile__(\"mov %%rsp, %0\" : \"=r\"(sp));\n"
              "    guest_ud2_rsp = sp;\n"
              "    __asm__ __volatile__(\"movabs $0x1122334455667788, %%rax\\n\\tud2\"\n"
              "                         ::: \"rax\", \"memory\");\n"
              "}\n"
              "__attribute__((noinline, visibility(\"default\")))\n"
              "int guest_set_usr1_siginfo_null(void) {\n"
              "    struct sigaction sa;\n"
              "    memset(&sa, 0, sizeof(sa));\n"
              "    sa.sa_sigaction = NULL;\n"
              "    sa.sa_flags = SA_SIGINFO;\n"
              "    sigemptyset(&sa.sa_mask);\n"
              "    if (sigaction(SIGUSR1, &sa, NULL) != 0)\n"
              "        return -errno;\n"
              "    return 0;\n"
              "}\n"
              "static void guest_trap_dummy(int sig) { (void)sig; }\n"
              "__attribute__((noinline, visibility(\"default\")))\n"
              "int guest_prepare_sigtrap_default(void) {\n"
              "    struct sigaction sa;\n"
              "    struct sigaction def;\n"
              "    memset(&sa, 0, sizeof(sa));\n"
              "    sa.sa_handler = guest_trap_dummy;\n"
              "    sigemptyset(&sa.sa_mask);\n"
              "    if (sigaction(SIGTRAP, &sa, NULL) != 0)\n"
              "        return -errno;\n"
              "    memset(&def, 0, sizeof(def));\n"
              "    def.sa_handler = SIG_DFL;\n"
              "    sigemptyset(&def.sa_mask);\n"
              "    if (sigaction(SIGTRAP, &def, NULL) != 0)\n"
              "        return -errno;\n"
              "    return 0;\n"
              "}\n"
              "__attribute__((noinline, visibility(\"default\")))\n"
              "void guest_exec_trap(void) {\n"
              "    __asm__ __volatile__(\"int $3\");\n"
              "}\n"
              "static void guest_siginfo_ill_handler(int sig, siginfo_t *info, void *uctx) {\n"
              "    ucontext_t *uc;\n"
              "    unsigned long pc;\n"
              "    unsigned long sp;\n"
              "    unsigned long lo;\n"
              "    if (sig != SIGILL || info == NULL || uctx == NULL)\n"
              "        _exit(78);\n"
              "    uc = (ucontext_t *)uctx;\n"
              "#if defined(__x86_64__)\n"
              "    pc = (unsigned long)uc->uc_mcontext.gregs[REG_RIP];\n"
              "    sp = (unsigned long)uc->uc_mcontext.gregs[REG_RSP];\n"
              "#else\n"
              "    pc = 0;\n"
              "    sp = 0;\n"
              "#endif\n"
              "    lo = (unsigned long)(uintptr_t)&guest_exec_ud2;\n"
              "    if (pc >= lo && pc < lo + 64 && sp != 0 &&\n"
              "        sp == (unsigned long)guest_ud2_rsp)\n"
              "        _exit(77);\n"
              "    _exit(79);\n"
              "}\n"
              "__attribute__((noinline, visibility(\"default\")))\n"
              "int guest_ud2_with_siginfo_handler(void) {\n"
              "    struct sigaction sa;\n"
              "    memset(&sa, 0, sizeof(sa));\n"
              "    sa.sa_sigaction = guest_siginfo_ill_handler;\n"
              "    sa.sa_flags = SA_SIGINFO;\n"
              "    sigemptyset(&sa.sa_mask);\n"
              "    if (sigaction(SIGILL, &sa, NULL) != 0)\n"
              "        return -errno;\n"
              "    guest_exec_ud2();\n"
              "    return 0;\n"
              "}\n", f);
        fclose(f);
    }
    snprintf(cmd, sizeof(cmd),
             "zig cc -target x86_64-linux-gnu -shared -fPIC -O2 -o '%s' '%s' 2>/dev/null",
             guest_so, guest_src);
    if (system(cmd) != 0) {
        fprintf(stderr, "FAIL signal.forward: zig cc failed for signal integration fixture\n");
        g_fail++;
        executable = 0;
    }
    if (executable) {
        FILE *f = fopen(guest_reenter_src, "w");
        if (!f) {
            fprintf(stderr, "FAIL: cannot create reentry guest source\n");
            return 1;
        }
        fputs("#define _GNU_SOURCE\n"
              "#include <stdint.h>\n"
              "extern int guest_host_reenter_probe(void);\n"
              "static volatile int g_enabled;\n"
              "__attribute__((visibility(\"default\")))\n"
              "void guest_enable_fini_reenter(void) { g_enabled = 1; }\n"
              "__attribute__((destructor)) static void guest_fini_reenter(void) {\n"
              "    if (g_enabled)\n"
              "        (void)guest_host_reenter_probe();\n"
              "}\n", f);
        fclose(f);
        snprintf(cmd, sizeof(cmd),
                 "zig cc -target x86_64-linux-gnu -shared -fPIC -O2 -o "
                 "'%s' '%s' 2>/dev/null",
                 guest_reenter_so, guest_reenter_src);
        if (system(cmd) != 0) {
            fprintf(stderr,
                    "FAIL signal.forward: zig cc failed for reentry guest\n");
            g_fail++;
            executable = 0;
        }
    }
    }

    if (executable) {
        args.guest = guest_so;
        args.guest_reenter = guest_reenter_so;
        args.log_path = log_path;
        args.raw_path = raw_path;

        CHECK(run_child_expect_result(child_preserve_and_restore, &args, 0, 0) == 1);
        CHECK(run_child_expect_result(child_conditional_restore, &args, 0, 0) == 1);
        CHECK(run_child_expect_result(child_restore_after_guest_sync_handler, &args, 0, 0) == 1);
        CHECK(run_child_expect_result(child_guest_async_handler_restored, &args, 0, 0) == 1);
        CHECK(run_child_expect_result(child_guest_siginfo_null_restored, &args, 0, 0) == 1);
        CHECK(run_child_expect_result(child_host_flags_mask_preserved, &args, 0, 0) == 1);
        CHECK(run_child_expect_result(child_guest_siginfo_handler_uc, &args, 1, 77) == 1);
        CHECK(run_child_expect_result(child_host_dispatch_live_handler, &args, 1, 73) == 1);
        CHECK(run_child_expect_exit_diag(child_emit_signal_default, &args, 60,
                                         "signal_forward.emit_signal_siginfo_uc_default") == 1);
        CHECK(run_child_expect_exit_diag(child_emit_signal_host_dispatch, &args, 60,
                                         "signal_forward.emit_signal_siginfo_uc_host_dispatch") == 1);
        CHECK(run_child_expect_result(child_host_dispatch_mode, &args, 1, 45) == 1);
        CHECK(run_child_expect_result(child_host_chain_host_fault, &args, 1, 48) == 1);
        CHECK(run_child_expect_result(child_host_chain_guest_crash, &args, 1, 42) == 1);
        CHECK(run_child_expect_result(child_host_chain_guest_crash, &args, 1, 42) == 1);
        CHECK(run_child_expect_result(child_teardown_rejects_public_entries,
                                      &args, 0, 0) == 1);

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

    printf("signal forward tests: %d passed, %d failed, %d skipped\n", g_pass,
           g_fail, g_skipped);
    if (g_fail != 0)
        return 1;
    return g_skipped > 0 ? WEFT_TEST_SKIP_RETURN_CODE : 0;
}
