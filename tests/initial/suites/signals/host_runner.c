/*
 * Host runner for the Weft signals/crash diagnostics suite (task 6.3a).
 *
 * Contract cases (see openspec/changes/weft-generic-nbl design D6 and the
 * weft-runtime profile "信号协同与宿主共存"):
 *   1. Pre-installed SIGUSR1/SIGTERM host handlers survive weft_load/unload;
 *      signals raised by the host still reach those handlers.
 *   2. Pre-installed SIGSEGV host handler (crashpad simulation) is invoked via
 *      the chain when an uncaught guest fault occurs; the handler controls
 *      process termination (_exit(42)).
 *   3. After weft_unload the host's original SIGSEGV handler still works.
 *   4. host_dispatch_signal=1: host keeps its handlers, weft_handle_signal()
 *      reports unhandled (non-zero) for a host-context fault, and the host
 *      handler chain stays installed.
 *   5. host_dispatch_signal=1: a guest SIGSEGV delivered to the host handler,
 *      which forwards it to weft_handle_signal(), returns non-zero and falls
 *      back to host-controlled termination (_exit(45)).
 *   6. guest installs its own SIGUSR1 handler and raise(SIGUSR1) is delivered.
 *   7. guest raise(SIGUSR1) reaches a host-installed handler (not swallowed).
 *   8. Guest illegal access in an isolated child produces a log containing the
 *      guest instruction address, ELF path and symbol/offset information.
 *
 * Usage: host_runner <guest.so> <tmp_dir> [--no-fork]
 */
#define _GNU_SOURCE

#include <ctype.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#include "weft.h"
#include "common.h"

struct test_env {
    const char *guest_path;
    const char *tmp_dir;
    const char *log_path;
    const char *raw_path;
};

static volatile sig_atomic_t g_usr1_count;
static volatile sig_atomic_t g_term_count;
static volatile sig_atomic_t g_segv_exit_code = 42;

static weft_ctx *g_dispatch_ctx;
static volatile sig_atomic_t g_dispatch_host_called;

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

static const char *err_or_unknown(weft_ctx *w)
{
    const char *e = weft_dlerror(w);
    return (e != NULL && e[0] != '\0') ? e : "(no weft_dlerror)";
}

static void usr1_handler(int sig)
{
    (void)sig;
    g_usr1_count++;
}

static void term_handler(int sig)
{
    (void)sig;
    g_term_count++;
}

static void exit_segv_handler(int sig, siginfo_t *info, void *uc)
{
    (void)sig;
    if (info == NULL || uc == NULL)
        _exit(56);
    _exit((int)g_segv_exit_code);
}

/* Task 6.1: SA_SIGINFO ucontext contract for EmitSignal.  Exit 60 when valid,
 * 61 on NULL ucontext, 62 on invalid siginfo, 63/64/65 when PC/SP/RAX do not
 * carry the guest fault context. */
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

static void trap_old_handler(int sig)
{
    (void)sig;
    _exit(71);
}

static void trap_new_handler(int sig)
{
    (void)sig;
    _exit(73);
}

static void dispatch_segv_handler(int sig, siginfo_t *info, void *vctx)
{
    int rc;

    g_dispatch_host_called = 1;
    if (info == NULL || vctx == NULL)
        _exit(44);
    rc = weft_handle_signal(g_dispatch_ctx, sig, info, (ucontext_t *)vctx);
    if (rc == WEFT_SIGNAL_HANDLED)
        _exit(46);
    if (rc == WEFT_SIGNAL_UNHANDLED)
        _exit(45);
    _exit(44);
}

static int install_basic_handler(int sig, void (*handler)(int))
{
    struct sigaction sa;

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    return sigaction(sig, &sa, NULL);
}

static int install_siginfo_handler(int sig,
                                   void (*handler)(int, siginfo_t *, void *))
{
    struct sigaction sa;

    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_SIGINFO;
    return sigaction(sig, &sa, NULL);
}

static void make_default_config(weft_config *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->dynarec = -1;
    cfg->trace = 0;
    cfg->exit_policy = WEFT_EXIT_LINUX;
    cfg->struct_size = sizeof(*cfg);
    cfg->abi_version = WEFT_ABI_VERSION;
}

static void write_raw_address(const char *path, const void *addr)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    char buf[32];
    int n;

    if (fd < 0)
        return;
    n = snprintf(buf, sizeof(buf), "%llx\n",
                 (unsigned long long)(uintptr_t)addr);
    if (n > 0) {
        ssize_t ignored = write(fd, buf, (size_t)n);
        (void)ignored;
    }
    close(fd);
}

#define CHILD_FAIL(case_name, ...)                       \
    do {                                                 \
        TEST_FAIL(case_name, __VA_ARGS__);               \
        fflush(stdout);                                  \
        return 1;                                        \
    } while (0)

#define CHILD_REQUIRE(cond, case_name, ...)              \
    do {                                                 \
        if (!(cond)) {                                   \
            CHILD_FAIL(case_name, __VA_ARGS__);          \
        }                                                \
    } while (0)

/* ------------------------------------------------------------------ */
/* Case 1: SIGUSR1/SIGTERM host handlers must not be touched.         */
/* ------------------------------------------------------------------ */
static int child_host_handlers_preserved(struct test_env *env)
{
    const char *name = "signals.host_sigusr1_sigterm_preserved";
    weft_config cfg;
    weft_ctx *w;
    struct sigaction cur;

    (void)env;
    g_usr1_count = 0;
    g_term_count = 0;

    CHILD_REQUIRE(install_basic_handler(SIGUSR1, usr1_handler) == 0, name,
                  "failed to install host SIGUSR1 handler: %s", strerror(errno));
    CHILD_REQUIRE(install_basic_handler(SIGTERM, term_handler) == 0, name,
                  "failed to install host SIGTERM handler: %s", strerror(errno));

    make_default_config(&cfg);
    w = weft_load(&cfg);
    CHILD_REQUIRE(w != NULL, name, "weft_load returned NULL");

    raise(SIGUSR1);
    raise(SIGTERM);
    CHILD_REQUIRE(g_usr1_count == 1, name,
                  "host SIGUSR1 handler called %d times after weft_load, expected 1",
                  (int)g_usr1_count);
    CHILD_REQUIRE(g_term_count == 1, name,
                  "host SIGTERM handler called %d times after weft_load, expected 1",
                  (int)g_term_count);

    CHILD_REQUIRE(sigaction(SIGUSR1, NULL, &cur) == 0 &&
                      cur.sa_handler == usr1_handler,
                  name, "Weft replaced the host SIGUSR1 disposition");
    CHILD_REQUIRE(sigaction(SIGTERM, NULL, &cur) == 0 &&
                      cur.sa_handler == term_handler,
                  name, "Weft replaced the host SIGTERM disposition");

    weft_unload(w);

    CHILD_REQUIRE(sigaction(SIGUSR1, NULL, &cur) == 0 &&
                      cur.sa_handler == usr1_handler,
                  name, "unload changed the host SIGUSR1 disposition");
    CHILD_REQUIRE(sigaction(SIGTERM, NULL, &cur) == 0 &&
                      cur.sa_handler == term_handler,
                  name, "unload changed the host SIGTERM disposition");

    raise(SIGUSR1);
    raise(SIGTERM);
    CHILD_REQUIRE(g_usr1_count == 2 && g_term_count == 2, name,
                  "host handlers after unload: usr1=%d term=%d, expected 2/2",
                  (int)g_usr1_count, (int)g_term_count);

    return 0;
}

