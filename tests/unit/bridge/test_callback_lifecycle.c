/*
 * Task 3.1 red contract: callback state/registry lifetime across
 * concurrent dispatch/resolver and weft_callback_ctx_destroy.
 *
 * The test binary provides strong definitions of all 13 weft_engine_*
 * symbols so weft_load() resolves a complete mock engine without loading
 * libweft-engine.so. The mock records the resolver/dispatcher hooks installed
 * by callback_api.c and lets the test re-enter them the way the real engine
 * would while/after weft_callback_ctx_destroy() tears down the registry.
 *
 * Contract exercised by this red test (handoff to 3.3/3.4):
 *   - the first hostfunc registration installs the engine resolver and
 *     dispatcher hooks (the mock engine asserts non-NULL captured hooks);
 *   - an entry pointer returned by the registry remains valid until a safe
 *     point/epoch even if unregister+prune or ctx destroy races with a reader
 *     (3.3 must implement deferred/epoch reclaim or an equivalent);
 *   - weft_callback_ctx_destroy() is idempotent and may either return after
 *     blocking in-flight resolver/dispatch calls drain, or defer reclamation;
 *   - after destroy completes, stale resolver/dispatcher user pointers must
 *     fail safely (no crash, no successful resolution/dispatch), and an
 *     in-flight dispatch that fails must report a clean lifecycle error rather
 *     than dereferencing a freed/poisoned signature object.
 *
 * Every potentially crashing probe runs in a forked child process group with
 * alarm(20), a parent wait timeout and kill(-pid, SIGKILL) cleanup, so a
 * use-after-free/crash/timeout is reported as a FAIL assertion with exit or
 * signal diagnostics instead of killing the whole unit test executable.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "runtime/weft_runtime.h"
#include "sig/weft_sig.h"
#include "stub/weft_stub.h"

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

/* ------------------------------------------------------------------------- */
/* Mock engine (all 13 entry points, strong definitions)                     */
/* ------------------------------------------------------------------------- */

static pthread_mutex_t g_eng_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_engine_token;
static int g_bridge_token;
static int g_handle_token;
static atomic_int g_cleanup_calls;
static atomic_int g_gate_invalidate;
static atomic_int g_invalidate_entered;
static atomic_int g_invalidate_release;

static void sleep_ms(int ms);

static weft_engine_symbol_resolver_fn g_resolver_fn;
static void *g_resolver_user;
static weft_engine_callback_dispatch_fn g_dispatcher_fn;
static void *g_dispatcher_user;
static const void *g_last_host_entry;
static uint32_t g_last_token;
static uint32_t g_mock_bridge_token;
static atomic_int g_retarget_mode;
static atomic_int g_reverse_token_order;
static atomic_int g_make_bridge_calls;
static atomic_int g_invalidate_calls;

#define MOCK_BRIDGE_MAX 256
static const void *g_bridge_hosts[MOCK_BRIDGE_MAX];
static uint32_t g_bridge_tokens[MOCK_BRIDGE_MAX];
static int g_bridge_valids[MOCK_BRIDGE_MAX];
static int g_bridge_count;

static void mock_engine_reset(void)
{
    pthread_mutex_lock(&g_eng_mu);
    g_resolver_fn = NULL;
    g_resolver_user = NULL;
    g_dispatcher_fn = NULL;
    g_dispatcher_user = NULL;
    g_last_host_entry = NULL;
    g_last_token = 0;
    g_mock_bridge_token = 0;
    memset(g_bridge_hosts, 0, sizeof(g_bridge_hosts));
    memset(g_bridge_tokens, 0, sizeof(g_bridge_tokens));
    memset(g_bridge_valids, 0, sizeof(g_bridge_valids));
    g_bridge_count = 0;
    pthread_mutex_unlock(&g_eng_mu);
    atomic_store(&g_retarget_mode, 0);
    atomic_store(&g_reverse_token_order, 0);
    atomic_store(&g_make_bridge_calls, 0);
    atomic_store(&g_invalidate_calls, 0);
    atomic_store(&g_cleanup_calls, 0);
    atomic_store(&g_gate_invalidate, 0);
    atomic_store(&g_invalidate_entered, 0);
    atomic_store(&g_invalidate_release, 0);
}

static uint32_t mock_engine_token(void)
{
    uint32_t token;

    pthread_mutex_lock(&g_eng_mu);
    token = g_mock_bridge_token;
    pthread_mutex_unlock(&g_eng_mu);
    return token;
}

static void mock_get_engine_bridge(const void *host_entry, uint32_t *token,
                                   int *valid)
{
    int i;

    if (token)
        *token = 0;
    if (valid)
        *valid = 0;
    pthread_mutex_lock(&g_eng_mu);
    for (i = 0; i < g_bridge_count; i++) {
        if (g_bridge_hosts[i] == host_entry) {
            if (token)
                *token = g_bridge_tokens[i];
            if (valid)
                *valid = g_bridge_valids[i];
            break;
        }
    }
    pthread_mutex_unlock(&g_eng_mu);
}

static void mock_capture_hooks(weft_engine_symbol_resolver_fn *res_fn,
                               void **res_user,
                               weft_engine_callback_dispatch_fn *disp_fn,
                               void **disp_user)
{
    pthread_mutex_lock(&g_eng_mu);
    if (res_fn)
        *res_fn = g_resolver_fn;
    if (res_user)
        *res_user = g_resolver_user;
    if (disp_fn)
        *disp_fn = g_dispatcher_fn;
    if (disp_user)
        *disp_user = g_dispatcher_user;
    pthread_mutex_unlock(&g_eng_mu);
}

static void mock_get_last_bridge(const void **host_entry, uint32_t *token)
{
    pthread_mutex_lock(&g_eng_mu);
    if (host_entry)
        *host_entry = g_last_host_entry;
    if (token)
        *token = g_last_token;
    pthread_mutex_unlock(&g_eng_mu);
}

int weft_engine_init(const weft_engine_config *cfg, weft_engine **out)
{
    (void)cfg;
    if (out == NULL)
        return WEFT_ERR_INVALID;
    *out = (weft_engine *)(void *)&g_engine_token;
    return WEFT_OK;
}

void weft_engine_cleanup(weft_engine *e)
{
    (void)e;
    atomic_fetch_add(&g_cleanup_calls, 1);
}

