#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "runtime/weft_runtime.h"

#include <dlfcn.h>
#include <limits.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "api/signature_api.h"
#include "signal/forward.h"
#include "loader/dl_api.h"

/*
 * Runtime context module (task 6.1).
 *
 * Implementation notes:
 *   - The root weft_core target must not link libweft-engine.so directly.
 *     Engine hooks are therefore declared weak here; a real libweft-engine or
 *     a unit-test mock can provide strong definitions. If the engine init hook
 *     is absent, weft_load fails cleanly with WEFT_ERR_NOT_INIT and a readable
 *     error instead of crashing.
 *   - weft_load() creates a distinct weft_ctx handle per call; all live
 *     handles share one process-wide engine core. The engine is initialized
 *     by the first handle and cleaned up when the last handle is unloaded.
 *     Additional loads validate their configuration but reuse the active
 *     engine configuration (first-load configuration wins for the singleton
 *     engine).
 *   - A global mutex serializes context/core registry mutations and engine
 *     lifecycle calls. Unloaded context handles are removed from the live
 *     registry and retained as tombstones (not returned to malloc), so stale
 *     pointers can never alias a newly allocated context; stale operations
 *     compare only against the live list and fail safely without UAF.
 */

extern int weft_engine_init(const weft_engine_config *cfg, weft_engine **out)
    __attribute__((weak));
extern void weft_engine_cleanup(weft_engine *e) __attribute__((weak));
extern const char *weft_engine_dlerror(weft_engine *e)
    __attribute__((weak));

typedef int (*weft_engine_init_fn)(const weft_engine_config *, weft_engine **);
typedef void (*weft_engine_cleanup_fn)(weft_engine *);
typedef const char *(*weft_engine_dlerror_fn)(weft_engine *);

static pthread_mutex_t g_engine_resolve_lock = PTHREAD_MUTEX_INITIALIZER;
static void *g_engine_dl_handle = NULL;
static weft_engine_init_fn g_engine_init_fn = NULL;
static weft_engine_cleanup_fn g_engine_cleanup_fn = NULL;
static weft_engine_dlerror_fn g_engine_dlerror_fn = NULL;
static int g_engine_resolve_done = 0;

static int resolve_engine_hooks(void)
{
    int ok = 0;

    if (__atomic_load_n(&g_engine_resolve_done, __ATOMIC_ACQUIRE) &&
        g_engine_init_fn != NULL)
        return 1;
    pthread_mutex_lock(&g_engine_resolve_lock);
    if (g_engine_resolve_done) {
        ok = g_engine_init_fn != NULL;
        pthread_mutex_unlock(&g_engine_resolve_lock);
        return ok;
    }
    g_engine_init_fn = weft_engine_init;
    g_engine_cleanup_fn = weft_engine_cleanup;
    g_engine_dlerror_fn = weft_engine_dlerror;
    if (g_engine_init_fn == NULL) {
        Dl_info info;
        char path[PATH_MAX];
        if (dladdr((void *)(uintptr_t)&weft_load, &info) != 0 &&
            info.dli_fname != NULL) {
            const char *slash = strrchr(info.dli_fname, '/');
            if (slash != NULL) {
                size_t dlen = (size_t)(slash - info.dli_fname);
                if (dlen + sizeof("/libweft-engine.so") < sizeof(path)) {
                    memcpy(path, info.dli_fname, dlen);
                    memcpy(path + dlen, "/libweft-engine.so",
                           sizeof("/libweft-engine.so"));
                    g_engine_dl_handle = dlopen(path, RTLD_NOW | RTLD_LOCAL);
                }
            }
        }
        if (g_engine_dl_handle == NULL)
            g_engine_dl_handle =
                dlopen("libweft-engine.so", RTLD_NOW | RTLD_LOCAL);
        if (g_engine_dl_handle != NULL) {
            g_engine_init_fn = (weft_engine_init_fn)dlsym(
                g_engine_dl_handle, "weft_engine_init");
            g_engine_cleanup_fn = (weft_engine_cleanup_fn)dlsym(
                g_engine_dl_handle, "weft_engine_cleanup");
            g_engine_dlerror_fn = (weft_engine_dlerror_fn)dlsym(
                g_engine_dl_handle, "weft_engine_dlerror");
        }
    }
    ok = g_engine_init_fn != NULL;
    if (ok)
        __atomic_store_n(&g_engine_resolve_done, 1, __ATOMIC_RELEASE);
    else {
        g_engine_init_fn = NULL;
        g_engine_cleanup_fn = NULL;
        g_engine_dlerror_fn = NULL;
    }
    pthread_mutex_unlock(&g_engine_resolve_lock);
    return ok;
}

