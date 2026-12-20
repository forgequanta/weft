#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "runtime/weft_runtime.h"

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "api/engine_bridge.h"
#include "loader/dl_api.h"
#include "loader/weft_loader.h"
#include "signal/forward.h"

/*
 * Runtime context module.
 *
 * Process-global singleton context contract (design D1/D2, task 2.4):
 *   - weft_load() returns one persistent weft_ctx handle. Repeated loads with
 *     a deeply equal normalized configuration increment the singleton engine
 *     reference count and return the same pointer; any configuration mismatch
 *     fails with a readable conflict diagnostic and leaves the active context
 *     untouched.
 *   - The last weft_unload() tears down the engine and module state exactly
 *     once, marks the handle not live, and allows a later weft_load() to
 *     reinitialize the singleton with a new configuration.
 *   - The handle and core storage are static/persistent so repeated
 *     load/unload cycles do not accumulate retired contexts or live-slot
 *     tables. Liveness checks compare only against the handle address and an
 *     atomic live flag without dereferencing stale/forged pointers.
 *   - Explicit persistent-handle contract: the same static handle address is
 *     reused after a reload, where live==0 marks the old instance stale and a
 *     later successful load makes that address represent the new instance.
 *     This is NOT a permanent ABA/generation-token guarantee for callers that
 *     retain a pointer across unload/reload; it is the accepted singleton
 *     handle model (documented in task 2.11).
 *   - Error slots are keyed by the opaque ctx pointer value (thread-local,
 *     fixed capacity). A successful weft_load clears the current thread's
 *     global and singleton-ctx error slots so stale-operation errors from a
 *     previous unload cannot leak into the reloaded instance. Error slots in
 *     OTHER threads for the same pointer key cannot be cleared without locks;
 *     they are overwritten when that thread next sets/consumes that key (known
 *     boundary documented for 2.11, preserving the lock-free signal fast path).
 */

#define WEFT_MIN_GUEST_STACK (64u * 1024u)
#define WEFT_MAX_GUEST_STACK ((size_t)1024u * 1024u * 1024u)

struct weft_core {
    weft_engine *engine;
    int closing;
    weft_engine_config engine_config;
    char *library_paths;
    char *log_path;
    weft_log *log;
    int refcount;
    uint64_t generation;
};

static pthread_mutex_t g_state_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_state_cond = PTHREAD_COND_INITIALIZER;
static pthread_mutex_t g_load_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_unload_in_progress = 0;
static pthread_t g_unload_thread;
static int g_load_initializing = 0;
static int g_fork_child_unsafe = 0;
static _Thread_local int g_atfork_ctx_torn = 0;
static _Thread_local int g_early_child_reset_done = 0;
static struct weft_core g_core_storage;
static struct weft_core *g_core = NULL;
static weft_ctx g_singleton_ctx;
static uint64_t g_next_generation = 1;
static pthread_once_t g_ctx_early_atfork_once = PTHREAD_ONCE_INIT;
static pthread_once_t g_ctx_atfork_once = PTHREAD_ONCE_INIT;

#define WEFT_CTX_STATE_LIVE 0x1u
#define WEFT_CTX_STATE_CLOSING 0x2u
#define WEFT_CTX_ACTIVE_SHIFT 2u
#define WEFT_CTX_ACTIVE_INC (1u << WEFT_CTX_ACTIVE_SHIFT)
#define WEFT_CTX_ACTIVE_MAX (0x3fffffffu)

static void state_lock(void)
{
    weft_runtime_lock_order_enter(WEFT_LOCK_LEVEL_STATE);
    pthread_mutex_lock(&g_state_lock);
}

static void state_unlock(void)
{
    pthread_mutex_unlock(&g_state_lock);
    weft_runtime_lock_order_leave();
}

/* Early child-only atfork reset, registered before weft_load takes any lock.
 * Protects against a concurrent fork during first-load initialization (where
 * context/engine atfork callbacks may not be registered yet): the child must
 * not inherit locked context mutexes or try to use a half-initialized engine. */