void *weft_engine_dlopen(weft_engine *e, const char *path, int mode)
{
    (void)e;
    (void)path;
    (void)mode;
    return (void *)&g_handle_token;
}

void *weft_engine_dlsym(weft_engine *e, void *handle, const char *name)
{
    (void)e;
    (void)handle;
    (void)name;
    return (void *)&g_handle_token;
}

int weft_engine_dlclose(weft_engine *e, void *handle)
{
    (void)e;
    (void)handle;
    return WEFT_OK;
}

int weft_engine_dlinfo(weft_engine *e, void *handle, int req, void *arg)
{
    (void)e;
    (void)handle;
    (void)req;
    (void)arg;
    return WEFT_OK;
}

const char *weft_engine_dlerror(weft_engine *e)
{
    (void)e;
    return "mock engine error";
}

int weft_engine_call(weft_engine *e, void *entry, weft_guest_regs *regs)
{
    (void)e;
    (void)entry;
    if (regs)
        regs->rax = 0;
    return WEFT_OK;
}

void *weft_engine_make_callback_bridge(weft_engine *e, const void *host_entry,
                                       const char *signature, uint32_t token)
{
    int n;
    int i;

    (void)e;
    (void)signature;
    pthread_mutex_lock(&g_eng_mu);
    g_last_host_entry = host_entry;
    g_last_token = token;
    g_mock_bridge_token = token;
    for (i = 0; i < g_bridge_count; i++) {
        if (g_bridge_hosts[i] == host_entry)
            break;
    }
    if (i == g_bridge_count && g_bridge_count < MOCK_BRIDGE_MAX) {
        g_bridge_hosts[g_bridge_count] = host_entry;
        i = g_bridge_count++;
    }
    if (i < g_bridge_count) {
        g_bridge_tokens[i] = token;
        g_bridge_valids[i] = 1;
    }
    pthread_mutex_unlock(&g_eng_mu);
    n = atomic_fetch_add(&g_make_bridge_calls, 1) + 1;
    if (atomic_load_explicit(&g_retarget_mode, memory_order_acquire)) {
        if (n == 1) {
            /* Let the second concurrent registration reach make_bridge with
             * its own token before the first caller publishes registry state. */
            while (atomic_load_explicit(&g_make_bridge_calls,
                                        memory_order_acquire) < 2)
                sleep_ms(1);
        } else if (n == 2) {
            /* Keep this token active in the mock engine after the first
             * caller has published its registry token, reproducing the
             * token split unless the winner/retarget path reconciles it. */
            sleep_ms(100);
        }
    }
    if (atomic_load_explicit(&g_reverse_token_order, memory_order_acquire) &&
        (token & 1u) != 0) {
        /* Deterministic out-of-order publication: a lower (odd) token's first
         * make_bridge is delayed so the later higher token publishes first. */
        sleep_ms(20);
    }
    return (void *)&g_bridge_token;
}

int weft_engine_set_symbol_resolver(weft_engine *e, void *fn, void *user)
{
    (void)e;
    pthread_mutex_lock(&g_eng_mu);
    g_resolver_fn = (weft_engine_symbol_resolver_fn)fn;
    g_resolver_user = fn != NULL ? user : NULL;
    pthread_mutex_unlock(&g_eng_mu);
    return WEFT_OK;
}

int weft_engine_set_callback_dispatcher(
    weft_engine *e, weft_engine_callback_dispatch_fn fn, void *user)
{
    (void)e;
    pthread_mutex_lock(&g_eng_mu);
    g_dispatcher_fn = fn;
    g_dispatcher_user = fn != NULL ? user : NULL;
    pthread_mutex_unlock(&g_eng_mu);
    return WEFT_OK;
}

int weft_engine_invalidate_callback_bridge(weft_engine *e,
                                           const void *host_entry,
                                           const char *signature)
{
    int i;

    (void)e;
    (void)signature;
    pthread_mutex_lock(&g_eng_mu);
    for (i = 0; i < g_bridge_count; i++) {
        if (g_bridge_hosts[i] == host_entry)
            g_bridge_valids[i] = 0;
    }
    pthread_mutex_unlock(&g_eng_mu);
    atomic_fetch_add(&g_invalidate_calls, 1);
    if (atomic_load_explicit(&g_gate_invalidate, memory_order_acquire)) {
        atomic_store_explicit(&g_invalidate_entered, 1, memory_order_release);
        while (!atomic_load_explicit(&g_invalidate_release,
                                     memory_order_acquire))
            sleep_ms(1);
    }
    return WEFT_OK;
}

int weft_engine_handle_signal(weft_engine *e, int sig, siginfo_t *info,
                              ucontext_t *uc)
{
    (void)e;
    (void)sig;
    (void)info;
    (void)uc;
    return WEFT_SIGNAL_UNHANDLED;
}

/* ------------------------------------------------------------------------- */
/* Fork isolation + timing helpers                                           */
/* ------------------------------------------------------------------------- */

static uint64_t monotonic_ms(void);
static void sleep_ms(int ms);

static int run_child_probe(const char *name, int (*fn)(void))
{
    pid_t pid = fork();
    int status = 0;
    uint64_t deadline;
    int timed_out = 0;

    if (pid < 0) {
        fprintf(stderr, "FAIL child probe %s: fork failed\n", name);
        return 0;
    }
    if (pid == 0) {
        int rc;
        (void)setpgid(0, 0);
        alarm(20);
        rc = fn();
        _exit(rc);
    }
    (void)setpgid(pid, pid);
    deadline = monotonic_ms() + 30000;
    for (;;) {
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid)
            break;
        if (r < 0) {
            fprintf(stderr, "FAIL child probe %s: waitpid failed\n", name);
            return 0;
        }
        if (monotonic_ms() >= deadline) {
            timed_out = 1;
            (void)kill(-pid, SIGKILL);
            (void)kill(pid, SIGKILL);
            (void)waitpid(pid, &status, 0);
            break;
        }
        sleep_ms(1);
    }
    (void)kill(-pid, SIGKILL);
    if (timed_out) {
        fprintf(stderr, "FAIL child probe %s: timed out\n", name);
        return 0;
    }
    if (WIFEXITED(status)) {
        if (WEXITSTATUS(status) != 0) {
            fprintf(stderr, "FAIL child probe %s: exit=%d\n", name,
                    WEXITSTATUS(status));
            return 0;
        }
        return 1;
    }
    if (WIFSIGNALED(status))
        fprintf(stderr, "FAIL child probe %s: signal=%d\n", name,
                WTERMSIG(status));
    else
        fprintf(stderr, "FAIL child probe %s: abnormal status=%d\n", name,
                status);
    return 0;
}

