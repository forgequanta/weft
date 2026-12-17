/* Public hostfunc/hostdata registration and callback bridge integration
 * (task 4.7).
 *
 * Wires per-context registries (4.1) to the generic callback dispatcher
 * (4.2/4.4) and the real engine hooks (4.5 callback bridge + 4.6 symbol
 * resolver). Engine symbols are weak references plus an $ORIGIN dlopen
 * fallback so callers only need to link libweft.so.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "runtime/weft_runtime.h"

#include <dlfcn.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bridge/vaargs.h"
#include "bridge/weft_bridge.h"
#include "registry/weft_registry.h"
#include "runtime/thread.h"

/* Weak engine hooks: if the host links libweft-engine we use them directly,
 * otherwise resolve them from libweft-engine.so next to libweft.so. */
extern void *weft_engine_make_callback_bridge(weft_engine *e,
                                              const void *host_entry,
                                              const char *signature,
                                              uint32_t token)
    __attribute__((weak));
extern int weft_engine_set_callback_dispatcher(
    weft_engine *e, weft_engine_callback_dispatch_fn fn, void *user)
    __attribute__((weak));
extern int weft_engine_invalidate_callback_bridge(weft_engine *e,
                                                  const void *host_entry,
                                                  const char *signature)
    __attribute__((weak));
extern int weft_engine_set_symbol_resolver(weft_engine *e, void *fn, void *user)
    __attribute__((weak));
extern const char *weft_engine_dlerror(weft_engine *e)
    __attribute__((weak));

typedef void *(*cb_make_bridge_fn)(weft_engine *, const void *, const char *,
                                   uint32_t);
typedef int (*cb_set_dispatcher_fn)(weft_engine *,
                                    weft_engine_callback_dispatch_fn, void *);
typedef int (*cb_invalidate_fn)(weft_engine *, const void *, const char *);
typedef int (*cb_set_resolver_fn)(weft_engine *, void *, void *);
typedef const char *(*cb_engine_dlerror_fn)(weft_engine *);

typedef struct callback_engine_fns {
    cb_make_bridge_fn make_bridge;
    cb_set_dispatcher_fn set_dispatcher;
    cb_invalidate_fn invalidate_bridge;
    cb_set_resolver_fn set_resolver;
    cb_engine_dlerror_fn dlerror;
} callback_engine_fns;

static pthread_mutex_t g_engine_resolve_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_engine_resolved = 0;
static void *g_engine_dl_handle = NULL;
static callback_engine_fns g_engine_fns;
static const char g_callback_origin_anchor;

static void engine_bind_missing(void *dl_handle)
{
    void *sym;

    if (!g_engine_fns.make_bridge && dl_handle) {
        sym = dlsym(dl_handle, "weft_engine_make_callback_bridge");
        if (sym)
            g_engine_fns.make_bridge = (cb_make_bridge_fn)sym;
    }
    if (!g_engine_fns.set_dispatcher && dl_handle) {
        sym = dlsym(dl_handle, "weft_engine_set_callback_dispatcher");
        if (sym)
            g_engine_fns.set_dispatcher = (cb_set_dispatcher_fn)sym;
    }
    if (!g_engine_fns.invalidate_bridge && dl_handle) {
        sym = dlsym(dl_handle, "weft_engine_invalidate_callback_bridge");
        if (sym)
            g_engine_fns.invalidate_bridge = (cb_invalidate_fn)sym;
    }
    if (!g_engine_fns.set_resolver && dl_handle) {
        sym = dlsym(dl_handle, "weft_engine_set_symbol_resolver");
        if (sym)
            g_engine_fns.set_resolver = (cb_set_resolver_fn)sym;
    }
    if (!g_engine_fns.dlerror && dl_handle) {
        sym = dlsym(dl_handle, "weft_engine_dlerror");
        if (sym)
            g_engine_fns.dlerror = (cb_engine_dlerror_fn)sym;
    }
}

static void engine_resolve_locked(void)
{
    Dl_info info;
    char path[4096];
    void *h = NULL;

    if (g_engine_resolved)
        return;
    g_engine_resolved = 1;
    memset(&g_engine_fns, 0, sizeof(g_engine_fns));
    if (weft_engine_make_callback_bridge)
        g_engine_fns.make_bridge = weft_engine_make_callback_bridge;
    if (weft_engine_set_callback_dispatcher)
        g_engine_fns.set_dispatcher = weft_engine_set_callback_dispatcher;
    if (weft_engine_invalidate_callback_bridge)
        g_engine_fns.invalidate_bridge = weft_engine_invalidate_callback_bridge;
    if (weft_engine_set_symbol_resolver)
        g_engine_fns.set_resolver = weft_engine_set_symbol_resolver;
    if (weft_engine_dlerror)
        g_engine_fns.dlerror = weft_engine_dlerror;

    if (g_engine_fns.make_bridge && g_engine_fns.set_dispatcher &&
        g_engine_fns.invalidate_bridge && g_engine_fns.set_resolver)
        return;

    memset(&info, 0, sizeof(info));
    if (dladdr((const void *)&g_callback_origin_anchor, &info) &&
        info.dli_fname) {
        const char *slash = strrchr(info.dli_fname, '/');
        if (slash) {
            size_t dlen = (size_t)(slash - info.dli_fname);
            int n = snprintf(path, sizeof(path), "%.*s/libweft-engine.so",
                             (int)dlen, info.dli_fname);
            if (n > 0 && (size_t)n < sizeof(path))
                h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
        }
    }
    if (!h)
        h = dlopen("libweft-engine.so", RTLD_NOW | RTLD_LOCAL);
    if (h) {
        g_engine_dl_handle = h;
        engine_bind_missing(h);
    }
}