#define WEFT_MIN_GUEST_STACK (64u * 1024u)
#define WEFT_MAX_GUEST_STACK ((size_t)1024u * 1024u * 1024u)

struct weft_core {
    weft_engine *engine;
    weft_engine_config engine_config;
    char *library_paths;
    char *log_path;
    weft_log *log;
    int refcount;
    uint64_t generation;
};

static pthread_mutex_t g_state_lock = PTHREAD_MUTEX_INITIALIZER;
static struct weft_core *g_core = NULL;
static weft_ctx *g_live_ctxs = NULL;
static weft_ctx *g_retired_ctxs = NULL;

/* Lock-free live-handle table used by validation fast paths (including signal
 * handlers). Mutations happen under g_state_lock; readers only atomically load
 * slots and never dereference the handle value. */
#define WEFT_LIVE_SLOT_COUNT 4096u
#define WEFT_LIVE_TOMBSTONE ((weft_ctx *)(uintptr_t)1)
static weft_ctx *g_live_slots[WEFT_LIVE_SLOT_COUNT];

static size_t live_slot_index(const weft_ctx *w)
{
    return (size_t)((((uintptr_t)w >> 4) * 2654435761u) %
                    WEFT_LIVE_SLOT_COUNT);
}

static void live_slot_add(weft_ctx *w)
{
    size_t i = live_slot_index(w);
    size_t n;
    for (n = 0; n < WEFT_LIVE_SLOT_COUNT; n++) {
        weft_ctx *cur = __atomic_load_n(&g_live_slots[i], __ATOMIC_ACQUIRE);
        if (cur == NULL || cur == WEFT_LIVE_TOMBSTONE) {
            weft_ctx *expected = cur;
            if (__atomic_compare_exchange_n(&g_live_slots[i], &expected, w, 1,
                                            __ATOMIC_RELEASE,
                                            __ATOMIC_ACQUIRE))
                return;
        }
        i = (i + 1u) % WEFT_LIVE_SLOT_COUNT;
    }
    /* Table full: extremely unlikely; fall back to linked-list-only lookup
     * for this handle is impossible in lock-free fast path, so keep going
     * with the primary path (validation uses same slot table). */
}

static void live_slot_remove(weft_ctx *w)
{
    size_t i = live_slot_index(w);
    size_t n;
    for (n = 0; n < WEFT_LIVE_SLOT_COUNT; n++) {
        weft_ctx *cur = __atomic_load_n(&g_live_slots[i], __ATOMIC_ACQUIRE);
        if (cur == NULL)
            return;
        if (cur == w) {
            weft_ctx *expected = w;
            __atomic_compare_exchange_n(&g_live_slots[i], &expected,
                                        WEFT_LIVE_TOMBSTONE, 1,
                                        __ATOMIC_RELEASE, __ATOMIC_ACQUIRE);
            return;
        }
        i = (i + 1u) % WEFT_LIVE_SLOT_COUNT;
    }
}
static uint64_t g_next_generation = 1;
static pthread_once_t g_ctx_atfork_once = PTHREAD_ONCE_INIT;