/* A safe failure after concurrent teardown must be an explicit lifecycle
 * error (closing/tombstoned/invalidated/not found/busy/...), not a corrupted
 * ABI/layout diagnostic produced by reading a freed, heap-poisoned object. */
static int is_clean_lifecycle_error(const char *err)
{
    static const char *const needles[] = {
        "closing",     "tombstone",      "unregist",      "not registered",
        "destroyed",   "invalidat",      "not initialized", "busy",
        "unloaded",    "unknown token",  "not found",     "closed",
        "shutting",    "shutdown",       "unavailable",   "invalid argument",
        NULL
    };
    size_t i;

    if (err == NULL)
        return 0;
    if (strstr(err, "unknown type kind") != NULL ||
        strstr(err, "1094795585") != NULL)
        return 0;
    if (err[0] == '\0')
        return 0;
    for (i = 0; needles[i] != NULL; i++) {
        if (strstr(err, needles[i]) != NULL)
            return 1;
    }
    return 0;
}

static int clean_dispatch_failure(int rc, const char *err)
{
    if (rc == WEFT_OK)
        return 1;
    if (err != NULL && err[0] != '\0')
        return is_clean_lifecycle_error(err);
    return rc == WEFT_ERR_BUSY || rc == WEFT_ERR_NOT_FOUND ||
           rc == WEFT_ERR_NOT_INIT;
}

static int call_stale_dispatcher(weft_engine_callback_dispatch_fn fn,
                                 void *user, const void *host_entry,
                                 uint32_t token)
{
    weft_guest_regs in_regs;
    weft_guest_regs out_regs;
    unsigned char x87[16];
    uint32_t flags = 0;
    char err[256];
    int rc;

    memset(&in_regs, 0, sizeof(in_regs));
    memset(&out_regs, 0, sizeof(out_regs));
    memset(x87, 0, sizeof(x87));
    err[0] = '\0';
    rc = fn(user, host_entry, "iFi", token, &in_regs, &out_regs, x87, &flags,
            err, sizeof(err));
    return rc != WEFT_OK && clean_dispatch_failure(rc, err);
}

static int call_stale_resolver(weft_engine_symbol_resolver_fn fn, void *user,
                               const char *name)
{
    uintptr_t addr = 0;
    char err[128];
    int rc;

    err[0] = '\0';
    rc = fn(user, name, "probe", WEFT_SYMBOL_KIND_FUNC, &addr, NULL, NULL,
            err, sizeof(err));
    return rc != WEFT_OK && addr == 0;
}

static uint64_t monotonic_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static void sleep_ms(int ms)
{
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}

/* Reclaim and poison freed heap chunks so a stale entry pointer is
 * observably corrupted even without AddressSanitizer. */
static void *g_groom_bufs[192];
static size_t g_groom_count;

static void groom_freed_heap(void)
{
    size_t sz;

    g_groom_count = 0;
    for (sz = 8; sz <= 1024 && g_groom_count < 160; sz += 8) {
        void *p = malloc(sz);
        if (p != NULL) {
            memset(p, 0x41, sz);
            g_groom_bufs[g_groom_count++] = p;
        }
    }
    for (; sz <= 4096 && g_groom_count < 192; sz *= 2) {
        void *p = malloc(sz);
        if (p != NULL) {
            memset(p, 0x41, sz);
            g_groom_bufs[g_groom_count++] = p;
        }
    }
}

static void release_groomed_heap(void)
{
    while (g_groom_count > 0)
        free(g_groom_bufs[--g_groom_count]);
}

/* ------------------------------------------------------------------------- */
/* Probe 1: in-flight dispatcher vs weft_callback_ctx_destroy                */
/* ------------------------------------------------------------------------- */

static atomic_int g_block_entered;
static atomic_int g_block_release;
static atomic_int g_host_calls;

static int blocking_host(int x)
{
    uint64_t deadline;

    atomic_fetch_add(&g_host_calls, 1);
    atomic_store(&g_block_entered, 1);
    deadline = monotonic_ms() + 5000;
    while (!atomic_load_explicit(&g_block_release, memory_order_acquire)) {
        if (monotonic_ms() >= deadline)
            return -1;
        sleep_ms(1);
    }
    return x + 1;
}

typedef struct inflight_dispatch_arg {
    weft_engine_callback_dispatch_fn fn;
    void *user;
    const void *host_entry;
    uint32_t token;
    int rc;
    char err[256];
} inflight_dispatch_arg;

static void *inflight_dispatch_thread(void *opaque)
{
    inflight_dispatch_arg *a = (inflight_dispatch_arg *)opaque;
    weft_guest_regs in_regs;
    weft_guest_regs out_regs;
    unsigned char x87[16];
    uint32_t flags = 0;

    memset(&in_regs, 0, sizeof(in_regs));
    memset(&out_regs, 0, sizeof(out_regs));
    memset(x87, 0, sizeof(x87));
    a->err[0] = '\0';
    in_regs.rdi = 7;
    a->rc = a->fn(a->user, a->host_entry, "iFi", a->token, &in_regs,
                  &out_regs, x87, &flags, a->err, sizeof(a->err));
    return NULL;
}

typedef struct inflight_destroy_arg {
    weft_ctx *w;
    atomic_int done;
} inflight_destroy_arg;

static void *inflight_destroy_thread(void *opaque)
{
    inflight_destroy_arg *a = (inflight_destroy_arg *)opaque;

    weft_callback_ctx_destroy(a->w);
    groom_freed_heap();
    atomic_store_explicit(&a->done, 1, memory_order_release);
    return NULL;
}