static void engine_get_fns(callback_engine_fns *out)
{
    pthread_mutex_lock(&g_engine_resolve_lock);
    engine_resolve_locked();
    *out = g_engine_fns;
    pthread_mutex_unlock(&g_engine_resolve_lock);
}

/* ------------------------------------------------------------------------- */
/* Per-context state                                                         */
/* ------------------------------------------------------------------------- */

typedef struct callback_ctx_state {
    weft_ctx *ctx;
    uint64_t generation;
    weft_engine *engine;
    weft_registry *reg;
    int hooks_installed;
    struct callback_ctx_state *next;
} callback_ctx_state;

static pthread_mutex_t g_cb_lock = PTHREAD_MUTEX_INITIALIZER;
static callback_ctx_state *g_cb_states = NULL;
static callback_ctx_state *g_cb_active_state = NULL;
static uint64_t g_next_global_token = 1;

static int callback_resolver(void *user, const char *name,
                             const char *requester, weft_symbol_kind kind,
                             uintptr_t *out_addr, uintptr_t *out_end,
                             size_t *out_size, char *errbuf, size_t errlen);
static int callback_dispatch(void *user, const void *host_entry,
                             const char *signature, uint32_t token,
                             const weft_guest_regs *in_regs,
                             weft_guest_regs *out_regs,
                             unsigned char x87_ret[16], uint32_t *out_flags,
                             char *errbuf, size_t errlen);

static void set_resolver_err(char *errbuf, size_t errlen, const char *fmt, ...)
{
    if (errbuf != NULL && errlen > 0) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(errbuf, errlen, fmt, ap);
        va_end(ap);
    }
}

static int ctx_is_live_or_error(weft_ctx *w, const char *op)
{
    uintptr_t addr = (uintptr_t)w;

    if (w == NULL) {
        weft_error_set(NULL, "%s: context is NULL", op);
        return 0;
    }
    if (addr < 0x1000u || (addr & (sizeof(void *) - 1u)) != 0) {
        weft_error_set(NULL, "%s: invalid context pointer %p", op, (void *)w);
        return 0;
    }
    if (!weft_ctx_is_live(w)) {
        weft_error_set(w, "%s: context %p is unloaded or invalid", op,
                       (void *)w);
        return 0;
    }
    return 1;
}

static callback_ctx_state *state_find_locked(weft_ctx *w, uint64_t generation)
{
    callback_ctx_state *st;

    for (st = g_cb_states; st != NULL; st = st->next) {
        if (st->ctx == w && st->generation == generation)
            return st;
    }
    return NULL;
}

static void purge_stale_locked(callback_ctx_state *keep)
{
    callback_ctx_state **link = &g_cb_states;

    while (*link != NULL) {
        callback_ctx_state *st = *link;
        if (st != keep && st != g_cb_active_state &&
            !weft_ctx_is_live(st->ctx)) {
            *link = st->next;
            if (st->reg != NULL)
                weft_registry_destroy(st->reg);
            free(st);
        } else {
            link = &st->next;
        }
    }
}

static callback_ctx_state *state_get_locked(weft_ctx *w, int create)
{
    uint64_t gen;
    callback_ctx_state *st;

    if (!ctx_is_live_or_error(w, "weft callback"))
        return NULL;
    gen = w->generation;
    st = state_find_locked(w, gen);
    if (st != NULL) {
        if (st->engine != w->engine) {
            st->engine = w->engine;
            st->hooks_installed = 0;
        }
        return st;
    }
    if (!create)
        return NULL;
    st = (callback_ctx_state *)calloc(1, sizeof(*st));
    if (st == NULL) {
        weft_error_set(NULL, "weft callback: out of memory");
        return NULL;
    }
    if (weft_registry_create(&st->reg) != WEFT_OK) {
        free(st);
        weft_error_set(NULL, "weft callback: out of memory creating registry");
        return NULL;
    }
    st->ctx = w;
    st->generation = gen;
    st->engine = w->engine;
    st->hooks_installed = 0;
    st->next = g_cb_states;
    g_cb_states = st;
    return st;
}