static void context_early_atfork_child(void)
{
    (void)pthread_mutex_init(&g_state_lock, NULL);
    (void)pthread_mutex_init(&g_load_lock, NULL);
    (void)pthread_cond_init(&g_state_cond, NULL);
    g_early_child_reset_done = 1;
    /* Keep g_unload_in_progress/g_unload_thread/g_atfork_ctx_torn intact for
     * context_atfork_child (which runs later in the same child and consumes
     * them). A loaded/unloading context always has context_atfork registered;
     * before the first successful load g_unload_in_progress is zero. */
    if (__atomic_load_n(&g_load_initializing, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&g_load_initializing, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&g_fork_child_unsafe, 1, __ATOMIC_RELEASE);
        g_core = NULL;
        __atomic_store_n(&g_singleton_ctx.state, 0, __ATOMIC_RELEASE);
    }
    weft_runtime_lock_order_after_fork();
}

static void context_early_atfork_init(void)
{
    (void)pthread_atfork(NULL, NULL, context_early_atfork_child);
}

/* Serialize context lifecycle state/load state with fork so a forked child
 * sees a consistent singleton snapshot. Lock order matches weft_load:
 * g_load_lock -> g_state_lock (and later fork_proxy's g_fork_lock). */
static void context_atfork_prepare(void)
{
    for (;;) {
        (void)pthread_mutex_lock(&g_load_lock);
        (void)pthread_mutex_lock(&g_state_lock);
        if (!g_unload_in_progress ||
            pthread_equal(g_unload_thread, pthread_self())) {
            g_atfork_ctx_torn = g_unload_in_progress ? 1 : 0;
            return;
        }
        /* Another thread is finalizing unload cleanup. Do not sleep while
         * holding g_load_lock: cleanup may re-enter weft_load (e.g. guest fini)
         * and must be able to acquire the load lock to fail safely. Release
         * both locks, wait on the state condition (which broadcasts when
         * cleanup completes), then retry the load->state acquisition. */
        (void)pthread_mutex_unlock(&g_state_lock);
        (void)pthread_mutex_unlock(&g_load_lock);
        (void)pthread_mutex_lock(&g_state_lock);
        while (g_unload_in_progress &&
               !pthread_equal(g_unload_thread, pthread_self()))
            (void)pthread_cond_wait(&g_state_cond, &g_state_lock);
        (void)pthread_mutex_unlock(&g_state_lock);
    }
}

static void context_atfork_parent(void)
{
    g_atfork_ctx_torn = 0;
    (void)pthread_mutex_unlock(&g_state_lock);
    (void)pthread_mutex_unlock(&g_load_lock);
}

extern void weft_runtime_reset_locks_after_fork(void);

static void singleton_ctx_reset(void);

static void context_atfork_child(void)
{
    int torn = g_atfork_ctx_torn;
    int early_done = g_early_child_reset_done;

    g_early_child_reset_done = 0;
    if (!early_done) {
        /* Fallback for a path where the early child-only handler was not in
         * this fork's snapshot: release inherited prepare locks and rebuild. */
        (void)pthread_mutex_unlock(&g_state_lock);
        (void)pthread_mutex_unlock(&g_load_lock);
        (void)pthread_mutex_init(&g_state_lock, NULL);
        (void)pthread_mutex_init(&g_load_lock, NULL);
        (void)pthread_cond_init(&g_state_cond, NULL);
    }
    g_unload_in_progress = 0;
    g_atfork_ctx_torn = 0;
    memset(&g_unload_thread, 0, sizeof(g_unload_thread));
    if (torn || __atomic_load_n(&g_fork_child_unsafe, __ATOMIC_ACQUIRE)) {
        /* The parent was forked from inside unload cleanup on this thread (or
         * from an interrupted first-load initialization): the inherited
         * context/engine may be half-torn. Do not expose a LIVE context or let
         * double cleanup/engine use run on it; mark the child unloaded and
         * reject further Weft lifecycle operations safely. */
        g_core = NULL;
        __atomic_store_n(&g_load_initializing, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&g_fork_child_unsafe, 1, __ATOMIC_RELEASE);
        singleton_ctx_reset();
    } else if (g_core != NULL) {
        /* Only the forking thread survives in the child. Drop active-pin
         * counts belonging to vanished threads and keep one usable reference.
         * A concurrent unload on another thread was waited out in prepare, so
         * any remaining context here is live and not closing. */
        g_core->refcount = 1;
        g_core->closing = 0;
        __atomic_store_n(&g_singleton_ctx.state, WEFT_CTX_STATE_LIVE,
                         __ATOMIC_RELEASE);
    } else {
        __atomic_store_n(&g_singleton_ctx.state, 0, __ATOMIC_RELEASE);
    }
    weft_runtime_reset_locks_after_fork();
}