static int inflight_destroy_child(void)
{
    weft_ctx *w;
    weft_engine_symbol_resolver_fn res_fn = NULL;
    void *res_user = NULL;
    weft_engine_callback_dispatch_fn disp_fn = NULL;
    void *disp_user = NULL;
    const void *host_entry = NULL;
    uint32_t token = 0;
    inflight_dispatch_arg da;
    inflight_destroy_arg xa;
    pthread_t dispatch_th;
    pthread_t destroy_th;
    uint64_t deadline;
    int destroy_returned_before_dispatch;

    mock_engine_reset();
    atomic_store(&g_block_entered, 0);
    atomic_store(&g_block_release, 0);
    atomic_store(&g_host_calls, 0);

    w = weft_load(NULL);
    if (w == NULL)
        return 1;
    if (weft_register_hostfunc(w, (const void *)&blocking_host, "blocking",
                               "iFi") != WEFT_OK) {
        weft_unload(w);
        return 2;
    }
    mock_capture_hooks(&res_fn, &res_user, &disp_fn, &disp_user);
    mock_get_last_bridge(&host_entry, &token);
    if (disp_fn == NULL || disp_user == NULL || host_entry == NULL ||
        token == 0) {
        weft_unload(w);
        return 3;
    }

    memset(&da, 0, sizeof(da));
    da.fn = disp_fn;
    da.user = disp_user;
    da.host_entry = host_entry;
    da.token = token;
    if (pthread_create(&dispatch_th, NULL, inflight_dispatch_thread, &da) !=
        0) {
        weft_unload(w);
        return 4;
    }
    deadline = monotonic_ms() + 3000;
    while (!atomic_load_explicit(&g_block_entered, memory_order_acquire)) {
        if (monotonic_ms() >= deadline) {
            atomic_store(&g_block_release, 1);
            pthread_join(dispatch_th, NULL);
            weft_unload(w);
            return 5;
        }
        sleep_ms(1);
    }

    memset(&xa, 0, sizeof(xa));
    xa.w = w;
    atomic_store(&xa.done, 0);
    if (pthread_create(&destroy_th, NULL, inflight_destroy_thread, &xa) != 0) {
        atomic_store(&g_block_release, 1);
        pthread_join(dispatch_th, NULL);
        weft_unload(w);
        return 6;
    }

    /* Old code frees state/registry and returns almost immediately; a fixed
     * teardown that waits for the in-flight dispatch blocks here. Wait a
     * bounded time so neither behavior can deadlock the probe. */
    deadline = monotonic_ms() + 200;
    while (!atomic_load_explicit(&xa.done, memory_order_acquire) &&
           monotonic_ms() < deadline)
        sleep_ms(1);
    destroy_returned_before_dispatch =
        atomic_load_explicit(&xa.done, memory_order_acquire) != 0;

    atomic_store_explicit(&g_block_release, 1, memory_order_release);
    pthread_join(dispatch_th, NULL);
    pthread_join(destroy_th, NULL);
    release_groomed_heap();

    /* The host function itself must have been called exactly once and the
     * dispatch must not have crashed while destroying concurrently. */
    if (atomic_load(&g_host_calls) != 1)
        return 7;

    /* If the in-flight dispatch reported an error instead of completing, it
     * must be a clean lifecycle failure (tombstoned/closing/invalidated/...)
     * and not evidence that it dereferenced a freed, heap-poisoned signature
     * object. The pre-3.3 implementation fails here with e.g. "layout:
     * unknown type kind 1094795585" (0x41414141). */
    if (destroy_returned_before_dispatch && da.rc != WEFT_OK &&
        !clean_dispatch_failure(da.rc, da.err))
        return 10;

    /* Destroy has completed (blocking teardown was released above). Stale
     * dispatcher and resolver user pointers must both fail safely. */
    if (!call_stale_dispatcher(disp_fn, disp_user, host_entry, token))
        return 8;
    if (res_fn != NULL && !call_stale_resolver(res_fn, res_user, "blocking"))
        return 9;
    /* Destroy must be idempotent. */
    weft_callback_ctx_destroy(w);

    weft_unload(w);
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Probe 2: resolver teardown race (TSan/ASan)                               */
/* ------------------------------------------------------------------------- */

static atomic_int g_res_stop;
static atomic_int g_res_ready;
static atomic_int g_res_calls;

typedef struct resolver_worker_arg {
    weft_engine_symbol_resolver_fn fn;
    void *user;
} resolver_worker_arg;

static void *resolver_worker(void *opaque)
{
    resolver_worker_arg *a = (resolver_worker_arg *)opaque;

    atomic_fetch_add(&g_res_ready, 1);
    for (int i = 0; i < 20000; i++) {
        uintptr_t addr = 0;
        char err[128];
        err[0] = '\0';
        (void)a->fn(a->user, "resolve_me", "probe", WEFT_SYMBOL_KIND_FUNC,
                    &addr, NULL, NULL, err, sizeof(err));
        atomic_fetch_add(&g_res_calls, 1);
        if (atomic_load_explicit(&g_res_stop, memory_order_acquire))
            break;
    }
    return NULL;
}

typedef struct resolver_destroy_arg {
    weft_ctx *w;
    atomic_int done;
} resolver_destroy_arg;

static void *resolver_destroy_thread(void *opaque)
{
    resolver_destroy_arg *d = (resolver_destroy_arg *)opaque;

    weft_callback_ctx_destroy(d->w);
    atomic_store_explicit(&d->done, 1, memory_order_release);
    return NULL;
}

static int resolver_destroy_child(void)
{
    weft_ctx *w;
    weft_engine_symbol_resolver_fn res_fn = NULL;
    void *res_user = NULL;
    weft_engine_callback_dispatch_fn disp_fn = NULL;
    void *disp_user = NULL;
    resolver_worker_arg args[4];
    pthread_t th[4];
    pthread_t destroy_th;
    resolver_destroy_arg xd;
    uint64_t deadline;
    int rc;

    mock_engine_reset();
    atomic_store(&g_res_stop, 0);
    atomic_store(&g_res_ready, 0);
    atomic_store(&g_res_calls, 0);
    w = weft_load(NULL);
    if (w == NULL)
        return 1;
    if (weft_register_hostfunc(w, (const void *)&blocking_host, "resolve_me",
                               "iFi") != WEFT_OK) {
        weft_unload(w);
        return 2;
    }
    mock_capture_hooks(&res_fn, &res_user, &disp_fn, &disp_user);
    if (res_fn == NULL || res_user == NULL || disp_fn == NULL ||
        disp_user == NULL) {
        weft_unload(w);
        return 3;
    }
    {
        uintptr_t addr = 0;
        char err[128];
        err[0] = '\0';
        rc = res_fn(res_user, "resolve_me", "probe", WEFT_SYMBOL_KIND_FUNC,
                    &addr, NULL, NULL, err, sizeof(err));
        if (rc != WEFT_OK || addr == 0) {
            weft_unload(w);
            return 4;
        }
    }

    for (int i = 0; i < 4; i++) {
        args[i].fn = res_fn;
        args[i].user = res_user;
        if (pthread_create(&th[i], NULL, resolver_worker, &args[i]) != 0)
            return 5;
    }
    deadline = monotonic_ms() + 3000;
    while (atomic_load(&g_res_ready) < 4 && monotonic_ms() < deadline)
        sleep_ms(1);
    while (atomic_load(&g_res_calls) < 100 && monotonic_ms() < deadline)
        sleep_ms(1);

    /* Run destroy on its own thread so a blocking teardown that waits for
     * in-flight resolver calls cannot deadlock against the worker loop. A
     * bounded wait followed by setting the stop flag always lets workers
     * drain and destroy complete. */
    xd.w = w;
    atomic_store(&xd.done, 0);
    if (pthread_create(&destroy_th, NULL, resolver_destroy_thread, &xd) != 0) {
        atomic_store_explicit(&g_res_stop, 1, memory_order_release);
        for (int i = 0; i < 4; i++)
            pthread_join(th[i], NULL);
        return 6;
    }
    deadline = monotonic_ms() + 250;
    while (!atomic_load_explicit(&xd.done, memory_order_acquire) &&
           monotonic_ms() < deadline)
        sleep_ms(1);
    atomic_store_explicit(&g_res_stop, 1, memory_order_release);
    for (int i = 0; i < 4; i++)
        pthread_join(th[i], NULL);
    pthread_join(destroy_th, NULL);

    /* After destroy completes, both stale hooks must fail safely. */
    if (!call_stale_resolver(res_fn, res_user, "resolve_me")) {
        weft_unload(w);
        return 7;
    }
    {
        const void *unused_host = NULL;
        uint32_t token = 0;
        mock_get_last_bridge(&unused_host, &token);
        if (!call_stale_dispatcher(disp_fn, disp_user, unused_host, token)) {
            weft_unload(w);
            return 8;
        }
    }
    weft_callback_ctx_destroy(w);
    weft_unload(w);
    return 0;
}

/* Probe 3: concurrent register + duplicate destroy during teardown gate. */
static int first_host_fn(int x) { return x + 1; }
static int late_host_fn(int x) { return x + 9; }

typedef struct gated_destroy_arg {
    weft_ctx *w;
    atomic_int done;
} gated_destroy_arg;

static void *gated_destroy_thread(void *opaque)
{
    gated_destroy_arg *a = (gated_destroy_arg *)opaque;

    weft_callback_ctx_destroy(a->w);
    atomic_store_explicit(&a->done, 1, memory_order_release);
    return NULL;
}

static int destroy_register_race_child(void)
{
    weft_ctx *w;
    pthread_t d1, d2;
    gated_destroy_arg a1, a2;
    weft_engine_symbol_resolver_fn res_fn = NULL;
    void *res_user = NULL;
    weft_engine_callback_dispatch_fn disp_fn = NULL;
    void *disp_user = NULL;
    uint64_t deadline;
    int reg_rc;

    mock_engine_reset();
    w = weft_load(NULL);
    if (w == NULL)
        return 1;
    if (weft_register_hostfunc(w, (const void *)&first_host_fn, "first_fn",
                               "iFi") != WEFT_OK) {
        weft_unload(w);
        return 2;
    }
    atomic_store(&g_gate_invalidate, 1);
    atomic_store(&g_invalidate_entered, 0);
    atomic_store(&g_invalidate_release, 0);
    a1.w = w;
    a2.w = w;
    atomic_store(&a1.done, 0);
    atomic_store(&a2.done, 0);
    if (pthread_create(&d1, NULL, gated_destroy_thread, &a1) != 0) {
        weft_unload(w);
        return 3;
    }
    if (pthread_create(&d2, NULL, gated_destroy_thread, &a2) != 0) {
        atomic_store(&g_invalidate_release, 1);
        pthread_join(d1, NULL);
        weft_unload(w);
        return 4;
    }
    deadline = monotonic_ms() + 3000;
    while (!atomic_load_explicit(&g_invalidate_entered, memory_order_acquire)) {
        if (monotonic_ms() >= deadline) {
            atomic_store(&g_invalidate_release, 1);
            pthread_join(d1, NULL);
            pthread_join(d2, NULL);
            weft_unload(w);
            return 5;
        }
        sleep_ms(1);
    }
    sleep_ms(50);
    /* The first destroy is blocked inside hook cleanup with destroying set;
     * the duplicate destroy must wait, not return early/race. */
    if (atomic_load_explicit(&a1.done, memory_order_acquire) ||
        atomic_load_explicit(&a2.done, memory_order_acquire)) {
        fprintf(stderr,
                "RED 3.3: destroy returned before hook cleanup completed\n");
        atomic_store(&g_gate_invalidate, 0);
        atomic_store(&g_invalidate_release, 1);
        pthread_join(d1, NULL);
        pthread_join(d2, NULL);
        weft_unload(w);
        return 6;
    }
    /* New registration during destroying must be rejected (BUSY), not create
     * a fresh state whose hooks the in-progress destroy then clears. */
    reg_rc = weft_register_hostfunc(w, (const void *)&late_host_fn, "late_fn",
                                    "iFi");
    if (reg_rc == WEFT_OK) {
        fprintf(stderr,
                "RED 3.3: register succeeded while callback ctx destroying\n");
        atomic_store(&g_gate_invalidate, 0);
        atomic_store(&g_invalidate_release, 1);
        pthread_join(d1, NULL);
        pthread_join(d2, NULL);
        weft_unload(w);
        return 7;
    }
    atomic_store(&g_gate_invalidate, 0);
    atomic_store_explicit(&g_invalidate_release, 1, memory_order_release);
    pthread_join(d1, NULL);
    pthread_join(d2, NULL);
    if (!atomic_load_explicit(&a1.done, memory_order_acquire) ||
        !atomic_load_explicit(&a2.done, memory_order_acquire)) {
        weft_unload(w);
        return 8;
    }
    mock_capture_hooks(&res_fn, &res_user, &disp_fn, &disp_user);
    if (res_fn != NULL || disp_fn != NULL) {
        fprintf(stderr,
                "RED 3.3: engine callback hooks still installed after "
                "destroy/register race\n");
        weft_unload(w);
        return 9;
    }
    weft_callback_ctx_destroy(w); /* idempotent */
    weft_unload(w);
    return 0;
}

/* Probe 4: reload ABA — stale hook user tags must not match a new state even
 * if the heap/state address is reused across unload/reload. */
static int reload_stale_tag_child(void)
{
    weft_ctx *w;
    weft_engine_symbol_resolver_fn old_res = NULL, new_res = NULL;
    void *old_res_user = NULL, *new_res_user = NULL;
    weft_engine_callback_dispatch_fn old_disp = NULL, new_disp = NULL;
    void *old_disp_user = NULL, *new_disp_user = NULL;
    const void *old_host = NULL, *new_host = NULL;
    uint32_t old_token = 0, new_token = 0;
    uintptr_t addr = 0;
    char err[128];

    mock_engine_reset();
    w = weft_load(NULL);
    if (w == NULL)
        return 1;
    if (weft_register_hostfunc(w, (const void *)&first_host_fn, "aba_fn",
                               "iFi") != WEFT_OK) {
        weft_unload(w);
        return 2;
    }
    mock_capture_hooks(&old_res, &old_res_user, &old_disp, &old_disp_user);
    mock_get_last_bridge(&old_host, &old_token);
    if (old_res == NULL || old_disp == NULL || old_res_user == NULL ||
        old_disp_user == NULL) {
        weft_unload(w);
        return 3;
    }
    if (weft_unload(w) != WEFT_OK)
        return 4;

    mock_engine_reset();
    w = weft_load(NULL);
    if (w == NULL)
        return 5;
    if (weft_register_hostfunc(w, (const void *)&late_host_fn, "aba_fn", "iFi") !=
        WEFT_OK) {
        weft_unload(w);
        return 6;
    }
    mock_capture_hooks(&new_res, &new_res_user, &new_disp, &new_disp_user);
    mock_get_last_bridge(&new_host, &new_token);
    if (new_res == NULL || new_disp == NULL || new_res_user == NULL ||
        new_disp_user == NULL) {
        weft_unload(w);
        return 7;
    }
    if (old_res_user == new_res_user || old_disp_user == new_disp_user) {
        fprintf(stderr,
                "RED 3.3: stale hook user token was reused across reload\n");
        weft_unload(w);
        return 8;
    }
    /* Old captured hooks must fail safely even though the new context has a
     * symbol with the same name/signature/host entry layout. */
    err[0] = '\0';
    if (old_res(old_res_user, "aba_fn", "probe", WEFT_SYMBOL_KIND_FUNC, &addr,
                NULL, NULL, err, sizeof(err)) == WEFT_OK ||
        addr != 0) {
        fprintf(stderr,
                "RED 3.3: stale resolver user matched reloaded state (ABA)\n");
        weft_unload(w);
        return 9;
    }
    if (!call_stale_dispatcher(old_disp, old_disp_user, old_host, old_token)) {
        fprintf(stderr,
                "RED 3.3: stale dispatcher user matched reloaded state (ABA)\n");
        weft_unload(w);
        return 10;
    }
    /* New hooks must still work normally. */
    err[0] = '\0';
    if (new_res(new_res_user, "aba_fn", "probe", WEFT_SYMBOL_KIND_FUNC, &addr,
                NULL, NULL, err, sizeof(err)) != WEFT_OK ||
        addr == 0) {
        weft_unload(w);
        return 11;
    }
    weft_callback_ctx_destroy(w);
    weft_unload(w);
    return 0;
}

static int mock_call_iFi(const void *host_entry, uint32_t token, int x,
                         int *out)
{
    weft_engine_callback_dispatch_fn disp = NULL;
    void *user = NULL;
    weft_guest_regs in_regs;
    weft_guest_regs out_regs;
    unsigned char x87[16];
    uint32_t flags = 0;
    char err[256];
    int rc;

    mock_capture_hooks(NULL, NULL, &disp, &user);
    if (disp == NULL || user == NULL)
        return WEFT_ERR_NOT_INIT;
    memset(&in_regs, 0, sizeof(in_regs));
    memset(&out_regs, 0, sizeof(out_regs));
    memset(x87, 0, sizeof(x87));
    err[0] = '\0';
    in_regs.rdi = (uint64_t)(int64_t)x;
    rc = disp(user, host_entry, "iFi", token, &in_regs, &out_regs, x87,
              &flags, err, sizeof(err));
    if (out != NULL)
        *out = (int)(int64_t)out_regs.rax;
    if (rc != WEFT_OK && err[0] != '\0')
        fprintf(stderr, "mock dispatcher(%u): rc=%d err=%s\n",
                (unsigned)token, rc, err);
    return rc;
}

static int mock_call_iFi_entry(const void *host_entry, int x, int *out,
                               uint32_t *used_token, int *used_valid)
{
    uint32_t token = 0;
    int valid = 0;

    mock_get_engine_bridge(host_entry, &token, &valid);
    if (used_token)
        *used_token = token;
    if (used_valid)
        *used_valid = valid;
    if (!valid || token == 0)
        return WEFT_ERR_NOT_INIT;
    return mock_call_iFi(host_entry, token, x, out);
}

static int duplicate_host_fn(int x)
{
    return x + 1;
}

typedef struct duplicate_reg_arg {
    weft_ctx *w;
    pthread_barrier_t *bar;
    int rc;
} duplicate_reg_arg;

static void *duplicate_reg_worker(void *opaque)
{
    duplicate_reg_arg *a = (duplicate_reg_arg *)opaque;

    pthread_barrier_wait(a->bar);
    a->rc = weft_register_hostfunc(a->w, (const void *)&duplicate_host_fn,
                                   "dup_token_fn", "iFi");
    return NULL;
}

static int duplicate_register_token_sync_child(void)
{
    weft_ctx *w;
    pthread_t th;
    pthread_barrier_t bar;
    duplicate_reg_arg waiter;
    int main_rc;
    int out = -1;
    uint32_t token;
    int rc;
    int ret = 0;

    mock_engine_reset();
    atomic_store_explicit(&g_retarget_mode, 1, memory_order_release);
    w = weft_load(NULL);
    if (w == NULL)
        return 1;
    if (pthread_barrier_init(&bar, NULL, 2) != 0) {
        weft_unload(w);
        return 2;
    }
    waiter.w = w;
    waiter.bar = &bar;
    waiter.rc = -999;
    if (pthread_create(&th, NULL, duplicate_reg_worker, &waiter) != 0) {
        pthread_barrier_destroy(&bar);
        weft_unload(w);
        return 3;
    }
    pthread_barrier_wait(&bar);
    main_rc = weft_register_hostfunc(w, (const void *)&duplicate_host_fn,
                                     "dup_token_fn", "iFi");
    pthread_join(th, NULL);
    pthread_barrier_destroy(&bar);
    if (main_rc != WEFT_OK || waiter.rc != WEFT_OK) {
        fprintf(stderr,
                "FAIL duplicate register returned rc=%d/%d (expected OK/OK)\n",
                main_rc, waiter.rc);
        ret = 4;
        goto cleanup;
    }
    token = mock_engine_token();
    rc = mock_call_iFi((const void *)&duplicate_host_fn, token, 41, &out);
    if (rc != WEFT_OK || out != 42) {
        fprintf(stderr,
                "FAIL duplicate register engine token=%u dispatch rc=%d "
                "out=%d (expected 42)\n",
                (unsigned)token, rc, out);
        ret = 5;
        goto cleanup;
    }

cleanup:
    weft_unload(w);
    return ret;
}

static int alias_same_host_fn(int x)
{
    return x + 1;
}

static int alias_retarget_child(void)
{
    weft_ctx *w;
    int out = -1;
    uint32_t token = 0;
    int valid = 0;
    int rc;
    int ret = 0;

    mock_engine_reset();
    w = weft_load(NULL);
    if (w == NULL)
        return 1;
    if (weft_register_hostfunc(w, (const void *)&alias_same_host_fn,
                               "alias_base", "iFi") != WEFT_OK ||
        weft_register_hostfunc(w, (const void *)&alias_same_host_fn,
                               "alias_other", "iFi") != WEFT_OK ||
        weft_register_hostfunc(w, (const void *)&alias_same_host_fn,
                               "alias_third", "iFi") != WEFT_OK) {
        weft_unload(w);
        return 2;
    }
    rc = mock_call_iFi_entry((const void *)&alias_same_host_fn, 41, &out,
                             &token, &valid);
    if (rc != WEFT_OK || out != 42 || !valid) {
        fprintf(stderr,
                "FAIL alias initial dispatch rc=%d out=%d valid=%d token=%u\n",
                rc, out, valid, (unsigned)token);
        ret = 3;
        goto cleanup;
    }
    if (weft_unregister_hostfunc(w, (const void *)&alias_same_host_fn,
                                 "alias_third") != WEFT_OK) {
        ret = 4;
        goto cleanup;
    }
    out = -1;
    rc = mock_call_iFi_entry((const void *)&alias_same_host_fn, 41, &out,
                             &token, &valid);
    if (rc != WEFT_OK || out != 42 || !valid) {
        fprintf(stderr,
                "FAIL alias third-unregister retarget rc=%d out=%d "
                "valid=%d token=%u\n",
                rc, out, valid, (unsigned)token);
        ret = 5;
        goto cleanup;
    }
    if (weft_unregister_hostfunc(w, (const void *)&alias_same_host_fn,
                                 "alias_base") != WEFT_OK) {
        ret = 6;
        goto cleanup;
    }
    out = -1;
    rc = mock_call_iFi_entry((const void *)&alias_same_host_fn, 41, &out,
                             &token, &valid);
    if (rc != WEFT_OK || out != 42 || !valid) {
        fprintf(stderr,
                "FAIL alias survivor retarget dispatch rc=%d out=%d "
                "valid=%d token=%u\n",
                rc, out, valid, (unsigned)token);
        ret = 7;
        goto cleanup;
    }
    if (weft_unregister_hostfunc(w, (const void *)&alias_same_host_fn,
                                 "alias_other") != WEFT_OK) {
        ret = 8;
        goto cleanup;
    }
    out = -1;
    rc = mock_call_iFi_entry((const void *)&alias_same_host_fn, 41, &out,
                             &token, &valid);
    if (rc == WEFT_OK || valid) {
        fprintf(stderr,
                "FAIL last alias unregister left bridge dispatchable "
                "(out=%d valid=%d token=%u)\n",
                out, valid, (unsigned)token);
        ret = 9;
        goto cleanup;
    }

cleanup:
    weft_unload(w);
    return ret;
}

static int distinct_a_fn(int x)
{
    return x + 1;
}

static int distinct_b_fn(int x)
{
    return x + 2;
}

typedef struct distinct_reg_arg {
    weft_ctx *w;
    pthread_barrier_t *bar;
    const void *fn;
    const char *name;
    int rc;
} distinct_reg_arg;

static void *distinct_reg_worker(void *opaque)
{
    distinct_reg_arg *a = (distinct_reg_arg *)opaque;

    pthread_barrier_wait(a->bar);
    a->rc = weft_register_hostfunc(a->w, a->fn, a->name, "iFi");
    return NULL;
}

static int concurrent_distinct_token_order_child(void)
{
    weft_ctx *w;
    pthread_barrier_t bar;
    int round;
    int ret = 0;

    mock_engine_reset();
    atomic_store_explicit(&g_reverse_token_order, 1,
                          memory_order_release);
    w = weft_load(NULL);
    if (w == NULL)
        return 1;
    if (pthread_barrier_init(&bar, NULL, 2) != 0) {
        weft_unload(w);
        return 2;
    }
    for (round = 0; round < 100; round++) {
        pthread_t th;
        distinct_reg_arg worker;
        char name_a[48];
        char name_b[48];
        int rc_a;
        int out = -1;
        uint32_t token = 0;
        int valid = 0;

        snprintf(name_a, sizeof(name_a), "order_a_%d", round);
        snprintf(name_b, sizeof(name_b), "order_b_%d", round);
        worker.w = w;
        worker.bar = &bar;
        worker.fn = (const void *)&distinct_b_fn;
        worker.name = name_b;
        worker.rc = -999;
        if (pthread_create(&th, NULL, distinct_reg_worker, &worker) != 0) {
            ret = 3;
            break;
        }
        pthread_barrier_wait(&bar);
        rc_a = weft_register_hostfunc(w, (const void *)&distinct_a_fn,
                                      name_a, "iFi");
        pthread_join(th, NULL);
        if (rc_a != WEFT_OK || worker.rc != WEFT_OK) {
            fprintf(stderr,
                    "FAIL out-of-order round %d register rc=%d/%d\n", round,
                    rc_a, worker.rc);
            ret = 4;
            break;
        }
        if (mock_call_iFi_entry((const void *)&distinct_a_fn, 41, &out,
                                &token, &valid) != WEFT_OK ||
            out != 42 || !valid) {
            fprintf(stderr,
                    "FAIL round %d distinct_a dispatch out=%d valid=%d "
                    "token=%u\n",
                    round, out, valid, (unsigned)token);
            ret = 5;
            break;
        }
        out = -1;
        token = 0;
        valid = 0;
        if (mock_call_iFi_entry((const void *)&distinct_b_fn, 41, &out,
                                &token, &valid) != WEFT_OK ||
            out != 43 || !valid) {
            fprintf(stderr,
                    "FAIL round %d distinct_b dispatch out=%d valid=%d "
                    "token=%u\n",
                    round, out, valid, (unsigned)token);
            ret = 6;
            break;
        }
        if (weft_unregister_hostfunc(w, (const void *)&distinct_a_fn,
                                     name_a) != WEFT_OK ||
            weft_unregister_hostfunc(w, (const void *)&distinct_b_fn,
                                     name_b) != WEFT_OK) {
            fprintf(stderr, "FAIL out-of-order round %d unregister\n", round);
            ret = 7;
            break;
        }
    }
    pthread_barrier_destroy(&bar);
    weft_unload(w);
    return ret;
}

static int seed_cif_cache_once(void)
{
    weft_sig_parsed *p = NULL;
    weft_stub_cif *cif = NULL;
    char err[128];
    int rc;

    err[0] = '\0';
    rc = weft_sig_parse("iFii", &p, err, sizeof(err));
    if (rc != WEFT_OK)
        return -1;
    rc = weft_stub_cif_from_sig_cached(p, &cif, err, sizeof(err));
    weft_sig_free(p);
    if (rc != WEFT_OK)
        return -1;
    weft_stub_cif_destroy(cif);
    return 0;
}

static int cache_cleanup_child(void)
{
    weft_ctx *w;
    weft_stub_cif_cache_stats st;
    weft_stub_cif_cache_stats seeded;
    pid_t pid;
    int status = 0;

    mock_engine_reset();
    weft_stub_cif_cache_clear();
    w = weft_load(NULL);
    if (w == NULL)
        return 1;
    if (weft_register_hostfunc(w, (const void *)&first_host_fn,
                               "cache_unreg", "iFi") != WEFT_OK) {
        weft_unload(w);
        return 2;
    }
    if (seed_cif_cache_once() != 0) {
        weft_unload(w);
        return 3;
    }
    weft_stub_cif_cache_stats_get(&seeded);
    if (seeded.entries != 1) {
        weft_unload(w);
        return 4;
    }
    if (weft_unregister_hostfunc(w, (const void *)&first_host_fn,
                                 "cache_unreg") != WEFT_OK) {
        weft_unload(w);
        return 5;
    }
    weft_stub_cif_cache_stats_get(&st);
    if (st.entries != 0 || st.clears != seeded.clears + 1) {
        weft_unload(w);
        return 6;
    }

    /* Explicit context-destroy teardown clears the CIF cache. */
    if (seed_cif_cache_once() != 0) {
        weft_unload(w);
        return 7;
    }
    weft_callback_ctx_destroy(w);
    weft_stub_cif_cache_stats_get(&st);
    if (st.entries != 0) {
        weft_unload(w);
        return 8;
    }

    /* Full unload clears the CIF cache too. */
    if (seed_cif_cache_once() != 0) {
        weft_unload(w);
        return 9;
    }
    if (weft_unload(w) != WEFT_OK)
        return 10;
    weft_stub_cif_cache_stats_get(&st);
    if (st.entries != 0)
        return 11;

    /* Fork child after_fork reset drops copied cache entries while leaving
     * the parent's cache intact. */
    mock_engine_reset();
    w = weft_load(NULL);
    if (w == NULL)
        return 12;
    if (seed_cif_cache_once() != 0) {
        weft_unload(w);
        return 13;
    }
    weft_stub_cif_cache_stats_get(&seeded);
    if (seeded.entries != 1) {
        weft_unload(w);
        return 14;
    }
    pid = fork();
    if (pid < 0) {
        weft_unload(w);
        return 15;
    }
    if (pid == 0) {
        weft_stub_cif_cache_stats_get(&st);
        _exit((st.entries == 0 &&
               st.after_forks == seeded.after_forks + 1)
                  ? 0
                  : 20);
    }
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) {
            weft_unload(w);
            return 16;
        }
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        weft_unload(w);
        return 17;
    }
    weft_stub_cif_cache_stats_get(&st);
    if (st.entries != 1) {
        weft_unload(w);
        return 18;
    }
    if (weft_unload(w) != WEFT_OK)
        return 19;
    weft_stub_cif_cache_stats_get(&st);
    if (st.entries != 0)
        return 21;
    return 0;
}

static void test_callback_state_destroy_safety(void)
{
    CHECK(run_child_probe("cif_cache_cleanup", cache_cleanup_child));
    CHECK(run_child_probe("inflight_destroy", inflight_destroy_child));
    CHECK(run_child_probe("resolver_destroy", resolver_destroy_child));
    CHECK(run_child_probe("destroy_register_race", destroy_register_race_child));
    CHECK(run_child_probe("reload_stale_tag", reload_stale_tag_child));
    CHECK(run_child_probe("duplicate_register_token_sync",
                          duplicate_register_token_sync_child));
    CHECK(run_child_probe("alias_retarget", alias_retarget_child));
    CHECK(run_child_probe("distinct_token_order",
                          concurrent_distinct_token_order_child));
}

int main(void)
{
    test_callback_state_destroy_safety();

    if (g_fail != 0) {
        fprintf(stderr,
                "callback lifecycle tests: %d passed, %d failed\n", g_pass,
                g_fail);
        return 1;
    }
    printf("callback lifecycle tests: %d passed, %d failed\n", g_pass,
           g_fail);
    return 0;
}