static int ensure_hooks_locked(callback_ctx_state *state)
{
    callback_engine_fns fns;
    int rc;

    if (state == NULL)
        return WEFT_ERR_INVALID;
    if (state->engine == NULL) {
        weft_error_set(state->ctx,
                       "weft callback: engine context is not initialized");
        return WEFT_ERR_NOT_INIT;
    }
    if (state->hooks_installed && g_cb_active_state == state)
        return WEFT_OK;

    engine_get_fns(&fns);
    if (!fns.make_bridge || !fns.set_dispatcher || !fns.invalidate_bridge ||
        !fns.set_resolver) {
        weft_error_set(state->ctx,
                       "weft callback: engine hook API unavailable "
                       "(libweft-engine.so not resolved)");
        return WEFT_ERR_NOT_INIT;
    }

    rc = fns.set_resolver(state->engine,
                          (void *)(uintptr_t)&callback_resolver, state);
    if (rc != WEFT_OK) {
        const char *detail = fns.dlerror ? fns.dlerror(state->engine) : NULL;
        weft_error_set(state->ctx,
                       "weft callback: failed to install symbol resolver "
                       "(%d%s%s)",
                       rc, detail ? ": " : "", detail ? detail : "");
        return rc;
    }
    rc = fns.set_dispatcher(state->engine, &callback_dispatch, state);
    if (rc != WEFT_OK) {
        const char *detail = fns.dlerror ? fns.dlerror(state->engine) : NULL;
        (void)fns.set_resolver(state->engine, NULL, NULL);
        weft_error_set(state->ctx,
                       "weft callback: failed to install callback dispatcher "
                       "(%d%s%s)",
                       rc, detail ? ": " : "", detail ? detail : "");
        return rc;
    }
    state->hooks_installed = 1;
    g_cb_active_state = state;
    purge_stale_locked(state);
    return WEFT_OK;
}

/* ------------------------------------------------------------------------- */
/* Engine resolver hook                                                      */
/* ------------------------------------------------------------------------- */


static int find_entry_by_token_any(callback_ctx_state *primary, uint32_t token,
                                  const weft_reg_entry **out)
{
    callback_ctx_state *st;
    int rc;

    if (out != NULL)
        *out = NULL;
    if (primary != NULL && primary->reg != NULL &&
        weft_ctx_is_live(primary->ctx)) {
        rc = weft_registry_find_by_token(primary->reg, token, out);
        if (rc == WEFT_OK)
            return WEFT_OK;
    }
    pthread_mutex_lock(&g_cb_lock);
    for (st = g_cb_states; st != NULL; st = st->next) {
        if (st == primary || st->reg == NULL ||
            !weft_ctx_is_live(st->ctx))
            continue;
        rc = weft_registry_find_by_token(st->reg, token, out);
        if (rc == WEFT_OK) {
            pthread_mutex_unlock(&g_cb_lock);
            return WEFT_OK;
        }
    }
    pthread_mutex_unlock(&g_cb_lock);
    return WEFT_ERR_NOT_FOUND;
}

static int find_entry_by_name_any(callback_ctx_state *primary,
                                  const char *name, weft_reg_kind want,
                                  const weft_reg_entry **out,
                                  callback_ctx_state **out_state)
{
    callback_ctx_state *st;
    int rc = WEFT_ERR_NOT_FOUND;

    if (out != NULL)
        *out = NULL;
    if (out_state != NULL)
        *out_state = (primary != NULL && weft_ctx_is_live(primary->ctx))
                         ? primary
                         : NULL;
    if (primary != NULL && primary->reg != NULL &&
        weft_ctx_is_live(primary->ctx)) {
        rc = weft_registry_find_by_name(primary->reg, name, want, out);
        if (rc == WEFT_OK || rc == WEFT_ERR_CONFLICT)
            return rc;
    }
    pthread_mutex_lock(&g_cb_lock);
    for (st = g_cb_states; st != NULL; st = st->next) {
        if (st == primary || st->reg == NULL ||
            !weft_ctx_is_live(st->ctx))
            continue;
        rc = weft_registry_find_by_name(st->reg, name, want, out);
        if (rc == WEFT_OK || rc == WEFT_ERR_CONFLICT) {
            if (out_state != NULL)
                *out_state = st;
            pthread_mutex_unlock(&g_cb_lock);
            return rc;
        }
    }
    pthread_mutex_unlock(&g_cb_lock);
    return rc;
}