/* Serialize context lifecycle state with fork so a forked child sees a
 * consistent registry/core snapshot. The handler is registered after the
 * fork module's atfork proxy, so prepare ordering is context lock -> fork
 * lock (matching weft_load's state-lock -> fork-lock order) and cannot
 * deadlock with a concurrent load/unload. */
static void context_atfork_prepare(void)
{
    (void)pthread_mutex_lock(&g_state_lock);
}

static void context_atfork_parent(void)
{
    (void)pthread_mutex_unlock(&g_state_lock);
}

extern void weft_loader_after_fork(void);
extern void weft_callback_after_fork(void);
extern void weft_signature_after_fork(void);
extern void weft_dlapi_after_fork(void);
extern void weft_signal_after_fork(void);
extern void weft_fork_after_fork_child(void);
extern void weft_log_after_fork(void);
extern void weft_registry_after_fork(void);

static void context_atfork_child(void)
{
    (void)pthread_mutex_unlock(&g_state_lock);
    weft_loader_after_fork();
    weft_callback_after_fork();
    weft_signature_after_fork();
    weft_dlapi_after_fork();
    weft_signal_after_fork();
    weft_log_after_fork();
    weft_registry_after_fork();
    weft_fork_after_fork_child();
}

static void context_atfork_init(void)
{
    (void)pthread_atfork(context_atfork_prepare, context_atfork_parent,
                         context_atfork_child);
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
                               const char *log_path)
{
    memset(ec, 0, sizeof(*ec));
    ec->library_paths = library_paths;
    ec->dynarec = cfg->dynarec;
    ec->trace = cfg->trace;
    ec->log_path = log_path;
    ec->exit_policy = cfg->exit_policy;
    ec->host_dispatch_signal = cfg->host_dispatch_signal;
    ec->guest_stack_size = cfg->guest_stack_size;
}

static void ctx_free(weft_ctx *ctx)
{
    if (!ctx)
        return;
    /* Remove from the lock-free live table before marking dead/teardown so
     * stale handles fail liveness checks in every path. */
    live_slot_remove(ctx);
    /* Mark the handle dead before teardown so concurrent liveness checks and
     * module teardown (callback/loader) never treat it as usable. */
    __atomic_store_n(&ctx->live, 0, __ATOMIC_RELEASE);
    /* Coordinate per-context teardown: close loader handles, destroy callback
     * registries/engine hook bindings, quarantine signature stubs, destroy
     * fork state, and release dl_api error/handle slots. */
    weft_runtime_ctx_teardown(ctx);
    free(ctx->library_paths);
    free(ctx->log_path);
    ctx->library_paths = NULL;
    ctx->log_path = NULL;
    ctx->core = NULL;
    ctx->engine = NULL;
    ctx->log = NULL;
    memset(&ctx->config, 0, sizeof(ctx->config));
    memset(&ctx->engine_config, 0, sizeof(ctx->engine_config));
    /* Never return this address to malloc: stale pointers must remain
     * distinguishable from any future live context (tombstone identity). */
    ctx->next_live = g_retired_ctxs;
    g_retired_ctxs = ctx;
}

static void core_destroy(struct weft_core *core, int cleanup_engine)
{
    if (!core)
        return;
    if (cleanup_engine && core->engine && g_engine_cleanup_fn)
        g_engine_cleanup_fn(core->engine);
    if (core->log)
        weft_log_close(core->log);
    free(core->library_paths);
    free(core->log_path);
    free(core);
}