static void context_atfork_init(void)
{
    (void)pthread_atfork(context_atfork_prepare, context_atfork_parent,
                         context_atfork_child);
}

void weft_context_register_atfork(void)
{
    (void)pthread_once(&g_ctx_atfork_once, context_atfork_init);
}

static char *dup_string(const char *s)
{
    size_t len;
    char *copy;

    if (!s)
        return NULL;
    len = strlen(s) + 1;
    copy = (char *)malloc(len);
    if (copy)
        memcpy(copy, s, len);
    return copy;
}

static int copy_strings(const weft_config *cfg, char **library_paths,
                        char **log_path)
{
    *library_paths = NULL;
    *log_path = NULL;
    if (cfg->library_paths) {
        *library_paths = dup_string(cfg->library_paths);
        if (!*library_paths)
            return 0;
    }
    if (cfg->log_path) {
        *log_path = dup_string(cfg->log_path);
        if (!*log_path) {
            free(*library_paths);
            *library_paths = NULL;
            return 0;
        }
    }
    return 1;
}

static void fill_engine_config(weft_engine_config *ec,
                               const weft_config *cfg,
                               const char *library_paths,
                               const char *log_path,
                               weft_ctx *ctx)
{
    memset(ec, 0, sizeof(*ec));
    ec->library_paths = library_paths;
    ec->dynarec = cfg->dynarec;
    ec->trace = cfg->trace;
    ec->log_path = log_path;
    ec->exit_policy = cfg->exit_policy;
    ec->host_dispatch_signal = cfg->host_dispatch_signal;
    ec->guest_stack_size = cfg->guest_stack_size;
    ec->struct_size = sizeof(*ec);
    ec->abi_version = WEFT_ABI_VERSION;
    ec->library_policy = weft_loader_engine_library_policy;
    ec->library_policy_user = ctx;
    memset(&ctx->memory_ops, 0, sizeof(ctx->memory_ops));
    ctx->memory_ops.struct_size = sizeof(ctx->memory_ops);
    ec->memory_ops = &ctx->memory_ops;
}

static void singleton_ctx_reset(void)
{
    /* Invalidate the atomic lifecycle word first so lock-free readers on the
     * signal fast path (weft_ctx_is_live/pin) cannot acquire a new reference
     * while the non-atomic fields are being cleared. The state word must only
     * be touched atomically: a whole-struct memset would race with concurrent
     * atomic reads of state. */
    __atomic_store_n(&g_singleton_ctx.state, 0, __ATOMIC_RELEASE);
    g_singleton_ctx.core = NULL;
    g_singleton_ctx.engine = NULL;
    memset(&g_singleton_ctx.config, 0, sizeof(g_singleton_ctx.config));
    memset(&g_singleton_ctx.engine_config, 0,
           sizeof(g_singleton_ctx.engine_config));
    memset(&g_singleton_ctx.memory_ops, 0,
           sizeof(g_singleton_ctx.memory_ops));
    g_singleton_ctx.library_paths = NULL;
    g_singleton_ctx.log_path = NULL;
    g_singleton_ctx.log = NULL;
    g_singleton_ctx.generation = 0;
    memset(&g_singleton_ctx.fork_state, 0,
           sizeof(g_singleton_ctx.fork_state));
    g_singleton_ctx.fork_state_initialized = 0;
}

/* Run module/runtime teardown for the singleton context. Caller must have
 * already transitioned the ctx state to CLOSING/not-live and must hold no
 * internal locks. Returns WEFT_ERR_BUSY if the engine preflight refused to
 * tear down because guest threads/TLS cleanup are still active. */
static int singleton_ctx_teardown(void)
{
    return weft_runtime_ctx_teardown(&g_singleton_ctx);
}

static void core_release_storage(struct weft_core *core, int cleanup_engine)
{
    if (!core)
        return;
    if (cleanup_engine && core->engine) {
        weft_engine_fns fns;
        /* Public unload preflight reserves the engine against new root calls
         * and waits active frames before teardown, so this cleanup commits
         * without a late BUSY; no post-free engine pointer access is needed. */
        if (weft_engine_bridge_try_get(&fns) && fns.cleanup)
            fns.cleanup(core->engine);
    }
    if (core->log)
        weft_log_close(core->log);
    free(core->library_paths);
    free(core->log_path);
    memset(core, 0, sizeof(*core));
}