static int callback_resolver(void *user, const char *name,
                             const char *requester, weft_symbol_kind kind,
                             uintptr_t *out_addr, uintptr_t *out_end,
                             size_t *out_size, char *errbuf, size_t errlen)
{
    callback_ctx_state *state = (callback_ctx_state *)user;
    callback_ctx_state *owner = state;
    const weft_reg_entry *ent = NULL;
    weft_reg_kind want;
    int rc;

    (void)requester;
    if (errbuf != NULL && errlen > 0)
        errbuf[0] = '\0';
    if (out_addr != NULL)
        *out_addr = 0;
    if (out_end != NULL)
        *out_end = 0;
    if (out_size != NULL)
        *out_size = 0;
    if (state == NULL || state->reg == NULL || name == NULL ||
        name[0] == '\0' || out_addr == NULL) {
        set_resolver_err(errbuf, errlen, "invalid registry resolver request");
        return WEFT_ERR_NOT_FOUND;
    }

    if (kind == WEFT_SYMBOL_KIND_FUNC)
        want = WEFT_REG_KIND_FUNC;
    else if (kind == WEFT_SYMBOL_KIND_DATA)
        want = WEFT_REG_KIND_DATA;
    else
        want = WEFT_REG_KIND_ANY;

    rc = find_entry_by_name_any(state, name, want, &ent, &owner);
    if (rc == WEFT_ERR_CONFLICT) {
        const weft_reg_entry *any = NULL;
        if (owner != NULL && owner->reg != NULL &&
            weft_registry_find_by_name(owner->reg, name, WEFT_REG_KIND_ANY,
                                       &any) == WEFT_OK &&
            any != NULL) {
            if (kind == WEFT_SYMBOL_KIND_FUNC &&
                any->kind == WEFT_REG_KIND_DATA) {
                set_resolver_err(errbuf, errlen,
                                 "hostdata '%s' is not callable as a function",
                                 name);
                return WEFT_ERR_CONFLICT;
            }
            if (kind == WEFT_SYMBOL_KIND_DATA &&
                any->kind == WEFT_REG_KIND_FUNC) {
                set_resolver_err(errbuf, errlen,
                                 "hostfunc '%s' cannot be resolved as data",
                                 name);
                return WEFT_ERR_CONFLICT;
            }
        }
        set_resolver_err(errbuf, errlen,
                         "symbol '%s' kind conflicts with registration", name);
        return WEFT_ERR_CONFLICT;
    }
    if (rc != WEFT_OK || ent == NULL ||
        !weft_registry_entry_is_valid(ent)) {
        set_resolver_err(errbuf, errlen, "symbol '%s' is not registered",
                         name);
        return WEFT_ERR_NOT_FOUND;
    }

    if (ent->kind == WEFT_REG_KIND_FUNC) {
        void *bridge;
        uintptr_t addr;
        if (kind == WEFT_SYMBOL_KIND_DATA) {
            set_resolver_err(errbuf, errlen,
                             "hostfunc '%s' cannot be resolved as data", name);
            return WEFT_ERR_CONFLICT;
        }
        bridge = atomic_load_explicit(&ent->guest_bridge,
                                      memory_order_acquire);
        addr = bridge != NULL ? (uintptr_t)bridge
                              : (uintptr_t)ent->entry;
        if (addr == 0) {
            set_resolver_err(errbuf, errlen,
                             "hostfunc '%s' has no callable address", name);
            return WEFT_ERR_NOT_FOUND;
        }
        *out_addr = addr;
        if (out_end != NULL)
            *out_end = addr + sizeof(void *);
        if (out_size != NULL)
            *out_size = sizeof(void *);
        return WEFT_OK;
    }

    if (ent->kind == WEFT_REG_KIND_DATA) {
        uintptr_t addr = (uintptr_t)ent->entry;
        if (kind == WEFT_SYMBOL_KIND_FUNC) {
            set_resolver_err(errbuf, errlen,
                             "hostdata '%s' is not callable as a function",
                             name);
            return WEFT_ERR_CONFLICT;
        }
        if (addr == 0) {
            set_resolver_err(errbuf, errlen,
                             "hostdata '%s' has no address", name);
            return WEFT_ERR_NOT_FOUND;
        }
        *out_addr = addr;
        if (out_end != NULL)
            *out_end = addr + sizeof(void *);
        if (out_size != NULL)
            *out_size = sizeof(void *);
        return WEFT_OK;
    }

    set_resolver_err(errbuf, errlen, "symbol '%s' has unsupported kind %d",
                     name, (int)ent->kind);
    return WEFT_ERR_NOT_FOUND;
}

/* ------------------------------------------------------------------------- */
/* Engine callback dispatcher hook                                           */
/* ------------------------------------------------------------------------- */

static int return_type_uses_x87(const weft_sig_type *ret)
{
    weft_x64_type_class cls;
    char err[128];

    if (ret == NULL)
        return 0;
    if (ret->kind == WEFT_SIG_LONG_DOUBLE)
        return 1;
    if (ret->kind != WEFT_SIG_STRUCT && ret->kind != WEFT_SIG_UNION)
        return 0;
    err[0] = '\0';
    if (weft_x64_classify_type(ret, &cls, err, sizeof(err)) != WEFT_OK)
        return 0;
    return cls.cls[0] == WEFT_X64_CLASS_X87 &&
           cls.cls[1] == WEFT_X64_CLASS_X87UP;
}