static int normalize_and_validate_config(const weft_config *in,
                                         weft_config *out)
{
    if (!in) {
        memset(out, 0, sizeof(*out));
        out->dynarec = -1;
        out->exit_policy = WEFT_EXIT_LINUX;
        return 1;
    }
    *out = *in;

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

static weft_ctx *load_attach_active_locked(const weft_config *norm,
                                           struct weft_core *core)
{
    weft_ctx *ctx = (weft_ctx *)calloc(1, sizeof(*ctx));

    if (!ctx)
        return NULL;
    ctx->core = core;
    ctx->engine = core->engine;
    ctx->config = *norm;
    ctx->engine_config = core->engine_config;
    ctx->log = core->log;
    if (!copy_strings(norm, &ctx->library_paths, &ctx->log_path)) {
        ctx_free(ctx);
        return NULL;
    }
    ctx->config.library_paths = ctx->library_paths;
    ctx->config.log_path = ctx->log_path;
    ctx->generation = g_next_generation++;
    if (weft_dlapi_error_init(ctx) != WEFT_OK) {
        ctx_free(ctx);
        return NULL;
    }
    if (weft_runtime_ctx_setup(ctx) != WEFT_OK) {
        ctx_free(ctx);
        return NULL;
    }
    pthread_once(&g_ctx_atfork_once, context_atfork_init);
    __atomic_store_n(&ctx->live, 1, __ATOMIC_RELEASE);
    live_slot_add(ctx);
    ctx->next_live = g_live_ctxs;
    g_live_ctxs = ctx;
    core->refcount++;
    return ctx;
}

static weft_ctx *load_new_core_locked(const weft_config *norm)
{
    struct weft_core *core = NULL;
    weft_ctx *ctx = NULL;
    weft_engine *engine = NULL;
    int init_status;

    core = (struct weft_core *)calloc(1, sizeof(*core));
    ctx = (weft_ctx *)calloc(1, sizeof(*ctx));
    if (!core || !ctx) {
        free(core);
        free(ctx);
        weft_error_set(NULL, "weft_load: out of memory");
        return NULL;
    }

    core->refcount = 1;
    core->generation = g_next_generation++;
    if (!copy_strings(norm, &core->library_paths, &core->log_path)) {
        weft_error_set(NULL, "weft_load: out of memory copying configuration");
        core_destroy(core, 0);
        free(ctx);
        return NULL;
    }
    fill_engine_config(&core->engine_config, norm, core->library_paths,
                       core->log_path);

    ctx->core = core;
    ctx->config = *norm;
    ctx->engine_config = core->engine_config;
    ctx->generation = g_next_generation++;
    if (!copy_strings(norm, &ctx->library_paths, &ctx->log_path)) {
        weft_error_set(NULL, "weft_load: out of memory copying configuration");
        ctx_free(ctx);
        core_destroy(core, 0);
        return NULL;
    }
    ctx->config.library_paths = ctx->library_paths;
    ctx->config.log_path = ctx->log_path;

    if (norm->log_path && norm->log_path[0] != '\0') {
        char errbuf[256];
        int log_status =
            weft_log_open(&core->log, norm->log_path, errbuf, sizeof(errbuf));
        if (log_status != WEFT_OK) {
            weft_error_set(NULL, "weft_load: %s",
                           errbuf[0] ? errbuf : "cannot open log_path");
            ctx_free(ctx);
            core_destroy(core, 0);
            return NULL;
        }
        ctx->log = core->log;
    }

    if (weft_dlapi_error_init(ctx) != WEFT_OK) {
        weft_error_set(NULL, "weft_load: out of memory registering context");
        ctx_free(ctx);
        core_destroy(core, 0);
        return NULL;
    }

    if (weft_runtime_ctx_setup(ctx) != WEFT_OK) {
        ctx_free(ctx);
        core_destroy(core, 0);
        return NULL;
    }
    pthread_once(&g_ctx_atfork_once, context_atfork_init);

    if (!resolve_engine_hooks() || !g_engine_init_fn) {
        if (core->log)
            weft_log_write(core->log, "weft_load: engine API unavailable");
        weft_error_set(NULL,
                       "weft_load: engine initialization unavailable "
                       "(weft_engine_init is not linked/resolved)");
        ctx_free(ctx);
        core_destroy(core, 0);
        return NULL;
    }

    init_status = g_engine_init_fn(&core->engine_config, &engine);
    if (init_status != WEFT_OK || !engine) {
        const char *detail = NULL;
        if (engine && g_engine_dlerror_fn)
            detail = g_engine_dlerror_fn(engine);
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
                           "weft_load: engine initialization returned a NULL "
                           "engine context");
            if (core->log)
                weft_log_write(core->log,
                               "weft_load: engine initialization returned a "
                               "NULL engine context");
        }
        ctx_free(ctx);
        core_destroy(core, 0);
        return NULL;
    }

    core->engine = engine;
    ctx->engine = engine;
    ctx->log = core->log;
    g_core = core;

    __atomic_store_n(&ctx->live, 1, __ATOMIC_RELEASE);
    live_slot_add(ctx);
    ctx->next_live = g_live_ctxs;
    g_live_ctxs = ctx;

    weft_signal_forward_resolve();
    weft_error_clear(NULL);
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

    if (!normalize_and_validate_config(cfg, &norm))
        return NULL;

    pthread_mutex_lock(&g_state_lock);
    if (g_core) {
        ctx = load_attach_active_locked(&norm, g_core);
        if (!ctx) {
            if (!weft_dlapi_error_is_set(NULL))
                weft_error_set(NULL,
                               "weft_load: out of memory creating context");
            pthread_mutex_unlock(&g_state_lock);
            return NULL;
        }
        weft_error_clear(NULL);
        if (g_core->log)
            weft_log_write(g_core->log,
                           "weft_load: context %p attached to active engine "
                           "(refcount=%d)",
                           (void *)ctx, g_core->refcount);
        pthread_mutex_unlock(&g_state_lock);
        return ctx;
    }

    ctx = load_new_core_locked(&norm);
    if (!ctx) {
        pthread_mutex_unlock(&g_state_lock);
        return NULL;
    }
    pthread_mutex_unlock(&g_state_lock);
    return ctx;
}