static int normalize_and_validate_config(const weft_config *in,
                                         weft_config *out)
{
    if (!in) {
        memset(out, 0, sizeof(*out));
        out->dynarec = -1;
        out->exit_policy = WEFT_EXIT_LINUX;
        out->struct_size = sizeof(*out);
        out->abi_version = WEFT_ABI_VERSION;
        return 1;
    }
    if (in->struct_size != sizeof(weft_config) ||
        in->abi_version != WEFT_ABI_VERSION) {
        weft_error_set(NULL,
                       "weft_load: ABI handshake mismatch "
                       "(struct_size=%zu expected %zu, abi_version=%u "
                       "expected %u)",
                       in->struct_size, sizeof(weft_config),
                       (unsigned)in->abi_version,
                       (unsigned)WEFT_ABI_VERSION);
        return 0;
    }
    *out = *in;
    out->struct_size = sizeof(*out);
    out->abi_version = WEFT_ABI_VERSION;

    if (out->exit_policy != WEFT_EXIT_LINUX &&
        out->exit_policy != WEFT_EXIT_PARK &&
        out->exit_policy != WEFT_EXIT_RETURN_ERROR) {
        weft_error_set(NULL,
                       "weft_load: invalid exit_policy %d (expected "
                       "WEFT_EXIT_LINUX=0, WEFT_EXIT_PARK=1, or "
                       "WEFT_EXIT_RETURN_ERROR=2)",
                       (int)out->exit_policy);
        return 0;
    }
    if (out->dynarec < -1 || out->dynarec > 1) {
        weft_error_set(NULL,
                       "weft_load: invalid dynarec %d (expected -1, 0, or 1)",
                       out->dynarec);
        return 0;
    }
    if (out->trace != 0 && out->trace != 1) {
        weft_error_set(NULL, "weft_load: invalid trace %d (expected 0 or 1)",
                       out->trace);
        return 0;
    }
    if (out->host_dispatch_signal != 0 && out->host_dispatch_signal != 1) {
        weft_error_set(NULL,
                       "weft_load: invalid host_dispatch_signal %d "
                       "(expected 0 or 1)",
                       out->host_dispatch_signal);
        return 0;
    }
    if (out->guest_stack_size != 0 &&
        (out->guest_stack_size < WEFT_MIN_GUEST_STACK ||
         out->guest_stack_size > WEFT_MAX_GUEST_STACK)) {
        weft_error_set(NULL,
                       "weft_load: invalid guest_stack_size %zu (expected 0 "
                       "or %zu..%zu bytes)",
                       out->guest_stack_size,
                       (size_t)WEFT_MIN_GUEST_STACK,
                       WEFT_MAX_GUEST_STACK);
        return 0;
    }
    return 1;
}

static int string_equal(const char *a, const char *b)
{
    if (a == NULL || b == NULL)
        return a == b;
    return strcmp(a, b) == 0;
}

static int config_matches_core(const weft_config *cfg,
                               const struct weft_core *core)
{
    const weft_engine_config *ec = &core->engine_config;
    if (cfg->dynarec != ec->dynarec)
        return 0;
    if (cfg->trace != ec->trace)
        return 0;
    if (cfg->exit_policy != ec->exit_policy)
        return 0;
    if (cfg->host_dispatch_signal != ec->host_dispatch_signal)
        return 0;
    if (cfg->guest_stack_size != ec->guest_stack_size)
        return 0;
    if (!string_equal(cfg->library_paths, core->library_paths))
        return 0;
    if (!string_equal(cfg->log_path, core->log_path))
        return 0;
    return 1;
}

static weft_ctx *load_attach_active_locked(const weft_config *norm,
                                           struct weft_core *core)
{
    if (!config_matches_core(norm, core)) {
        weft_error_set(NULL,
                       "weft_load: configuration conflict with active "
                       "context: configuration mismatch (all fields and "
                       "string contents must be identical)");
        return NULL;
    }
    core->refcount++;
    return &g_singleton_ctx;
}

static void singleton_load_fail_cleanup(struct weft_core *core, int teardown)
{
    if (teardown)
        (void)singleton_ctx_teardown();
    singleton_ctx_reset();
    core_release_storage(core, 0);
    state_lock();
    g_core = NULL;
    state_unlock();
}