static int callback_dispatch(void *user, const void *host_entry,
                             const char *signature, uint32_t token,
                             const weft_guest_regs *in_regs,
                             weft_guest_regs *out_regs,
                             unsigned char x87_ret[16], uint32_t *out_flags,
                             char *errbuf, size_t errlen)
{
    callback_ctx_state *state = (callback_ctx_state *)user;
    const weft_reg_entry *entry = NULL;
    weft_bridge_frame in_frame, out_frame;
    int rc;

    if (errbuf != NULL && errlen > 0)
        errbuf[0] = '\0';
    if (out_flags != NULL)
        *out_flags = 0;
    if (state == NULL || state->reg == NULL || in_regs == NULL ||
        out_regs == NULL || x87_ret == NULL || out_flags == NULL ||
        signature == NULL) {
        set_resolver_err(errbuf, errlen,
                         "callback dispatcher: invalid argument");
        return WEFT_ERR_INVALID;
    }
    rc = find_entry_by_token_any(state, token, &entry);
    if (rc != WEFT_OK || entry == NULL) {
        set_resolver_err(errbuf, errlen,
                         "callback dispatcher: unknown token %u",
                         (unsigned)token);
        return WEFT_ERR_NOT_FOUND;
    }
    if (!weft_registry_entry_is_valid(entry)) {
        set_resolver_err(errbuf, errlen,
                         "callback dispatcher: token %u is tombstoned",
                         (unsigned)token);
        return WEFT_ERR_NOT_FOUND;
    }
    if (entry->kind != WEFT_REG_KIND_FUNC) {
        set_resolver_err(errbuf, errlen,
                         "callback dispatcher: token %u is not callable",
                         (unsigned)token);
        return WEFT_ERR_CONFLICT;
    }
    if (entry->signature == NULL ||
        strcmp(entry->signature, signature) != 0) {
        set_resolver_err(errbuf, errlen,
                         "callback dispatcher: signature mismatch for token "
                         "%u",
                         (unsigned)token);
        return WEFT_ERR_CONFLICT;
    }
    if (entry->entry != host_entry && entry->host_entry != host_entry) {
        set_resolver_err(errbuf, errlen,
                         "callback dispatcher: host entry mismatch for token "
                         "%u",
                         (unsigned)token);
        return WEFT_ERR_CONFLICT;
    }

    memset(&in_frame, 0, sizeof(in_frame));
    in_frame.regs = *in_regs;
    memset(&out_frame, 0, sizeof(out_frame));
    rc = weft_runtime_call_enter(state->ctx);
    if (rc != WEFT_OK) {
        set_resolver_err(errbuf, errlen, "callback dispatcher: %s",
                         weft_thread_nesting_error());
        return rc;
    }
    rc = weft_bridge_vaargs_call_entry(entry, &in_frame, &out_frame, errbuf,
                                       errlen);
    weft_runtime_call_leave(state->ctx);
    if (rc != WEFT_OK)
        return rc;

    *out_regs = out_frame.regs;
    memcpy(x87_ret, out_frame.x87_ret, 16);
    if (return_type_uses_x87(entry->parsed != NULL ? &entry->parsed->ret
                                                   : NULL))
        *out_flags |= WEFT_ENGINE_CALLBACK_X87_RETURN;
    return WEFT_OK;
}

/* ------------------------------------------------------------------------- */
/* Registration helper                                                       */
/* ------------------------------------------------------------------------- */

static int finish_func_registration_locked(weft_ctx *w,
                                           callback_ctx_state *state,
                                           weft_reg_entry *entry,
                                           const void *fn, const char *name,
                                           const char *signature)
{
    callback_engine_fns fns;
    void *existing_bridge;
    uint32_t existing_token;
    uint32_t token;
    void *bridge;
    int rc;

    existing_bridge =
        atomic_load_explicit(&entry->guest_bridge, memory_order_acquire);
    existing_token = atomic_load_explicit(&entry->token, memory_order_acquire);
    if (existing_bridge != NULL && existing_token != 0) {
        rc = ensure_hooks_locked(state);
        if (rc != WEFT_OK)
            weft_error_set(w, "weft_register_hostfunc: %s",
                           "failed to install engine hooks");
        return rc;
    }

    rc = ensure_hooks_locked(state);
    if (rc != WEFT_OK) {
        (void)weft_registry_unregister(state->reg, fn, name);
        return rc;
    }
    if (g_next_global_token == 0 || g_next_global_token > UINT32_MAX) {
        (void)weft_registry_unregister(state->reg, fn, name);
        weft_error_set(w, "weft_register_hostfunc: callback token space "
                          "exhausted");
        return WEFT_ERR_CONFLICT;
    }
    token = (uint32_t)g_next_global_token++;
    engine_get_fns(&fns);
    if (!fns.make_bridge || !fns.invalidate_bridge) {
        (void)weft_registry_unregister(state->reg, fn, name);
        weft_error_set(w, "weft_register_hostfunc: engine hook API "
                          "unavailable");
        return WEFT_ERR_NOT_INIT;
    }
    bridge = fns.make_bridge(state->engine, fn, signature, token);
    if (bridge == NULL) {
        const char *detail = fns.dlerror ? fns.dlerror(state->engine) : NULL;
        (void)weft_registry_unregister(state->reg, fn, name);
        weft_error_set(w,
                       "weft_register_hostfunc: failed to create callback "
                       "bridge for '%s' (%s): %s",
                       name, signature,
                       detail != NULL && detail[0] ? detail
                                                   : "engine error");
        return WEFT_ERR_UNSUPPORTED;
    }
    rc = weft_registry_set_bridge(state->reg, fn, name, bridge, token);
    if (rc != WEFT_OK) {
        (void)fns.invalidate_bridge(state->engine, fn, signature);
        (void)weft_registry_unregister(state->reg, fn, name);
        weft_error_set(w,
                       "weft_register_hostfunc: failed to bind callback "
                       "bridge token for '%s': status %d",
                       name, rc);
        return rc;
    }
    return WEFT_OK;
}