/* ------------------------------------------------------------------ */
/* Task 6.1: guest-modified async handler must be restored on unload, */
/* and an untouched SIGTERM disposition must remain unchanged.        */
/* ------------------------------------------------------------------ */
static int child_guest_async_handler_restored(struct test_env *env)
{
    const char *name = "signals.guest_async_handler_restored";
    weft_config cfg;
    weft_ctx *w;
    void *h;
    void *stub;
    int (*fn)(void);
    struct sigaction cur;
    int ret;

    g_usr1_count = 0;
    g_term_count = 0;
    CHILD_REQUIRE(install_basic_handler(SIGUSR1, usr1_handler) == 0, name,
                  "failed to install host SIGUSR1 handler: %s",
                  strerror(errno));
    CHILD_REQUIRE(install_basic_handler(SIGTERM, term_handler) == 0, name,
                  "failed to install host SIGTERM handler: %s",
                  strerror(errno));

    make_default_config(&cfg);
    w = weft_load(&cfg);
    CHILD_REQUIRE(w != NULL, name, "weft_load returned NULL");

    h = weft_dlopen(w, env->guest_path, RTLD_NOW);
    CHILD_REQUIRE(h != NULL, name, "weft_dlopen(%s) failed: %s",
                  env->guest_path, err_or_unknown(w));
    stub = weft_dlsym_with_signature(w, h, "guest_install_usr1_leave_handler",
                                     "iFv");
    CHILD_REQUIRE(stub != NULL, name,
                  "weft_dlsym_with_signature(guest_install_usr1_leave_handler) failed: %s",
                  err_or_unknown(w));
    memcpy(&fn, &stub, sizeof(fn));
    ret = fn();
    CHILD_REQUIRE(ret == 0, name,
                  "guest sigaction(SIGUSR1) failed with %d", ret);

    CHILD_REQUIRE(sigaction(SIGUSR1, NULL, &cur) == 0, name,
                  "sigaction query SIGUSR1 failed: %s", strerror(errno));
    CHILD_REQUIRE(!((cur.sa_flags & SA_SIGINFO) == 0 &&
                    cur.sa_handler == usr1_handler),
                  name, "guest did not replace SIGUSR1 disposition");

    CHILD_REQUIRE(weft_dlclose(w, h) == WEFT_OK, name, "weft_dlclose failed");
    CHILD_REQUIRE(weft_unload(w) == WEFT_OK, name, "weft_unload failed");

    CHILD_REQUIRE(sigaction(SIGUSR1, NULL, &cur) == 0, name,
                  "sigaction query SIGUSR1 after unload failed: %s",
                  strerror(errno));
    CHILD_REQUIRE((cur.sa_flags & SA_SIGINFO) == 0 &&
                      cur.sa_handler == usr1_handler,
                  name,
                  "host original SIGUSR1 handler was not restored after unload "
                  "(handler=%p flags=0x%x)",
                  (void *)cur.sa_handler, cur.sa_flags);
    CHILD_REQUIRE(sigaction(SIGTERM, NULL, &cur) == 0, name,
                  "sigaction query SIGTERM after unload failed: %s",
                  strerror(errno));
    CHILD_REQUIRE((cur.sa_flags & SA_SIGINFO) == 0 &&
                      cur.sa_handler == term_handler,
                  name,
                  "untouched SIGTERM handler changed by load/unload "
                  "(handler=%p flags=0x%x, expected %p)",
                  (void *)cur.sa_handler, cur.sa_flags,
                  (void *)term_handler);

    raise(SIGUSR1);
    raise(SIGTERM);
    CHILD_REQUIRE(g_usr1_count == 1 && g_term_count == 1, name,
                  "host handlers after unload: usr1=%d term=%d, expected 1/1",
                  (int)g_usr1_count, (int)g_term_count);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Task 6.1: EmitSignal(SIGILL) + host SA_SIGINFO handler (default and */
/* host_dispatch modes).  Default currently passes NULL ucontext;      */
/* host_dispatch currently bypasses host handler via SIG_DFL+raise.    */
/* ------------------------------------------------------------------ */
static int child_emit_signal_common(struct test_env *env, int host_dispatch,
                                    const char *name)
{
    weft_config cfg;
    weft_ctx *w;
    void *h;
    void *stub;
    void *raw_ud2;
    void *raw_rsp;
    void (*fn)(void);

    CHILD_REQUIRE(install_siginfo_handler(SIGILL, sigill_ucontext_handler) == 0,
                  name, "failed to install host SIGILL handler: %s",
                  strerror(errno));

    make_default_config(&cfg);
    cfg.dynarec = 0; /* interpreter UD2 path calls EmitSignal() */
    cfg.host_dispatch_signal = host_dispatch;
    cfg.log_path = env->log_path;
    w = weft_load(&cfg);
    CHILD_REQUIRE(w != NULL, name, "weft_load returned NULL");

    h = weft_dlopen(w, env->guest_path, RTLD_NOW);
    CHILD_REQUIRE(h != NULL, name, "weft_dlopen(%s) failed: %s",
                  env->guest_path, err_or_unknown(w));
    raw_ud2 = weft_dlsym(w, h, "guest_exec_ud2");
    raw_rsp = weft_dlsym(w, h, "guest_ud2_rsp");
    CHILD_REQUIRE(raw_ud2 != NULL && raw_rsp != NULL, name,
                  "weft_dlsym raw guest_exec_ud2/guest_ud2_rsp failed");
    g_expected_ud2_pc = (uintptr_t)raw_ud2;
    g_expected_ud2_sp = (volatile unsigned long *)raw_rsp;
    stub = weft_dlsym_with_signature(w, h, "guest_exec_ud2", "vFv");
    CHILD_REQUIRE(stub != NULL, name,
                  "weft_dlsym_with_signature(guest_exec_ud2) failed: %s",
                  err_or_unknown(w));
    memcpy(&fn, &stub, sizeof(fn));
    fn();
    CHILD_FAIL(name, "guest_exec_ud2 returned without raising EmitSignal");
    return 0;
}

static int child_guest_siginfo_null_restored(struct test_env *env)
{
    const char *name = "signals.guest_siginfo_null_restored";
    weft_config cfg;
    weft_ctx *w;
    void *h;
    void *stub;
    int (*fn)(void);
    struct sigaction cur;
    int ret;

    CHILD_REQUIRE(install_basic_handler(SIGUSR1, usr1_handler) == 0, name,
                  "install host SIGUSR1 handler: %s", strerror(errno));
    make_default_config(&cfg);
    w = weft_load(&cfg);
    CHILD_REQUIRE(w != NULL, name, "weft_load returned NULL");
    h = weft_dlopen(w, env->guest_path, RTLD_NOW);
    CHILD_REQUIRE(h != NULL, name, "weft_dlopen failed: %s", err_or_unknown(w));
    stub = weft_dlsym_with_signature(w, h, "guest_set_usr1_siginfo_null",
                                     "iFv");
    CHILD_REQUIRE(stub != NULL, name, "dlsym sigaction-null helper failed: %s",
                  err_or_unknown(w));
    memcpy(&fn, &stub, sizeof(fn));
    ret = fn();
    CHILD_REQUIRE(ret == 0, name, "guest SA_SIGINFO+NULL sigaction failed: %d",
                  ret);
    CHILD_REQUIRE(sigaction(SIGUSR1, NULL, &cur) == 0, name,
                  "query SIGUSR1: %s", strerror(errno));
    CHILD_REQUIRE((cur.sa_flags & SA_SIGINFO) != 0 && cur.sa_sigaction == NULL,
                  name, "guest SA_SIGINFO+NULL disposition not visible "
                        "(flags=0x%x handler=%p)",
                  cur.sa_flags, (void *)cur.sa_sigaction);
    CHILD_REQUIRE(weft_dlclose(w, h) == WEFT_OK, name, "dlclose failed");
    CHILD_REQUIRE(weft_unload(w) == WEFT_OK, name, "unload failed");
    CHILD_REQUIRE(sigaction(SIGUSR1, NULL, &cur) == 0, name,
                  "query SIGUSR1 after unload: %s", strerror(errno));
    CHILD_REQUIRE((cur.sa_flags & SA_SIGINFO) == 0 &&
                      cur.sa_handler == usr1_handler,
                  name, "SA_SIGINFO+NULL guest write did not restore host "
                        "handler (flags=0x%x handler=%p)",
                  cur.sa_flags, (void *)cur.sa_handler);
    return 0;
}

static int child_host_flags_mask_preserved(struct test_env *env)
{
    const char *name = "signals.host_flags_mask_preserved";
    weft_config cfg;
    weft_ctx *w;
    void *h;
    void *stub;
    int (*fn)(void);
    struct sigaction host_sa;
    struct sigaction cur;
    struct sigaction segv_cur;
    struct sigaction segv_edited;
    struct sigaction segv_after;
    int ret;

    CHILD_REQUIRE(install_basic_handler(SIGUSR1, usr1_handler) == 0, name,
                  "install host SIGUSR1 handler: %s", strerror(errno));
    CHILD_REQUIRE(install_siginfo_handler(SIGSEGV, exit_segv_handler) == 0,
                  name, "install host SIGSEGV handler: %s", strerror(errno));
    make_default_config(&cfg);
    w = weft_load(&cfg);
    CHILD_REQUIRE(w != NULL, name, "weft_load returned NULL");
    h = weft_dlopen(w, env->guest_path, RTLD_NOW);
    CHILD_REQUIRE(h != NULL, name, "weft_dlopen failed: %s", err_or_unknown(w));
    stub = weft_dlsym_with_signature(w, h, "guest_set_usr1_siginfo_null",
                                     "iFv");
    CHILD_REQUIRE(stub != NULL, name, "dlsym guest_set_usr1_siginfo_null failed");
    memcpy(&fn, &stub, sizeof(fn));
    ret = fn();
    CHILD_REQUIRE(ret == 0, name, "guest sigaction failed: %d", ret);

    /* Host keeps the same Weft-written handler value (SA_SIGINFO+NULL) but
     * changes flags and mask; unload must leave these host edits intact. */
    memset(&host_sa, 0, sizeof(host_sa));
    host_sa.sa_sigaction = NULL;
    host_sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigemptyset(&host_sa.sa_mask);
    sigaddset(&host_sa.sa_mask, SIGUSR2);
    CHILD_REQUIRE(sigaction(SIGUSR1, &host_sa, NULL) == 0, name,
                  "host re-install SIGUSR1: %s", strerror(errno));
    memset(&cur, 0, sizeof(cur));
    CHILD_REQUIRE(sigaction(SIGUSR1, NULL, &cur) == 0, name,
                  "query host-edited SIGUSR1");
    CHILD_REQUIRE((cur.sa_flags & SA_SIGINFO) != 0 && cur.sa_sigaction == NULL &&
                      (cur.sa_flags & SA_RESTART) != 0 &&
                      sigismember(&cur.sa_mask, SIGUSR2) == 1,
                  name, "host SIGUSR1 edit not visible before unload");

    /* Same non-NULL engine handler pointer, host edits flags/mask: unload must
     * not treat it as unchanged and restore the original host disposition. */
    memset(&segv_cur, 0, sizeof(segv_cur));
    CHILD_REQUIRE(sigaction(SIGSEGV, NULL, &segv_cur) == 0, name,
                  "query engine SIGSEGV disposition");
    CHILD_REQUIRE((segv_cur.sa_flags & SA_SIGINFO) != 0 &&
                      segv_cur.sa_sigaction != NULL,
                  name, "engine SIGSEGV handler not SA_SIGINFO");
    segv_edited = segv_cur;
    segv_edited.sa_flags &= ~SA_RESTART;
    sigemptyset(&segv_edited.sa_mask);
    sigaddset(&segv_edited.sa_mask, SIGUSR2);
    CHILD_REQUIRE(sigaction(SIGSEGV, &segv_edited, NULL) == 0, name,
                  "host edit engine SIGSEGV flags/mask");

    CHILD_REQUIRE(weft_dlclose(w, h) == WEFT_OK, name, "dlclose failed");
    CHILD_REQUIRE(weft_unload(w) == WEFT_OK, name, "unload failed");
    memset(&cur, 0, sizeof(cur));
    CHILD_REQUIRE(sigaction(SIGUSR1, NULL, &cur) == 0, name,
                  "query SIGUSR1 after unload: %s", strerror(errno));
    CHILD_REQUIRE((cur.sa_flags & SA_SIGINFO) != 0 && cur.sa_sigaction == NULL &&
                      (cur.sa_flags & SA_RESTART) != 0 &&
                      sigismember(&cur.sa_mask, SIGUSR2) == 1,
                  name, "unload overwrote host flags/mask change "
                        "(flags=0x%x handler=%p)",
                  cur.sa_flags, (void *)cur.sa_sigaction);
    memset(&segv_after, 0, sizeof(segv_after));
    CHILD_REQUIRE(sigaction(SIGSEGV, NULL, &segv_after) == 0, name,
                  "query SIGSEGV after unload: %s", strerror(errno));
    CHILD_REQUIRE((segv_after.sa_flags & SA_SIGINFO) != 0 &&
                      segv_after.sa_sigaction == segv_cur.sa_sigaction &&
                      (segv_after.sa_flags & SA_RESTART) == 0 &&
                      sigismember(&segv_after.sa_mask, SIGUSR2) == 1,
                  name, "unload overwrote host engine-handler flags/mask edit");
    return 0;
}

static int child_host_dispatch_live_handler(struct test_env *env)
{
    const char *name = "signals.host_dispatch_live_handler";
    weft_config cfg;
    weft_ctx *w;
    void *h;
    void *stub;
    int (*prep_fn)(void);
    void (*trap_fn)(void);
    int ret;

    CHILD_REQUIRE(install_basic_handler(SIGTRAP, trap_old_handler) == 0, name,
                  "install old SIGTRAP handler: %s", strerror(errno));
    make_default_config(&cfg);
    cfg.host_dispatch_signal = 1;
    cfg.dynarec = 0;
    w = weft_load(&cfg);
    CHILD_REQUIRE(w != NULL, name, "weft_load returned NULL");
    h = weft_dlopen(w, env->guest_path, RTLD_NOW);
    CHILD_REQUIRE(h != NULL, name, "weft_dlopen failed: %s", err_or_unknown(w));
    stub = weft_dlsym_with_signature(w, h, "guest_prepare_sigtrap_default",
                                     "iFv");
    CHILD_REQUIRE(stub != NULL, name,
                  "dlsym guest_prepare_sigtrap_default failed: %s",
                  err_or_unknown(w));
    memcpy(&prep_fn, &stub, sizeof(prep_fn));
    ret = prep_fn();
    CHILD_REQUIRE(ret == 0, name, "guest SIGTRAP modify/restore failed: %d",
                  ret);

    /* Host replaces the handler after guest's modification saved the original;
     * host_dispatch chain fallback must query and invoke this new handler. */
    CHILD_REQUIRE(install_basic_handler(SIGTRAP, trap_new_handler) == 0, name,
                  "install new SIGTRAP handler: %s", strerror(errno));
    stub = weft_dlsym_with_signature(w, h, "guest_exec_trap", "vFv");
    CHILD_REQUIRE(stub != NULL, name, "dlsym guest_exec_trap failed: %s",
                  err_or_unknown(w));
    memcpy(&trap_fn, &stub, sizeof(trap_fn));
    trap_fn();
    CHILD_FAIL(name, "guest_exec_trap returned without EmitSignal");
    return 0;
}

static int child_guest_siginfo_handler_uc(struct test_env *env)
{
    const char *name = "signals.guest_siginfo_handler_uc";
    weft_config cfg;
    weft_ctx *w;
    void *h;
    void *stub;
    int (*fn)(void);

    make_default_config(&cfg);
    cfg.dynarec = 0; /* interpreter UD2 path builds guest ucontext */
    w = weft_load(&cfg);
    CHILD_REQUIRE(w != NULL, name, "weft_load returned NULL");
    h = weft_dlopen(w, env->guest_path, RTLD_NOW);
    CHILD_REQUIRE(h != NULL, name, "weft_dlopen failed: %s", err_or_unknown(w));
    stub = weft_dlsym_with_signature(w, h, "guest_ud2_with_siginfo_handler",
                                     "iFv");
    CHILD_REQUIRE(stub != NULL, name,
                  "dlsym guest_ud2_with_siginfo_handler failed: %s",
                  err_or_unknown(w));
    memcpy(&fn, &stub, sizeof(fn));
    fn();
    CHILD_FAIL(name, "guest_ud2_with_siginfo_handler returned without handler");
    return 0;
}

static int child_emit_signal_default(struct test_env *env)
{
    return child_emit_signal_common(env, 0,
                                    "signals.emit_signal_siginfo_uc_default");
}

static int child_emit_signal_host_dispatch(struct test_env *env)
{
    return child_emit_signal_common(
        env, 1, "signals.emit_signal_siginfo_uc_host_dispatch");
}

/* ------------------------------------------------------------------ */
/* Case 2: guest uncaught SIGSEGV chains to host SIGSEGV handler.     */
/* ------------------------------------------------------------------ */
static int child_sigsegv_chain(struct test_env *env)
{
    const char *name = "signals.host_sigsegv_chain";
    weft_config cfg;
    weft_ctx *w;
    void *h;
    void *stub;
    void (*fn)(void);

    g_segv_exit_code = 42;
    CHILD_REQUIRE(install_siginfo_handler(SIGSEGV, exit_segv_handler) == 0,
                  name, "failed to install host SIGSEGV handler: %s",
                  strerror(errno));

    make_default_config(&cfg);
    w = weft_load(&cfg);
    CHILD_REQUIRE(w != NULL, name, "weft_load returned NULL");

    h = weft_dlopen(w, env->guest_path, RTLD_NOW);
    CHILD_REQUIRE(h != NULL, name, "weft_dlopen(%s) failed: %s",
                  env->guest_path, err_or_unknown(w));

    stub = weft_dlsym_with_signature(w, h, "guest_crash_invalid_access", "vFv");
    CHILD_REQUIRE(stub != NULL, name,
                  "weft_dlsym_with_signature(guest_crash_invalid_access) failed: %s",
                  err_or_unknown(w));

    memcpy(&fn, &stub, sizeof(fn));
    fn();

    CHILD_FAIL(name,
               "guest_crash_invalid_access returned without raising SIGSEGV");
}

/* ------------------------------------------------------------------ */
/* Case 3: after unload, the host's original SIGSEGV handler works.   */
/* ------------------------------------------------------------------ */
static int child_sigsegv_after_unload(struct test_env *env)
{
    const char *name = "signals.host_sigsegv_after_unload";
    weft_config cfg;
    weft_ctx *w;
    struct sigaction cur;
    volatile int *bad;

    (void)env;
    g_segv_exit_code = 43;
    CHILD_REQUIRE(install_siginfo_handler(SIGSEGV, exit_segv_handler) == 0,
                  name, "failed to install host SIGSEGV handler: %s",
                  strerror(errno));

    make_default_config(&cfg);
    w = weft_load(&cfg);
    CHILD_REQUIRE(w != NULL, name, "weft_load returned NULL");

    {
        int unload_rc = weft_unload(w);
        CHILD_REQUIRE(unload_rc == WEFT_OK, name,
                      "weft_unload failed with rc=%d", unload_rc);
    }

    CHILD_REQUIRE(sigaction(SIGSEGV, NULL, &cur) == 0 &&
                      (cur.sa_flags & SA_SIGINFO) != 0 &&
                      cur.sa_sigaction == exit_segv_handler,
                  name, "host SIGSEGV handler was not restored after unload");

    bad = (volatile int *)(uintptr_t)0x1000;
    *bad = 1;

    CHILD_FAIL(name, "illegal host access returned without SIGSEGV");
}

/* ------------------------------------------------------------------ */
/* Case 4: host_dispatch mode, unhandled signal returns non-zero.     */
/* ------------------------------------------------------------------ */
static int child_host_dispatch_unhandled(struct test_env *env)
{
    const char *name = "signals.host_dispatch_unhandled";
    weft_config cfg;
    weft_ctx *w;
    struct sigaction cur;
    siginfo_t si;
    ucontext_t uc;
    int rc;

    g_usr1_count = 0;
    g_segv_exit_code = 50;

    CHILD_REQUIRE(install_basic_handler(SIGUSR1, usr1_handler) == 0,
                  name, "failed to install host SIGUSR1 handler: %s",
                  strerror(errno));
    CHILD_REQUIRE(install_siginfo_handler(SIGSEGV, exit_segv_handler) == 0,
                  name, "failed to install host SIGSEGV handler: %s",
                  strerror(errno));

    make_default_config(&cfg);
    cfg.host_dispatch_signal = 1;
    cfg.log_path = env->log_path;
    w = weft_load(&cfg);
    CHILD_REQUIRE(w != NULL, name, "weft_load returned NULL");

    raise(SIGUSR1);
    CHILD_REQUIRE(g_usr1_count == 1, name,
                  "host SIGUSR1 handler called %d times in host_dispatch mode, expected 1",
                  (int)g_usr1_count);

    CHILD_REQUIRE(sigaction(SIGSEGV, NULL, &cur) == 0 &&
                      (cur.sa_flags & SA_SIGINFO) != 0 &&
                      cur.sa_sigaction == exit_segv_handler,
                  name, "host_dispatch mode replaced the host SIGSEGV handler");

    memset(&si, 0, sizeof(si));
    si.si_signo = SIGSEGV;
    si.si_code = SEGV_MAPERR;
    si.si_addr = (void *)(uintptr_t)0x10;
    memset(&uc, 0, sizeof(uc));
    CHILD_REQUIRE(getcontext(&uc) == 0, name,
                  "getcontext failed: %s", strerror(errno));

    rc = weft_handle_signal(w, SIGSEGV, &si, &uc);
    CHILD_REQUIRE(rc == WEFT_SIGNAL_UNHANDLED, name,
                  "weft_handle_signal returned %d for an unhandled host-context fault; expected WEFT_SIGNAL_UNHANDLED (1)",
                  rc);

    CHILD_REQUIRE(sigaction(SIGSEGV, NULL, &cur) == 0 &&
                      (cur.sa_flags & SA_SIGINFO) != 0 &&
                      cur.sa_sigaction == exit_segv_handler,
                  name, "weft_handle_signal replaced the host SIGSEGV chain");

    weft_unload(w);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Case 5: host_dispatch mode, host forwards guest SIGSEGV to Weft,   */
/*   Weft reports unhandled and host falls back to _exit(45).         */
/* ------------------------------------------------------------------ */
static int child_host_dispatch_guest_crash(struct test_env *env)
{
    const char *name = "signals.host_dispatch_guest_crash_forward";
    weft_config cfg;
    weft_ctx *w;
    void *h;
    void *stub;
    void (*fn)(void);

    g_dispatch_ctx = NULL;
    g_dispatch_host_called = 0;

    CHILD_REQUIRE(install_siginfo_handler(SIGSEGV, dispatch_segv_handler) == 0,
                  name, "failed to install host dispatch SIGSEGV handler: %s",
                  strerror(errno));

    make_default_config(&cfg);
    cfg.host_dispatch_signal = 1;
    cfg.log_path = env->log_path;
    w = weft_load(&cfg);
    CHILD_REQUIRE(w != NULL, name, "weft_load returned NULL");
    g_dispatch_ctx = w;

    h = weft_dlopen(w, env->guest_path, RTLD_NOW);
    CHILD_REQUIRE(h != NULL, name, "weft_dlopen(%s) failed: %s",
                  env->guest_path, err_or_unknown(w));

    stub = weft_dlsym_with_signature(w, h, "guest_crash_invalid_access", "vFv");
    CHILD_REQUIRE(stub != NULL, name,
                  "weft_dlsym_with_signature(guest_crash_invalid_access) failed: %s",
                  err_or_unknown(w));

    memcpy(&fn, &stub, sizeof(fn));
    fn();

    CHILD_FAIL(name,
               "guest_crash_invalid_access returned without raising SIGSEGV");
}

/* ------------------------------------------------------------------ */
/* Case 6: guest installs its own SIGUSR1 handler and raises it.      */
/* ------------------------------------------------------------------ */
static int child_guest_self_handler(struct test_env *env)
{
    const char *name = "signals.guest_raise_self_handler";
    weft_config cfg;
    weft_ctx *w;
    void *h;
    void *stub;
    int (*fn)(void);
    int ret;

    make_default_config(&cfg);
    w = weft_load(&cfg);
    CHILD_REQUIRE(w != NULL, name, "weft_load returned NULL");

    h = weft_dlopen(w, env->guest_path, RTLD_NOW);
    CHILD_REQUIRE(h != NULL, name, "weft_dlopen(%s) failed: %s",
                  env->guest_path, err_or_unknown(w));

    stub = weft_dlsym_with_signature(w, h, "guest_sigusr1_self_test", "iFv");
    CHILD_REQUIRE(stub != NULL, name,
                  "weft_dlsym_with_signature(guest_sigusr1_self_test) failed: %s",
                  err_or_unknown(w));

    memcpy(&fn, &stub, sizeof(fn));
    ret = fn();
    CHILD_REQUIRE(ret == 1, name,
                  "guest_sigusr1_self_test returned %d, expected 1 (guest handler run once)",
                  ret);

    weft_dlclose(w, h);
    weft_unload(w);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Case 7: guest raise(SIGUSR1) reaches the host's handler.           */
/* ------------------------------------------------------------------ */
static int child_guest_raise_host_handler(struct test_env *env)
{
    const char *name = "signals.guest_raise_host_handler";
    weft_config cfg;
    weft_ctx *w;
    void *h;
    void *stub;
    int (*fn)(void);
    int ret;

    g_usr1_count = 0;
    CHILD_REQUIRE(install_basic_handler(SIGUSR1, usr1_handler) == 0,
                  name, "failed to install host SIGUSR1 handler: %s",
                  strerror(errno));

    make_default_config(&cfg);
    w = weft_load(&cfg);
    CHILD_REQUIRE(w != NULL, name, "weft_load returned NULL");

    h = weft_dlopen(w, env->guest_path, RTLD_NOW);
    CHILD_REQUIRE(h != NULL, name, "weft_dlopen(%s) failed: %s",
                  env->guest_path, err_or_unknown(w));

    stub = weft_dlsym_with_signature(w, h, "guest_raise_sigusr1", "iFv");
    CHILD_REQUIRE(stub != NULL, name,
                  "weft_dlsym_with_signature(guest_raise_sigusr1) failed: %s",
                  err_or_unknown(w));

    memcpy(&fn, &stub, sizeof(fn));
    ret = fn();
    CHILD_REQUIRE(ret == 0, name, "guest_raise_sigusr1 returned %d", ret);
    CHILD_REQUIRE(g_usr1_count == 1, name,
                  "host SIGUSR1 handler called %d times for guest raise(), expected 1",
                  (int)g_usr1_count);

    weft_dlclose(w, h);
    weft_unload(w);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Case 8: guest illegal access logs guest PC/ELF/symbol diagnostics. */
/* ------------------------------------------------------------------ */
static int child_crash_log(struct test_env *env)
{
    const char *name = "signals.crash_log_diagnostics";
    weft_config cfg;
    weft_ctx *w;
    void *h;
    void *stub;
    void *raw;
    void (*fn)(void);

    make_default_config(&cfg);
    cfg.log_path = env->log_path;
    w = weft_load(&cfg);
    CHILD_REQUIRE(w != NULL, name, "weft_load returned NULL");

    h = weft_dlopen(w, env->guest_path, RTLD_NOW);
    CHILD_REQUIRE(h != NULL, name, "weft_dlopen(%s) failed: %s",
                  env->guest_path, err_or_unknown(w));

    raw = weft_dlsym(w, h, "guest_crash_invalid_access");
    CHILD_REQUIRE(raw != NULL, name,
                  "weft_dlsym(guest_crash_invalid_access) returned NULL");
    write_raw_address(env->raw_path, raw);

    stub = weft_dlsym_with_signature(w, h, "guest_crash_invalid_access", "vFv");
    CHILD_REQUIRE(stub != NULL, name,
                  "weft_dlsym_with_signature(guest_crash_invalid_access) failed: %s",
                  err_or_unknown(w));
    CHILD_REQUIRE(raw != stub, name,
                  "weft_dlsym raw address %p must differ from callable host stub %p",
                  raw, stub);
    {
        Dl_info dli;
        memset(&dli, 0, sizeof(dli));
        CHILD_REQUIRE(dladdr(raw, &dli) == 0, name,
                      "weft_dlsym raw address %p resolves to host symbol %s; "
                      "raw guest address must not be directly callable from the host",
                      raw, dli.dli_fname ? dli.dli_fname : "(unknown)");
    }

    memcpy(&fn, &stub, sizeof(fn));
    fn();

    CHILD_FAIL(name,
               "guest_crash_invalid_access returned without raising SIGSEGV");
}

/* ------------------------------------------------------------------ */
/* Parent-side helpers                                                */
/* ------------------------------------------------------------------ */

static int wait_child_timeout(pid_t pid, int *status, int timeout_s)
{
    struct timespec start;
    struct timespec now;
    struct timespec pause_ts;

    pause_ts.tv_sec = 0;
    pause_ts.tv_nsec = 10 * 1000 * 1000;
    clock_gettime(CLOCK_MONOTONIC, &start);

    for (;;) {
        pid_t r = waitpid(pid, status, WNOHANG);
        if (r == pid) {
            if (WIFSIGNALED(*status))
                (void)kill(-pid, SIGKILL);
            return 0;
        }
        if (r < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        clock_gettime(CLOCK_MONOTONIC, &now);
        if ((now.tv_sec - start.tv_sec) +
                (now.tv_nsec - start.tv_nsec) / 1000000000.0 >=
            (double)timeout_s) {
            (void)kill(-pid, SIGKILL);
            (void)kill(pid, SIGKILL);
            while (waitpid(pid, status, 0) < 0 && errno == EINTR)
                ;
            (void)kill(-pid, SIGKILL);
            return 1;
        }
        nanosleep(&pause_ts, NULL);
    }
}

static int case_timeout_seconds(void)
{
    const char *env = getenv("WEFT_SIGNALS_CASE_TIMEOUT");
    if (env != NULL && env[0] != '\0') {
        int v = atoi(env);
        if (v > 0 && v <= 120)
            return v;
    }
    env = getenv("WEFT_CASE_TIMEOUT");
    if (env != NULL && env[0] != '\0') {
        int v = atoi(env);
        if (v > 0 && v <= 120)
            return v;
    }
    return 15;
}

static int run_normal_case(const char *name,
                           int (*body)(struct test_env *),
                           struct test_env *env, int no_fork)
{
    pid_t pid;
    int status = 0;
    int rc;

    if (no_fork) {
        rc = body(env);
        if (rc == 0) {
            TEST_PASS(name);
            return 0;
        }
        return 1;
    }

    fflush(stdout);
    pid = fork();
    if (pid < 0) {
        TEST_FAIL(name, "fork failed: %s", strerror(errno));
        return 1;
    }
    if (pid == 0) {
        (void)setpgid(0, 0);
        rc = body(env);
        fflush(stdout);
        _exit(rc);
    }
    (void)setpgid(pid, pid);

    rc = wait_child_timeout(pid, &status, case_timeout_seconds());
    if (rc == 1) {
        TEST_FAIL(name, "timed out after %d seconds (child killed)",
                  case_timeout_seconds());
        return 1;
    }
    if (rc < 0) {
        TEST_FAIL(name, "waitpid failed: %s", strerror(errno));
        return 1;
    }
    if (WIFSIGNALED(status)) {
        TEST_FAIL(name, "isolated child killed by signal %d",
                  WTERMSIG(status));
        return 1;
    }
    if (!WIFEXITED(status)) {
        TEST_FAIL(name, "isolated child did not exit normally (status=0x%x)",
                  status);
        return 1;
    }
    if (WEXITSTATUS(status) == 0) {
        TEST_PASS(name);
        return 0;
    }
    if (WEXITSTATUS(status) == 1) {
        /* Child printed a detailed [FAIL] line via common.h. */
        return 1;
    }
    TEST_FAIL(name, "isolated child exited with unexpected code %d",
              WEXITSTATUS(status));
    return 1;
}

static int run_expect_exit_case(const char *name,
                                int (*body)(struct test_env *),
                                struct test_env *env, int no_fork,
                                int expected_code)
{
    pid_t pid;
    int status = 0;
    int rc;

    if (no_fork) {
        rc = body(env);
        if (rc == expected_code)
            return 0;
        if (rc != 0)
            TEST_FAIL(name, "no-fork case returned %d (expected controlled exit %d)",
                      rc, expected_code);
        return 1;
    }

    fflush(stdout);
    pid = fork();
    if (pid < 0) {
        TEST_FAIL(name, "fork failed: %s", strerror(errno));
        return 1;
    }
    if (pid == 0) {
        (void)setpgid(0, 0);
        rc = body(env);
        fflush(stdout);
        _exit(rc);
    }
    (void)setpgid(pid, pid);

    rc = wait_child_timeout(pid, &status, case_timeout_seconds());
    if (rc == 1) {
        TEST_FAIL(name, "timed out after %d seconds (expected handler exit %d)",
                  case_timeout_seconds(), expected_code);
        return 1;
    }
    if (rc < 0) {
        TEST_FAIL(name, "waitpid failed: %s", strerror(errno));
        return 1;
    }
    if (WIFSIGNALED(status)) {
        TEST_FAIL(name,
                  "child was killed by signal %d; expected host SIGSEGV handler to exit %d",
                  WTERMSIG(status), expected_code);
        return 1;
    }
    if (!WIFEXITED(status)) {
        TEST_FAIL(name, "child did not exit normally (status=0x%x)", status);
        return 1;
    }
    if (WEXITSTATUS(status) == expected_code) {
        TEST_PASS(name);
        return 0;
    }
    if (WEXITSTATUS(status) == 1) {
        /* Child printed a detailed [FAIL] line. */
        return 1;
    }
    TEST_FAIL(name, "expected controlled handler exit %d, got exit %d",
              expected_code, WEXITSTATUS(status));
    return 1;
}

static char *read_whole_file(const char *path, size_t *out_len)
{
    FILE *f = fopen(path, "rb");
    char *buf;
    long sz;
    size_t n;

    if (f == NULL)
        return NULL;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    sz = ftell(f);
    if (sz < 0) {
        fclose(f);
        return NULL;
    }
    rewind(f);
    buf = (char *)malloc((size_t)sz + 1);
    if (buf == NULL) {
        fclose(f);
        return NULL;
    }
    n = fread(buf, 1, (size_t)sz, f);
    buf[n] = '\0';
    fclose(f);
    if (out_len != NULL)
        *out_len = n;
    return buf;
}

static int log_has_address_in_range(const char *log, unsigned long long lo,
                                    unsigned long long hi)
{
    const char *p = log;

    while (*p != '\0') {
        const char *q;
        unsigned long long v = 0;
        int digits = 0;

        if (p[0] != '0' || (p[1] != 'x' && p[1] != 'X')) {
            p++;
            continue;
        }
        q = p + 2;
        while (isxdigit((unsigned char)*q) && digits < 16) {
            int c = (unsigned char)*q;
            int d;
            if (c >= '0' && c <= '9')
                d = c - '0';
            else if (c >= 'a' && c <= 'f')
                d = c - 'a' + 10;
            else
                d = c - 'A' + 10;
            v = (v << 4) | (unsigned long long)d;
            q++;
            digits++;
        }
        if (digits > 0 && v >= lo && v < hi)
            return 1;
        p += 2;
    }
    return 0;
}

static int log_has_symbol_or_offset(const char *log)
{
    if (strstr(log, "guest_crash_invalid_access") != NULL)
        return 1;
    if (strcasestr(log, "offset") != NULL)
        return 1;
    if (strstr(log, "+0x") != NULL || strstr(log, "+0X") != NULL)
        return 1;
    return 0;
}

static int run_crash_log_case(const char *name,
                              int (*body)(struct test_env *),
                              struct test_env *env, int no_fork)
{
    pid_t pid;
    int status = 0;
    int rc;
    int failed = 0;
    char *log = NULL;
    size_t log_len = 0;
    unsigned long long raw = 0;
    char *raw_text = NULL;
    const char *guest_base;
    int child_crashed = 0;

    unlink(env->log_path);
    unlink(env->raw_path);

    if (no_fork) {
        rc = body(env);
        if (rc == 0) {
            TEST_FAIL(name, "guest crash returned normally in no-fork mode");
            return 1;
        }
        /* fall through to log inspection; body may have crashed process */
    } else {
        fflush(stdout);
        pid = fork();
        if (pid < 0) {
            TEST_FAIL(name, "fork failed: %s", strerror(errno));
            return 1;
        }
        if (pid == 0) {
            (void)setpgid(0, 0);
            rc = body(env);
            fflush(stdout);
            _exit(rc);
        }
        (void)setpgid(pid, pid);

        rc = wait_child_timeout(pid, &status, case_timeout_seconds());
        if (rc == 1) {
            TEST_FAIL(name, "timed out after %d seconds (guest crash hung)",
                      case_timeout_seconds());
            return 1;
        }
        if (rc < 0) {
            TEST_FAIL(name, "waitpid failed: %s", strerror(errno));
            return 1;
        }
        if (WIFSIGNALED(status)) {
            int sig = WTERMSIG(status);
            if (sig == SIGSEGV || sig == SIGBUS || sig == SIGABRT)
                child_crashed = 1;
            else {
                TEST_FAIL(name, "child killed by unexpected signal %d", sig);
                failed = 1;
            }
        } else if (WIFEXITED(status)) {
            int code = WEXITSTATUS(status);
            if (code == 0) {
                TEST_FAIL(name, "guest crash did not terminate child (exit 0)");
                failed = 1;
            } else if (code == 1) {
                /* Child printed detailed failure (e.g. weft_load/dlopen failed). */
                failed = 1;
            } else {
                child_crashed = 1;
            }
        } else {
            TEST_FAIL(name, "child did not exit normally (status=0x%x)", status);
            failed = 1;
        }
    }

    if (!child_crashed && !no_fork)
        return 1;

    log = read_whole_file(env->log_path, &log_len);
    if (log == NULL) {
        TEST_FAIL(name, "diagnostic log file was not created: %s",
                  env->log_path);
        return 1;
    }
    if (log_len == 0) {
        TEST_FAIL(name, "diagnostic log file is empty: %s", env->log_path);
        free(log);
        return 1;
    }

    guest_base = strrchr(env->guest_path, '/');
    guest_base = (guest_base != NULL) ? guest_base + 1 : env->guest_path;
    if (strstr(log, guest_base) == NULL &&
        strstr(log, env->guest_path) == NULL) {
        TEST_FAIL(name, "diagnostic log does not contain guest ELF path/name (%s)",
                  guest_base);
        failed = 1;
    }

    raw_text = read_whole_file(env->raw_path, NULL);
    if (raw_text != NULL && raw_text[0] != '\0') {
        raw = strtoull(raw_text, NULL, 16);
    }
    if (raw != 0) {
        if (!log_has_address_in_range(log, raw, raw + 0x1000)) {
            TEST_FAIL(name,
                      "diagnostic log has no guest instruction address in [0x%llx, 0x%llx)",
                      raw, raw + 0x1000);
            failed = 1;
        }
    } else {
        int i;
        int found_hex = 0;
        for (i = 0; log[i] != '\0'; i++) {
            if (log[i] == '0' && (log[i + 1] == 'x' || log[i + 1] == 'X')) {
                if (isxdigit((unsigned char)log[i + 2]) &&
                    isxdigit((unsigned char)log[i + 3]) &&
                    isxdigit((unsigned char)log[i + 4]) &&
                    isxdigit((unsigned char)log[i + 5])) {
                    found_hex = 1;
                    break;
                }
            }
        }
        if (!found_hex) {
            TEST_FAIL(name, "diagnostic log contains no hex address string");
            failed = 1;
        }
    }

    if (!log_has_symbol_or_offset(log)) {
        TEST_FAIL(name,
                  "diagnostic log has neither guest symbol name nor offset information");
        failed = 1;
    }

    free(raw_text);
    free(log);

    if (failed)
        return 1;
    TEST_PASS(name);
    return 0;
}

int main(int argc, char **argv)
{
    struct test_env env;
    int no_fork = 0;
    int i;
    int failures = 0;
    static char log_path[1024];
    static char raw_path[1024];

    if (argc < 3) {
        fprintf(stderr, "Usage: %s <guest.so> <tmp_dir> [--no-fork]\n",
                argv[0]);
        return 2;
    }

    for (i = 3; i < argc; i++) {
        if (strcmp(argv[i], "--no-fork") == 0)
            no_fork = 1;
        else {
            fprintf(stderr, "unknown argument: %s\n", argv[i]);
            return 2;
        }
    }
    {
        const char *nf = getenv("WEFT_NO_FORK");
        if (nf != NULL && nf[0] != '\0' && strcmp(nf, "0") != 0)
            no_fork = 1;
    }

    snprintf(log_path, sizeof(log_path), "%s/crash.log", argv[2]);
    snprintf(raw_path, sizeof(raw_path), "%s/raw.txt", argv[2]);

    env.guest_path = argv[1];
    env.tmp_dir = argv[2];
    env.log_path = log_path;
    env.raw_path = raw_path;

    failures += run_normal_case("signals.host_sigusr1_sigterm_preserved",
                                child_host_handlers_preserved, &env, no_fork);

    failures += run_normal_case("signals.guest_async_handler_restored",
                                child_guest_async_handler_restored, &env,
                                no_fork);

    failures += run_normal_case("signals.guest_siginfo_null_restored",
                                child_guest_siginfo_null_restored, &env,
                                no_fork);

    failures += run_normal_case("signals.host_flags_mask_preserved",
                                child_host_flags_mask_preserved, &env,
                                no_fork);

    failures += run_expect_exit_case("signals.guest_siginfo_handler_uc",
                                     child_guest_siginfo_handler_uc, &env,
                                     no_fork, 77);

    failures += run_expect_exit_case("signals.host_dispatch_live_handler",
                                     child_host_dispatch_live_handler, &env,
                                     no_fork, 73);

    failures += run_expect_exit_case("signals.emit_signal_siginfo_uc_default",
                                     child_emit_signal_default, &env, no_fork,
                                     60);

    failures += run_expect_exit_case(
        "signals.emit_signal_siginfo_uc_host_dispatch",
        child_emit_signal_host_dispatch, &env, no_fork, 60);

    failures += run_expect_exit_case("signals.host_sigsegv_chain",
                                     child_sigsegv_chain, &env, no_fork, 42);

    failures += run_expect_exit_case("signals.host_sigsegv_after_unload",
                                     child_sigsegv_after_unload, &env,
                                     no_fork, 43);

    failures += run_normal_case("signals.host_dispatch_unhandled",
                                child_host_dispatch_unhandled, &env, no_fork);

    failures += run_expect_exit_case("signals.host_dispatch_guest_crash_forward",
                                     child_host_dispatch_guest_crash, &env,
                                     no_fork, 45);

    failures += run_normal_case("signals.guest_raise_self_handler",
                                child_guest_self_handler, &env, no_fork);

    failures += run_normal_case("signals.guest_raise_host_handler",
                                child_guest_raise_host_handler, &env, no_fork);

    failures += run_crash_log_case("signals.crash_log_diagnostics",
                                   child_crash_log, &env, no_fork);

    if (failures == 0)
        return 0;
    return 1;
}