static weft_ctx *load_new_core_locked(const weft_config *norm)
{
    struct weft_core *core = &g_core_storage;
    weft_ctx *ctx = &g_singleton_ctx;
    weft_engine *engine = NULL;
    weft_engine_fns fns;
    int init_status;

    memset(core, 0, sizeof(*core));
    singleton_ctx_reset();
    core->refcount = 1;
    core->generation = g_next_generation++;

    if (!copy_strings(norm, &core->library_paths, &core->log_path)) {
        weft_error_set(NULL, "weft_load: out of memory copying configuration");
        singleton_load_fail_cleanup(core, 0);
        return NULL;
    }
    fill_engine_config(&core->engine_config, norm, core->library_paths,
                       core->log_path, ctx);

    ctx->core = core;
    ctx->config = *norm;
    ctx->config.library_paths = core->library_paths;
    ctx->config.log_path = core->log_path;
    ctx->library_paths = core->library_paths;
    ctx->log_path = core->log_path;
    ctx->engine_config = core->engine_config;
    ctx->generation = g_next_generation++;

    if (norm->log_path && norm->log_path[0] != '\0') {
        char errbuf[256];
        int log_status =
            weft_log_open(&core->log, norm->log_path, errbuf, sizeof(errbuf));
        if (log_status != WEFT_OK) {
            weft_error_set(NULL, "weft_load: %s",
                           errbuf[0] ? errbuf : "cannot open log_path");
            singleton_load_fail_cleanup(core, 0);
            return NULL;
        }
        ctx->log = core->log;
    }

    if (weft_dlapi_error_init(ctx) != WEFT_OK) {
        weft_error_set(NULL, "weft_load: out of memory registering context");
        singleton_load_fail_cleanup(core, 0);
        return NULL;
    }

    {
        char bridge_err[512];
        int bridge_rc = weft_engine_bridge_resolve(&fns, bridge_err,
                                                   sizeof(bridge_err));
        if (bridge_rc != WEFT_OK) {
            if (core->log)
                weft_log_write(core->log,
                               "weft_load: engine API unavailable: %s",
                               bridge_err[0] ? bridge_err
                                             : "engine bridge resolution failed");
            weft_error_set(NULL,
                           "weft_load: engine initialization unavailable: %s",
                           bridge_err[0] ? bridge_err
                                         : "libweft-engine.so is not resolved");
            singleton_load_fail_cleanup(core, 1);
            return NULL;
        }

        init_status = fns.init(&core->engine_config, &engine);
        if (init_status != WEFT_OK || !engine) {
            const char *detail = NULL;
            if (engine && fns.dlerror)
                detail = fns.dlerror(engine);
            if (init_status != WEFT_OK) {
                if (detail && detail[0]) {
                    weft_error_set(NULL,
                                   "weft_load: engine initialization failed "
                                   "(status %d): %s",
                                   init_status, detail);
                    if (core->log)
                        weft_log_write(core->log,
                                       "weft_load: engine initialization failed "
                                       "(status %d): %s",
                                       init_status, detail);
                } else {
                    weft_error_set(NULL,
                                   "weft_load: engine initialization failed "
                                   "(status %d)",
                                   init_status);
                    if (core->log)
                        weft_log_write(core->log,
                                       "weft_load: engine initialization failed "
                                       "(status %d)",
                                       init_status);
                }
            } else {
                weft_error_set(NULL,
                               "weft_load: engine initialization returned a "
                               "NULL engine context");
                if (core->log)
                    weft_log_write(core->log,
                                   "weft_load: engine initialization returned "
                                   "a NULL engine context");
            }
            singleton_load_fail_cleanup(core, 1);
            return NULL;
        }
    }

    core->engine = engine;
    ctx->engine = engine;
    ctx->log = core->log;
    /* Register fork_proxy only after engine/box64 helper atfork callbacks so
     * user fork child callbacks run last, after every internal lock reset. */
    if (weft_runtime_ctx_setup(ctx) != WEFT_OK) {
        if (fns.cleanup)
            fns.cleanup(engine);
        core->engine = NULL;
        singleton_load_fail_cleanup(core, 1);
        return NULL;
    }
    state_lock();
    g_core = core;
    __atomic_store_n(&ctx->state, WEFT_CTX_STATE_LIVE, __ATOMIC_RELEASE);
    state_unlock();

    weft_signal_forward_resolve();
    weft_error_clear(NULL);
    /* The singleton handle address is reused after reload; clear any stale
     * unconsumed error keyed by that pointer before exposing the new instance. */
    weft_error_clear(ctx);
    if (core->log) {
        weft_log_write(core->log,
                       "weft_load: engine initialized (dynarec=%d trace=%d "
                       "exit_policy=%d host_dispatch_signal=%d "
                       "guest_stack_size=%zu)",
                       norm->dynarec, norm->trace, (int)norm->exit_policy,
                       norm->host_dispatch_signal, norm->guest_stack_size);
    }
    return ctx;
}