static int alias_conflict_locked(callback_ctx_state *state, const void *fn,
                                 const char *name, const char *signature)
{
    const weft_reg_entry *dup = NULL;
    int rc = weft_registry_find_by_entry(state->reg, fn, signature, &dup);
    if (rc == WEFT_OK && dup != NULL &&
        (dup->name == NULL || strcmp(dup->name, name) != 0))
        return 1;
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Public API                                                                */
/* ------------------------------------------------------------------------- */

int weft_register_hostfunc(weft_ctx *w, const void *entry, const char *name,
                           const char *signature)
{
    callback_ctx_state *state;
    weft_reg_entry *ent = NULL;
    int rc;

    if (!ctx_is_live_or_error(w, "weft_register_hostfunc"))
        return WEFT_ERR_INVALID;
    if (entry == NULL || name == NULL || name[0] == '\0' ||
        signature == NULL || signature[0] == '\0') {
        weft_error_set(w, "weft_register_hostfunc: NULL entry or empty "
                          "name/signature");
        return WEFT_ERR_INVALID;
    }
    pthread_mutex_lock(&g_cb_lock);
    state = state_get_locked(w, 1);
    if (state == NULL) {
        pthread_mutex_unlock(&g_cb_lock);
        return WEFT_ERR_NOMEM;
    }
    if (alias_conflict_locked(state, entry, name, signature)) {
        weft_error_set(w,
                       "weft_register_hostfunc: host function %p (%s) is "
                       "already registered under a different name",
                       entry, signature);
        pthread_mutex_unlock(&g_cb_lock);
        return WEFT_ERR_CONFLICT;
    }
    rc = weft_registry_register_func(state->reg, entry, name, signature, &ent);
    if (rc != WEFT_OK) {
        pthread_mutex_unlock(&g_cb_lock);
        return rc;
    }
    rc = finish_func_registration_locked(w, state, ent, entry, name, signature);
    pthread_mutex_unlock(&g_cb_lock);
    return rc;
}

int weft_register_hostfunc_with_callback(weft_ctx *w, const void *entry,
                                         const char *name,
                                         const char *signature,
                                         const void *c_entry,
                                         const char *c_signature)
{
    callback_ctx_state *state;
    weft_reg_entry *ent = NULL;
    int rc;

    if (!ctx_is_live_or_error(w, "weft_register_hostfunc_with_callback"))
        return WEFT_ERR_INVALID;
    if (entry == NULL || name == NULL || name[0] == '\0' ||
        signature == NULL || signature[0] == '\0' || c_entry == NULL ||
        c_signature == NULL || c_signature[0] == '\0') {
        weft_error_set(w, "weft_register_hostfunc_with_callback: invalid "
                          "argument");
        return WEFT_ERR_INVALID;
    }
    pthread_mutex_lock(&g_cb_lock);
    state = state_get_locked(w, 1);
    if (state == NULL) {
        pthread_mutex_unlock(&g_cb_lock);
        return WEFT_ERR_NOMEM;
    }
    if (alias_conflict_locked(state, entry, name, signature)) {
        weft_error_set(w,
                       "weft_register_hostfunc_with_callback: host function "
                       "%p (%s) is already registered under another name",
                       entry, signature);
        pthread_mutex_unlock(&g_cb_lock);
        return WEFT_ERR_CONFLICT;
    }
    rc = weft_registry_register_func_with_callback(
        state->reg, entry, name, signature, c_entry, c_signature, &ent);
    if (rc != WEFT_OK) {
        pthread_mutex_unlock(&g_cb_lock);
        return rc;
    }
    rc = finish_func_registration_locked(w, state, ent, entry, name, signature);
    pthread_mutex_unlock(&g_cb_lock);
    return rc;
}

int weft_register_hostfunc_with_callback_arg(
    weft_ctx *w, const void *entry, const char *name, const char *signature,
    const void *c_entry, const char *c_signature, int callback_arg_index)
{
    callback_ctx_state *state;
    weft_reg_entry *ent = NULL;
    int rc;

    if (!ctx_is_live_or_error(w, "weft_register_hostfunc_with_callback_arg"))
        return WEFT_ERR_INVALID;
    if (entry == NULL || name == NULL || name[0] == '\0' ||
        signature == NULL || signature[0] == '\0' || c_entry == NULL ||
        c_signature == NULL || c_signature[0] == '\0' ||
        callback_arg_index < 0) {
        weft_error_set(w, "weft_register_hostfunc_with_callback_arg: invalid "
                          "argument");
        return WEFT_ERR_INVALID;
    }
    pthread_mutex_lock(&g_cb_lock);
    state = state_get_locked(w, 1);
    if (state == NULL) {
        pthread_mutex_unlock(&g_cb_lock);
        return WEFT_ERR_NOMEM;
    }
    if (alias_conflict_locked(state, entry, name, signature)) {
        weft_error_set(w,
                       "weft_register_hostfunc_with_callback_arg: host "
                       "function %p (%s) is already registered under another "
                       "name",
                       entry, signature);
        pthread_mutex_unlock(&g_cb_lock);
        return WEFT_ERR_CONFLICT;
    }
    rc = weft_registry_register_func_with_callback_arg(
        state->reg, entry, name, signature, c_entry, c_signature,
        callback_arg_index, &ent);
    if (rc != WEFT_OK) {
        pthread_mutex_unlock(&g_cb_lock);
        return rc;
    }
    rc = finish_func_registration_locked(w, state, ent, entry, name, signature);
    pthread_mutex_unlock(&g_cb_lock);
    return rc;
}

int weft_register_hostfunc_with_vaargs_policy(
    weft_ctx *w, const void *entry, const char *name, const char *signature,
    weft_vaargs_policy policy, char vaargs_type, int include_terminator)
{
    callback_ctx_state *state;
    weft_reg_entry *ent = NULL;
    int rc;

    if (!ctx_is_live_or_error(w, "weft_register_hostfunc_with_vaargs_policy"))
        return WEFT_ERR_INVALID;
    if (entry == NULL || name == NULL || name[0] == '\0' ||
        signature == NULL || signature[0] == '\0') {
        weft_error_set(w, "weft_register_hostfunc_with_vaargs_policy: invalid "
                          "argument");
        return WEFT_ERR_INVALID;
    }
    pthread_mutex_lock(&g_cb_lock);
    state = state_get_locked(w, 1);
    if (state == NULL) {
        pthread_mutex_unlock(&g_cb_lock);
        return WEFT_ERR_NOMEM;
    }
    if (alias_conflict_locked(state, entry, name, signature)) {
        weft_error_set(w,
                       "weft_register_hostfunc_with_vaargs_policy: host "
                       "function %p (%s) is already registered under another "
                       "name",
                       entry, signature);
        pthread_mutex_unlock(&g_cb_lock);
        return WEFT_ERR_CONFLICT;
    }
    rc = weft_registry_register_func_with_vaargs_policy(
        state->reg, entry, name, signature, policy, vaargs_type,
        include_terminator, &ent);
    if (rc != WEFT_OK) {
        pthread_mutex_unlock(&g_cb_lock);
        return rc;
    }
    rc = finish_func_registration_locked(w, state, ent, entry, name, signature);
    pthread_mutex_unlock(&g_cb_lock);
    return rc;
}

int weft_register_hostdata(weft_ctx *w, const void *addr, const char *name)
{
    callback_ctx_state *state;
    int rc;

    if (!ctx_is_live_or_error(w, "weft_register_hostdata"))
        return WEFT_ERR_INVALID;
    if (addr == NULL || name == NULL || name[0] == '\0') {
        weft_error_set(w, "weft_register_hostdata: NULL address or empty "
                          "name");
        return WEFT_ERR_INVALID;
    }
    pthread_mutex_lock(&g_cb_lock);
    state = state_get_locked(w, 1);
    if (state == NULL) {
        pthread_mutex_unlock(&g_cb_lock);
        return WEFT_ERR_NOMEM;
    }
    rc = ensure_hooks_locked(state);
    if (rc != WEFT_OK) {
        pthread_mutex_unlock(&g_cb_lock);
        return rc;
    }
    rc = weft_registry_register_hostdata(state->reg, addr, name, NULL);
    pthread_mutex_unlock(&g_cb_lock);
    return rc;
}

int weft_unregister_hostfunc(weft_ctx *w, const void *entry, const char *name)
{
    callback_ctx_state *state;
    const weft_reg_entry *ent = NULL;
    weft_reg_kind kind;
    const char *signature = NULL;
    int rc;

    if (!ctx_is_live_or_error(w, "weft_unregister_hostfunc"))
        return WEFT_ERR_INVALID;
    if (entry == NULL || name == NULL || name[0] == '\0') {
        weft_error_set(w, "weft_unregister_hostfunc: NULL entry or empty "
                          "name");
        return WEFT_ERR_INVALID;
    }
    pthread_mutex_lock(&g_cb_lock);
    state = state_get_locked(w, 0);
    if (state == NULL) {
        weft_error_set(w, "weft_unregister_hostfunc: symbol '%s' is not "
                          "registered",
                       name);
        pthread_mutex_unlock(&g_cb_lock);
        return WEFT_ERR_NOT_FOUND;
    }
    rc = weft_registry_find_by_name(state->reg, name, WEFT_REG_KIND_ANY, &ent);
    if (rc != WEFT_OK || ent == NULL || ent->entry != entry) {
        weft_error_set(w, "weft_unregister_hostfunc: entry/name '%s' not "
                          "found",
                       name);
        pthread_mutex_unlock(&g_cb_lock);
        return WEFT_ERR_NOT_FOUND;
    }
    kind = ent->kind;
    signature = ent->signature;
    rc = weft_registry_unregister(state->reg, entry, name);
    if (rc != WEFT_OK) {
        pthread_mutex_unlock(&g_cb_lock);
        return rc;
    }
    if (kind == WEFT_REG_KIND_FUNC && signature != NULL) {
        callback_engine_fns fns;
        engine_get_fns(&fns);
        if (!fns.invalidate_bridge || state->engine == NULL) {
            weft_error_set(w,
                           "weft_unregister_hostfunc: engine callback "
                           "invalidation hook unavailable");
            pthread_mutex_unlock(&g_cb_lock);
            return WEFT_ERR_NOT_INIT;
        }
        rc = fns.invalidate_bridge(state->engine, entry, signature);
        if (rc == WEFT_ERR_NOT_FOUND)
            rc = WEFT_OK;
        if (rc != WEFT_OK) {
            const char *detail =
                fns.dlerror ? fns.dlerror(state->engine) : NULL;
            weft_error_set(w,
                           "weft_unregister_hostfunc: failed to invalidate "
                           "callback bridge (%d%s%s)",
                           rc, detail ? ": " : "", detail ? detail : "");
            pthread_mutex_unlock(&g_cb_lock);
            return rc;
        }
    }
    pthread_mutex_unlock(&g_cb_lock);
    return WEFT_OK;
}

/* ------------------------------------------------------------------------- */
/* Per-context teardown hook (called from runtime_api during weft_unload)    */
/* ------------------------------------------------------------------------- */

typedef struct callback_bridge_invalidate_ctx {
    weft_engine *engine;
    cb_invalidate_fn invalidate;
} callback_bridge_invalidate_ctx;

static int callback_invalidate_entry_cb(const weft_reg_entry *entry,
                                        void *user)
{
    callback_bridge_invalidate_ctx *c =
        (callback_bridge_invalidate_ctx *)user;

    if (!entry || !c || !c->engine || !c->invalidate)
        return 0;
    if (entry->kind == WEFT_REG_KIND_FUNC && entry->entry != NULL &&
        entry->signature != NULL && weft_registry_entry_is_valid(entry)) {
        (void)c->invalidate(c->engine, entry->entry, entry->signature);
    }
    return 0;
}

void weft_callback_ctx_destroy(weft_ctx *w)
{
    callback_ctx_state **link;
    callback_ctx_state *st = NULL;
    callback_ctx_state *it;
    callback_ctx_state *replacement = NULL;
    callback_engine_fns fns;
    callback_bridge_invalidate_ctx inv;
    weft_engine *engine = NULL;
    int active_removed = 0;

    if (!w)
        return;
    pthread_mutex_lock(&g_cb_lock);
    link = &g_cb_states;
    while (*link) {
        if ((*link)->ctx == w) {
            st = *link;
            *link = st->next;
            st->next = NULL;
            break;
        }
        link = &(*link)->next;
    }
    if (!st) {
        pthread_mutex_unlock(&g_cb_lock);
        return;
    }

    engine = st->engine;
    memset(&fns, 0, sizeof(fns));
    if (engine)
        engine_get_fns(&fns);

    /* Tombstone every registered callback bridge before destroying the
     * registry so stale guest pointers cannot fall back to direct host calls
     * after this context is gone. */
    if (engine && st->reg && fns.invalidate_bridge) {
        inv.engine = engine;
        inv.invalidate = fns.invalidate_bridge;
        (void)weft_registry_foreach(st->reg, 0,
                                    callback_invalidate_entry_cb, &inv);
    }

    if (g_cb_active_state == st) {
        active_removed = 1;
        for (it = g_cb_states; it != NULL; it = it->next) {
            if (it->reg != NULL && it->engine == engine &&
                weft_ctx_is_live(it->ctx)) {
                replacement = it;
                break;
            }
        }
        g_cb_active_state = NULL;
    }

    if (st->reg) {
        weft_registry_destroy(st->reg);
        st->reg = NULL;
    }
    free(st);

    if (active_removed) {
        if (replacement != NULL) {
            if (ensure_hooks_locked(replacement) != WEFT_OK) {
                if (engine && fns.set_resolver)
                    (void)fns.set_resolver(engine, NULL, NULL);
                if (engine && fns.set_dispatcher)
                    (void)fns.set_dispatcher(engine, NULL, NULL);
                g_cb_active_state = NULL;
            }
        } else if (engine) {
            if (fns.set_resolver)
                (void)fns.set_resolver(engine, NULL, NULL);
            if (fns.set_dispatcher)
                (void)fns.set_dispatcher(engine, NULL, NULL);
            g_cb_active_state = NULL;
        }
    }
    pthread_mutex_unlock(&g_cb_lock);
}

void weft_callback_after_fork(void)
{
    pthread_mutex_init(&g_cb_lock, NULL);
    pthread_mutex_init(&g_engine_resolve_lock, NULL);
}