int weft_unload(weft_ctx *w)
{
    weft_ctx **link;
    weft_ctx *found = NULL;
    struct weft_core *core;

    if (!w) {
        weft_error_set(NULL, "weft_unload: NULL context");
        return WEFT_ERR_INVALID;
    }

    pthread_mutex_lock(&g_state_lock);
    /* Only pointer-value comparisons against the live registry are done
     * before w is proven live, so stale/freed handles never dereference. */
    for (link = &g_live_ctxs; *link; link = &(*link)->next_live) {
        if (*link == w) {
            found = *link;
            *link = found->next_live;
            found->next_live = NULL;
            break;
        }
    }
    if (!found) {
        pthread_mutex_unlock(&g_state_lock);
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

    core = found->core;
    ctx_free(found);

    core->refcount--;
    if (core->refcount > 0) {
        if (core->log)
            weft_log_write(core->log,
                           "weft_unload: context released (remaining=%d)",
                           core->refcount);
        pthread_mutex_unlock(&g_state_lock);
        return WEFT_OK;
    }

    if (core->log)
        weft_log_write(core->log,
                       "weft_unload: shutting down engine (generation=%llu)",
                       (unsigned long long)core->generation);
    g_core = NULL;
    core_destroy(core, 1);
    pthread_mutex_unlock(&g_state_lock);
    return WEFT_OK;
}

int weft_ctx_is_live(const weft_ctx *w)
{
    size_t i;
    size_t n;

    if (!w || (uintptr_t)w < 0x1000u ||
        ((uintptr_t)w & (sizeof(void *) - 1u)) != 0)
        return 0;
    i = live_slot_index(w);
    for (n = 0; n < WEFT_LIVE_SLOT_COUNT; n++) {
        weft_ctx *cur = __atomic_load_n(&g_live_slots[i], __ATOMIC_ACQUIRE);
        if (cur == NULL)
            return 0;
        if (cur == w)
            return 1;
        i = (i + 1u) % WEFT_LIVE_SLOT_COUNT;
    }
    return 0;
}