weft_ctx *weft_load(const weft_config *cfg)
{
    weft_config norm;
    weft_ctx *ctx;

    /* Always install the child-only lock reset before this function can take
     * g_load_lock, so a concurrent fork during first-load initialization
     * cannot inherit a permanently locked load/state mutex. */
    (void)pthread_once(&g_ctx_early_atfork_once, context_early_atfork_init);
    if (__atomic_load_n(&g_fork_child_unsafe, __ATOMIC_ACQUIRE)) {
        weft_error_set(NULL,
                       "weft_load: fork child inherited an interrupted "
                       "initialization or unload cleanup; refusing to reuse "
                       "the torn engine state");
        return NULL;
    }

    if (!normalize_and_validate_config(cfg, &norm))
        return NULL;

    pthread_mutex_lock(&g_load_lock);
    for (;;) {
        int need_wait = 0;

        state_lock();
        while (g_core &&
               (g_core->closing ||
                weft_runtime_ctx_is_closing(&g_singleton_ctx))) {
            if (g_unload_in_progress &&
                pthread_equal(g_unload_thread, pthread_self())) {
                state_unlock();
                pthread_mutex_unlock(&g_load_lock);
                weft_error_set(NULL,
                               "weft_load: context is closing/busy; retry "
                               "after pending unload completes");
                return NULL;
            }
            need_wait = 1;
            break;
        }
        if (need_wait) {
            /* Never sleep on g_state_cond while holding g_load_lock: cleanup
             * re-entry into weft_load (fini/engine cleanup) must be able to
             * acquire g_load_lock and observe closing without deadlocking the
             * unload thread that will broadcast completion. */
            state_unlock();
            pthread_mutex_unlock(&g_load_lock);
            state_lock();
            while (g_core &&
                   (g_core->closing ||
                    weft_runtime_ctx_is_closing(&g_singleton_ctx)))
                pthread_cond_wait(&g_state_cond, &g_state_lock);
            state_unlock();
            pthread_mutex_lock(&g_load_lock);
            continue;
        }
        if (g_core) {
            ctx = load_attach_active_locked(&norm, g_core);
            if (!ctx) {
                if (!weft_dlapi_error_is_set(NULL))
                    weft_error_set(NULL,
                                   "weft_load: configuration conflict with "
                                   "active context");
                state_unlock();
                pthread_mutex_unlock(&g_load_lock);
                return NULL;
            }
            weft_error_clear(NULL);
            weft_error_clear(ctx);
            if (g_core->log)
                weft_log_write(g_core->log,
                               "weft_load: context %p attached to active engine "
                               "(refcount=%d)",
                               (void *)ctx, g_core->refcount);
            state_unlock();
            pthread_mutex_unlock(&g_load_lock);
            return ctx;
        }
        state_unlock();

        /* Serialized by g_load_lock; engine initialization does not hold
         * g_state_lock so unrelated API calls/fini reentry never block on it.
         * g_load_initializing is cleared before releasing g_load_lock so a
         * fork whose prepare waits on g_load_lock sees a completed init. */
        __atomic_store_n(&g_load_initializing, 1, __ATOMIC_RELEASE);
        ctx = load_new_core_locked(&norm);
        __atomic_store_n(&g_load_initializing, 0, __ATOMIC_RELEASE);
        pthread_mutex_unlock(&g_load_lock);
        return ctx;
    }
}

int weft_unload(weft_ctx *w)
{
    struct weft_core *core;
    uint32_t s;
    uint32_t active;

    if (!w) {
        weft_error_set(NULL, "weft_unload: NULL context");
        return WEFT_ERR_INVALID;
    }
    if (__atomic_load_n(&g_fork_child_unsafe, __ATOMIC_ACQUIRE)) {
        weft_error_set(w,
                       "weft_unload: fork child inherited an interrupted "
                       "initialization or unload cleanup; refusing to touch "
                       "the torn engine state");
        return WEFT_ERR_BUSY;
    }

    state_lock();
    if (g_core == NULL || w != &g_singleton_ctx || !weft_ctx_is_live(w)) {
        state_unlock();
        if ((uintptr_t)w >= 0x1000u &&
            ((uintptr_t)w & (sizeof(void *) - 1u)) == 0)
            weft_error_set(w,
                           "weft_unload: unknown or already unloaded context %p",
                           (void *)w);
        else
            weft_error_set(NULL,
                           "weft_unload: unknown or already unloaded context %p",
                           (void *)w);
        return WEFT_ERR_NOT_FOUND;
    }

    core = g_core;
    s = __atomic_load_n(&g_singleton_ctx.state, __ATOMIC_ACQUIRE);
    active = s >> WEFT_CTX_ACTIVE_SHIFT;
    if (core->closing) {
        /* Closing may either be a pending BUSY-close (active operations still
         * draining) or an in-progress cleanup performed by another thread. */
        if (active != 0 || g_unload_in_progress) {
            state_unlock();
            weft_error_set(w,
                           "weft_unload: context is already closing/busy");
            return WEFT_ERR_BUSY;
        }
        goto do_close;
    }
    if (core->refcount > 1) {
        int remaining;
        core->refcount--;
        remaining = core->refcount;
        if (core->log)
            weft_log_write(core->log,
                           "weft_unload: context released (remaining=%d)",
                           remaining);
        state_unlock();
        return WEFT_OK;
    }

    /* Last reference: atomically mark closing while keeping LIVE set (so a
     * retry can distinguish closing from fully unloaded) and check active
     * operations. Pin/unpin are lock-free CAS on the same state word. */
    for (;;) {
        s = __atomic_load_n(&g_singleton_ctx.state, __ATOMIC_ACQUIRE);
        if (!(s & WEFT_CTX_STATE_LIVE)) {
            state_unlock();
            if ((uintptr_t)w >= 0x1000u &&
                ((uintptr_t)w & (sizeof(void *) - 1u)) == 0)
                weft_error_set(
                    w, "weft_unload: unknown or already unloaded context %p",
                    (void *)w);
            else
                weft_error_set(
                    NULL,
                    "weft_unload: unknown or already unloaded context %p",
                    (void *)w);
            return WEFT_ERR_NOT_FOUND;
        }
        active = s >> WEFT_CTX_ACTIVE_SHIFT;
        {
            uint32_t closing_state = s | WEFT_CTX_STATE_CLOSING;
            if (closing_state != s) {
                if (!__atomic_compare_exchange_n(
                        &g_singleton_ctx.state, &s, closing_state, 0,
                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
                    continue;
            }
        }
        if (active != 0) {
            core->closing = 1;
            state_unlock();
            weft_error_set(w,
                           "weft_unload: context is busy (%u active engine "
                           "operations); retry after they finish",
                           (unsigned)active);
            return WEFT_ERR_BUSY;
        }
        break;
    }

do_close:
    core->closing = 1;
    g_unload_in_progress = 1;
    g_unload_thread = pthread_self();
    if (core->log)
        weft_log_write(core->log,
                       "weft_unload: shutting down engine (generation=%llu)",
                       (unsigned long long)core->generation);
    state_unlock();

    /* State lock is not held during stub invalidation, guest fini/dlclose,
     * callback/signature teardown or engine cleanup. */
    weft_runtime_lock_order_require_none("weft_unload cleanup");
    int teardown_rc = singleton_ctx_teardown();
    if (teardown_rc != WEFT_OK) {
        /* Preflight refused before any destructive teardown: restore the
         * singleton to LIVE and clear closing bookkeeping so the context
         * remains valid and unload can be retried after workers/calls exit. */
        state_lock();
        g_unload_in_progress = 0;
        memset(&g_unload_thread, 0, sizeof(g_unload_thread));
        core->closing = 0;
        {
            uint32_t cur = __atomic_load_n(&g_singleton_ctx.state,
                                           __ATOMIC_ACQUIRE);
            cur &= ~WEFT_CTX_STATE_CLOSING;
            __atomic_store_n(&g_singleton_ctx.state, cur, __ATOMIC_RELEASE);
        }
        pthread_cond_broadcast(&g_state_cond);
        state_unlock();
        if (teardown_rc == WEFT_ERR_BUSY) {
            weft_error_set(w,
                           "weft_unload: active guest calls/threads/TLS "
                           "cleanup still active; retry unload after they "
                           "finish");
        }
        return teardown_rc;
    }
    if (__atomic_load_n(&g_fork_child_unsafe, __ATOMIC_ACQUIRE)) {
        /* This thread forked from inside its own unload cleanup (e.g. guest
         * fini destructor). The child's context was already safely invalidated
         * by context_atfork_child; unwind local bookkeeping without invoking
         * engine cleanup on the half-torn inherited engine. */
        core_release_storage(core, 0);
        state_lock();
        if (g_core == core)
            g_core = NULL;
        singleton_ctx_reset();
        g_unload_in_progress = 0;
        pthread_cond_broadcast(&g_state_cond);
        state_unlock();
        weft_error_set(w,
                       "weft_unload: fork child inherited torn unload cleanup; "
                       "engine cleanup skipped");
        return WEFT_ERR_BUSY;
    }
    core_release_storage(core, 1);

    state_lock();
    if (g_core == core)
        g_core = NULL;
    singleton_ctx_reset();
    g_unload_in_progress = 0;
    pthread_cond_broadcast(&g_state_cond);
    state_unlock();
    return WEFT_OK;
}

int weft_runtime_in_torn_child(void)
{
    return __atomic_load_n(&g_fork_child_unsafe, __ATOMIC_ACQUIRE);
}

int weft_ctx_is_live(const weft_ctx *w)
{
    if (w != &g_singleton_ctx)
        return 0;
    return (__atomic_load_n(&g_singleton_ctx.state, __ATOMIC_ACQUIRE) &
            WEFT_CTX_STATE_LIVE) != 0;
}

int weft_runtime_ctx_pin(weft_ctx *w)
{
    uint32_t s;

    if (w != &g_singleton_ctx)
        return WEFT_ERR_NOT_INIT;
    s = __atomic_load_n(&w->state, __ATOMIC_ACQUIRE);
    for (;;) {
        if (s & WEFT_CTX_STATE_CLOSING)
            return WEFT_ERR_BUSY;
        if (!(s & WEFT_CTX_STATE_LIVE))
            return WEFT_ERR_NOT_INIT;
        if ((s >> WEFT_CTX_ACTIVE_SHIFT) >= WEFT_CTX_ACTIVE_MAX)
            return WEFT_ERR_BUSY;
        {
            uint32_t next = s + WEFT_CTX_ACTIVE_INC;
            if (__atomic_compare_exchange_n(&w->state, &s, next, 0,
                                            __ATOMIC_ACQ_REL,
                                            __ATOMIC_ACQUIRE))
                return WEFT_OK;
        }
    }
}

/* Callback/TLS-fini dispatch during teardown may pin a context that is
 * already LIVE|CLOSING (before callback state destruction), but never a fully
 * unloaded/reloaded one. */
int weft_runtime_ctx_pin_callback(weft_ctx *w)
{
    uint32_t s;
    if (w != &g_singleton_ctx)
        return WEFT_ERR_NOT_INIT;
    s = __atomic_load_n(&w->state, __ATOMIC_ACQUIRE);
    for (;;) {
        if (!(s & WEFT_CTX_STATE_LIVE))
            return WEFT_ERR_NOT_INIT;
        if ((s >> WEFT_CTX_ACTIVE_SHIFT) >= WEFT_CTX_ACTIVE_MAX)
            return WEFT_ERR_BUSY;
        {
            uint32_t next = s + WEFT_CTX_ACTIVE_INC;
            if (__atomic_compare_exchange_n(&w->state, &s, next, 0,
                                            __ATOMIC_ACQ_REL,
                                            __ATOMIC_ACQUIRE))
                return WEFT_OK;
        }
    }
}

void weft_runtime_ctx_unpin(weft_ctx *w)
{
    if (w != &g_singleton_ctx)
        return;
    __atomic_fetch_sub(&w->state, WEFT_CTX_ACTIVE_INC, __ATOMIC_RELEASE);
}

int weft_runtime_ctx_is_closing(const weft_ctx *w)
{
    if (w != &g_singleton_ctx)
        return 1;
    return (__atomic_load_n(&w->state, __ATOMIC_ACQUIRE) &
            WEFT_CTX_STATE_CLOSING) != 0;
}

unsigned int weft_runtime_ctx_active_count(const weft_ctx *w)
{
    uint32_t s;
    if (w != &g_singleton_ctx)
        return 0;
    s = __atomic_load_n(&w->state, __ATOMIC_ACQUIRE);
    return (unsigned int)(s >> WEFT_CTX_ACTIVE_SHIFT);
}
