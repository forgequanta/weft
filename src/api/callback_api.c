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

#include "api/engine_bridge.h"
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
#include "stub/weft_stub.h"

typedef weft_engine_fns callback_engine_fns;
typedef int (*cb_invalidate_fn)(weft_engine *, const void *, const char *);

static int engine_get_fns(callback_engine_fns *out)
{
    memset(out, 0, sizeof(*out));
    return weft_engine_bridge_resolve(out, NULL, 0);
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
    int installing;
    pthread_t installer;
    int initialized;
    _Atomic uint32_t refs;   /* global owner ref + in-flight hook/caller refs */
    _Atomic int closing;     /* 1 once detached/teardown started */
    uint64_t tag;            /* unique hook user token (never reused) */
} callback_ctx_state;

static pthread_mutex_t g_cb_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cb_cond = PTHREAD_COND_INITIALIZER;
static int g_cb_destroying = 0;
static uint64_t g_next_state_tag = 1;
static _Thread_local int g_state_get_status = WEFT_OK;

static void cb_lock(void)
{
    weft_runtime_lock_order_enter(WEFT_LOCK_LEVEL_MODULE);
    pthread_mutex_lock(&g_cb_lock);
}

static void cb_unlock(void)
{
    pthread_mutex_unlock(&g_cb_lock);
    weft_runtime_lock_order_leave();
}

static int callback_ctx_pin(weft_ctx *w, const char *op)
{
    uintptr_t addr = (uintptr_t)w;
    int rc;

    if (w == NULL) {
        weft_error_set(NULL, "%s: context is NULL", op);
        return WEFT_ERR_INVALID;
    }
    if (addr < 0x1000u || (addr & (sizeof(void *) - 1u)) != 0) {
        weft_error_set(NULL, "%s: invalid context pointer %p", op, (void *)w);
        return WEFT_ERR_INVALID;
    }
    rc = weft_runtime_ctx_pin(w);
    if (rc == WEFT_OK)
        return WEFT_OK;
    if (rc == WEFT_ERR_BUSY) {
        weft_error_set(w, "%s: context %p is closing/busy", op, (void *)w);
        return WEFT_ERR_BUSY;
    }
    weft_error_set(w, "%s: context %p is unloaded or invalid", op, (void *)w);
    return WEFT_ERR_INVALID;
}
static callback_ctx_state *g_cb_state = NULL;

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

static void state_release(callback_ctx_state *st)
{
    uint32_t prev;

    if (st == NULL)
        return;
    prev = atomic_fetch_sub_explicit(&st->refs, 1, memory_order_acq_rel);
    if (prev == 1) {
        free(st);
        return;
    }
    /* Wake a destroy waiter that is waiting for in-flight references. */
    cb_lock();
    pthread_cond_broadcast(&g_cb_cond);
    cb_unlock();
}

/* Caller holds g_cb_lock and a valid state reference. */
static callback_ctx_state *state_find_locked(weft_ctx *w, uint64_t generation)
{
    if (g_cb_state != NULL && g_cb_state->initialized &&
        g_cb_state->ctx == w && g_cb_state->generation == generation &&
        !atomic_load_explicit(&g_cb_state->closing, memory_order_acquire))
        return g_cb_state;
    return NULL;
}

/* Returns a state with one acquired reference; caller must state_release().
 * Sets g_state_get_status for the registering callers on failure. */
static callback_ctx_state *state_get_locked(weft_ctx *w, int create)
{
    uint64_t gen;
    callback_ctx_state *st;

    g_state_get_status = WEFT_OK;
    for (;;) {
        if (!ctx_is_live_or_error(w, "weft callback")) {
            g_state_get_status = WEFT_ERR_INVALID;
            return NULL;
        }
        if (g_cb_destroying || weft_runtime_ctx_is_closing(w)) {
            weft_error_set(w, "weft callback: context %p is closing/busy",
                           (void *)w);
            g_state_get_status = WEFT_ERR_BUSY;
            return NULL;
        }
        gen = w->generation;
        st = state_find_locked(w, gen);
        if (st != NULL) {
            if (st->engine != w->engine) {
                st->engine = w->engine;
                st->hooks_installed = 0;
            }
            atomic_fetch_add_explicit(&st->refs, 1, memory_order_relaxed);
            return st;
        }
        if (!create) {
            g_state_get_status = WEFT_ERR_NOT_FOUND;
            return NULL;
        }

        /* Abnormal generation-switch path (teardown was skipped): drain and
         * fully retire the old state/registry/hooks instead of leaking it. */
        if (g_cb_state != NULL) {
            callback_ctx_state *old = g_cb_state;
            callback_engine_fns fns;
            weft_engine *old_engine;
            weft_registry *old_reg;

            g_cb_state = NULL;
            atomic_store_explicit(&old->closing, 1, memory_order_release);
            old->initialized = 0;
            g_cb_destroying = 1;
            pthread_cond_broadcast(&g_cb_cond);
            while (atomic_load_explicit(&old->refs, memory_order_acquire) > 1)
                pthread_cond_wait(&g_cb_cond, &g_cb_lock);
            old_engine = old->engine;
            old_reg = old->reg;
            old->engine = NULL;
            old->reg = NULL;
            cb_unlock();
            memset(&fns, 0, sizeof(fns));
            if (old_engine)
                engine_get_fns(&fns);
            if (old_reg)
                weft_registry_destroy(old_reg);
            weft_stub_cif_cache_clear();
            if (old_engine) {
                if (fns.set_resolver)
                    (void)fns.set_resolver(old_engine, NULL, NULL);
                if (fns.set_dispatcher)
                    (void)fns.set_dispatcher(old_engine, NULL, NULL);
            }
            state_release(old);
            cb_lock();
            g_cb_destroying = 0;
            pthread_cond_broadcast(&g_cb_cond);
            continue;
        }
        st = (callback_ctx_state *)calloc(1, sizeof(*st));
        if (st == NULL) {
            weft_error_set(NULL, "weft callback: out of memory");
            g_state_get_status = WEFT_ERR_NOMEM;
            return NULL;
        }
        if (weft_registry_create(&st->reg) != WEFT_OK) {
            free(st);
            weft_error_set(NULL,
                           "weft callback: out of memory creating registry");
            g_state_get_status = WEFT_ERR_NOMEM;
            return NULL;
        }
        st->ctx = w;
        st->generation = gen;
        st->engine = w->engine;
        st->hooks_installed = 0;
        st->installing = 0;
        st->initialized = 1;
        st->tag = g_next_state_tag++;
        if (g_next_state_tag == 0)
            g_next_state_tag = 1;
        atomic_init(&st->closing, 0);
        /* One reference is the global owner (g_cb_state); one is returned to
         * the caller. */
        atomic_init(&st->refs, 2u);
        g_cb_state = st;
        return st;
    }
}

static int ensure_hooks(callback_ctx_state *state)
{
    callback_engine_fns fns;
    weft_engine *engine;
    weft_ctx *ctx;
    pthread_t self = pthread_self();
    int rc;

    if (state == NULL)
        return WEFT_ERR_INVALID;
    for (;;) {
        cb_lock();
        if (state->hooks_installed) {
            cb_unlock();
            return WEFT_OK;
        }
        if (state->installing) {
            if (pthread_equal(state->installer, self)) {
                cb_unlock();
                return WEFT_OK;
            }
            while (state->installing)
                pthread_cond_wait(&g_cb_cond, &g_cb_lock);
            cb_unlock();
            continue;
        }
        state->installing = 1;
        state->installer = self;
        engine = state->engine;
        ctx = state->ctx;
        cb_unlock();
        break;
    }

    rc = WEFT_OK;
    memset(&fns, 0, sizeof(fns));
    if (engine == NULL) {
        weft_error_set(ctx,
                       "weft callback: engine context is not initialized");
        rc = WEFT_ERR_NOT_INIT;
        goto finish;
    }
    if (engine_get_fns(&fns) != WEFT_OK ||
        !fns.make_bridge || !fns.set_dispatcher ||
        !fns.invalidate_bridge || !fns.set_resolver) {
        weft_error_set(ctx,
                       "weft callback: engine hook API unavailable "
                       "(libweft-engine.so not resolved)");
        rc = WEFT_ERR_NOT_INIT;
        goto finish;
    }

    /* Engine hooks are called with no internal callback locks held: hooks
     * may re-enter callback APIs or guest code. */
    weft_runtime_lock_order_require_none("engine set_symbol_resolver");
    rc = fns.set_resolver(engine,
                          (void *)(uintptr_t)&callback_resolver,
                          (void *)(uintptr_t)state->tag);
    if (rc != WEFT_OK) {
        const char *detail = fns.dlerror ? fns.dlerror(engine) : NULL;
        weft_error_set(ctx,
                       "weft callback: failed to install symbol resolver "
                       "(%d%s%s)",
                       rc, detail ? ": " : "", detail ? detail : "");
        goto finish;
    }
    weft_runtime_lock_order_require_none("engine set_callback_dispatcher");
    rc = fns.set_dispatcher(engine, &callback_dispatch,
                            (void *)(uintptr_t)state->tag);
    if (rc != WEFT_OK) {
        const char *detail = fns.dlerror ? fns.dlerror(engine) : NULL;
        (void)fns.set_resolver(engine, NULL, NULL);
        weft_error_set(ctx,
                       "weft callback: failed to install callback dispatcher "
                       "(%d%s%s)",
                       rc, detail ? ": " : "", detail ? detail : "");
        goto finish;
    }

finish:
    cb_lock();
    state->installing = 0;
    if (rc == WEFT_OK)
        state->hooks_installed = 1;
    pthread_cond_broadcast(&g_cb_cond);
    cb_unlock();
    return rc;
}

/* ------------------------------------------------------------------------- */
/* Engine resolver hook                                                      */
/* ------------------------------------------------------------------------- */

static int callback_resolver(void *user, const char *name,
                             const char *requester, weft_symbol_kind kind,
                             uintptr_t *out_addr, uintptr_t *out_end,
                             size_t *out_size, char *errbuf, size_t errlen)
{
    callback_ctx_state *state;
    const weft_reg_entry *ent = NULL;
    weft_ctx *w = NULL;
    weft_registry *reg = NULL;
    weft_reg_kind want;
    int rc;
    int ret = WEFT_ERR_NOT_FOUND;
    int pin_rc;

    (void)requester;
    if (errbuf != NULL && errlen > 0)
        errbuf[0] = '\0';
    if (out_addr != NULL)
        *out_addr = 0;
    if (out_end != NULL)
        *out_end = 0;
    if (out_size != NULL)
        *out_size = 0;
    if (user == NULL) {
        set_resolver_err(errbuf, errlen, "invalid registry resolver request");
        return WEFT_ERR_NOT_FOUND;
    }

    /* Pointer-compare the hook user against the live state before any deref:
     * stale resolver user pointers from a destroyed state fail safely here. */
    cb_lock();
    state = g_cb_state;
    if (state == NULL || user == NULL ||
        (uintptr_t)user != (uintptr_t)state->tag ||
        !state->initialized || state->ctx == NULL || state->reg == NULL ||
        atomic_load_explicit(&state->closing, memory_order_acquire)) {
        cb_unlock();
        set_resolver_err(errbuf, errlen,
                         "callback resolver: state is closing or destroyed");
        return WEFT_ERR_NOT_FOUND;
    }
    atomic_fetch_add_explicit(&state->refs, 1, memory_order_relaxed);
    w = state->ctx;
    reg = state->reg;
    cb_unlock();

    pin_rc = weft_runtime_ctx_pin_callback(w);
    if (pin_rc != WEFT_OK) {
        set_resolver_err(errbuf, errlen,
                         "callback resolver: context is closing or unloaded");
        goto out;
    }
    if (name == NULL || name[0] == '\0' || out_addr == NULL) {
        set_resolver_err(errbuf, errlen, "invalid registry resolver request");
        goto out_unpin;
    }

    if (kind == WEFT_SYMBOL_KIND_FUNC)
        want = WEFT_REG_KIND_FUNC;
    else if (kind == WEFT_SYMBOL_KIND_DATA)
        want = WEFT_REG_KIND_DATA;
    else
        want = WEFT_REG_KIND_ANY;

    rc = weft_registry_find_by_name_acquire(reg, name, want, &ent);
    if (rc == WEFT_ERR_CONFLICT) {
        const weft_reg_entry *any = NULL;
        if (weft_registry_find_by_name_acquire(reg, name, WEFT_REG_KIND_ANY,
                                               &any) == WEFT_OK &&
            any != NULL) {
            if (kind == WEFT_SYMBOL_KIND_FUNC &&
                any->kind == WEFT_REG_KIND_DATA) {
                set_resolver_err(errbuf, errlen,
                                 "hostdata '%s' is not callable as a function",
                                 name);
                weft_registry_entry_release(any);
                ret = WEFT_ERR_CONFLICT;
                goto out_unpin;
            }
            if (kind == WEFT_SYMBOL_KIND_DATA &&
                any->kind == WEFT_REG_KIND_FUNC) {
                set_resolver_err(errbuf, errlen,
                                 "hostfunc '%s' cannot be resolved as data",
                                 name);
                weft_registry_entry_release(any);
                ret = WEFT_ERR_CONFLICT;
                goto out_unpin;
            }
            weft_registry_entry_release(any);
        }
        set_resolver_err(errbuf, errlen,
                         "symbol '%s' kind conflicts with registration", name);
        ret = WEFT_ERR_CONFLICT;
        goto out_unpin;
    }
    if (rc != WEFT_OK || ent == NULL ||
        !weft_registry_entry_is_valid(ent)) {
        set_resolver_err(errbuf, errlen, "symbol '%s' is not registered",
                         name);
        ret = WEFT_ERR_NOT_FOUND;
        goto out_unpin;
    }

    if (ent->kind == WEFT_REG_KIND_FUNC) {
        void *bridge;
        uintptr_t addr;
        if (kind == WEFT_SYMBOL_KIND_DATA) {
            set_resolver_err(errbuf, errlen,
                             "hostfunc '%s' cannot be resolved as data", name);
            ret = WEFT_ERR_CONFLICT;
            goto out_unpin;
        }
        bridge = atomic_load_explicit(&ent->guest_bridge,
                                      memory_order_acquire);
        addr = bridge != NULL ? (uintptr_t)bridge
                              : (uintptr_t)ent->entry;
        if (addr == 0) {
            set_resolver_err(errbuf, errlen,
                             "hostfunc '%s' has no callable address", name);
            ret = WEFT_ERR_NOT_FOUND;
            goto out_unpin;
        }
        *out_addr = addr;
        if (out_end != NULL)
            *out_end = addr + sizeof(void *);
        if (out_size != NULL)
            *out_size = sizeof(void *);
        ret = WEFT_OK;
        goto out_unpin;
    }

    if (ent->kind == WEFT_REG_KIND_DATA) {
        uintptr_t addr = (uintptr_t)ent->entry;
        if (kind == WEFT_SYMBOL_KIND_FUNC) {
            set_resolver_err(errbuf, errlen,
                             "hostdata '%s' is not callable as a function",
                             name);
            ret = WEFT_ERR_CONFLICT;
            goto out_unpin;
        }
        if (addr == 0) {
            set_resolver_err(errbuf, errlen,
                             "hostdata '%s' has no address", name);
            ret = WEFT_ERR_NOT_FOUND;
            goto out_unpin;
        }
        *out_addr = addr;
        if (out_end != NULL)
            *out_end = addr + sizeof(void *);
        if (out_size != NULL)
            *out_size = sizeof(void *);
        ret = WEFT_OK;
        goto out_unpin;
    }

    set_resolver_err(errbuf, errlen, "symbol '%s' has unsupported kind %d",
                     name, (int)ent->kind);
    ret = WEFT_ERR_NOT_FOUND;

out_unpin:
    if (ent != NULL)
        weft_registry_entry_release(ent);
    weft_runtime_ctx_unpin(w);
out:
    state_release(state);
    return ret;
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
    callback_ctx_state *state;
    const weft_reg_entry *entry = NULL;
    weft_bridge_frame in_frame, out_frame;
    weft_ctx *w = NULL;
    weft_registry *reg = NULL;
    int rc;
    int ret = WEFT_ERR_INVALID;
    int pin_rc;
    int in_call = 0;

    if (errbuf != NULL && errlen > 0)
        errbuf[0] = '\0';
    if (out_flags != NULL)
        *out_flags = 0;
    if (user == NULL || in_regs == NULL || out_regs == NULL ||
        x87_ret == NULL || out_flags == NULL || signature == NULL) {
        set_resolver_err(errbuf, errlen,
                         "callback dispatcher: invalid argument");
        return WEFT_ERR_INVALID;
    }

    /* Pointer-compare against the live state before dereferencing user so a
     * stale dispatcher user pointer from a destroyed state fails cleanly. */
    cb_lock();
    state = g_cb_state;
    if (state == NULL || user == NULL ||
        (uintptr_t)user != (uintptr_t)state->tag ||
        !state->initialized || state->ctx == NULL || state->reg == NULL ||
        atomic_load_explicit(&state->closing, memory_order_acquire)) {
        cb_unlock();
        set_resolver_err(errbuf, errlen,
                         "callback dispatcher: state is closing or destroyed");
        return WEFT_ERR_INVALID;
    }
    atomic_fetch_add_explicit(&state->refs, 1, memory_order_relaxed);
    w = state->ctx;
    reg = state->reg;
    cb_unlock();

    pin_rc = weft_runtime_ctx_pin_callback(w);
    if (pin_rc != WEFT_OK) {
        set_resolver_err(errbuf, errlen,
                         "callback dispatcher: context is closing or unloaded");
        ret = pin_rc == WEFT_ERR_BUSY ? WEFT_ERR_BUSY : WEFT_ERR_INVALID;
        goto out_state;
    }

    rc = weft_registry_find_by_token_acquire(reg, token, &entry);
    if (rc != WEFT_OK || entry == NULL) {
        set_resolver_err(errbuf, errlen,
                         "callback dispatcher: unknown token %u",
                         (unsigned)token);
        ret = WEFT_ERR_NOT_FOUND;
        goto out_unpin;
    }
    if (!weft_registry_entry_is_valid(entry)) {
        set_resolver_err(errbuf, errlen,
                         "callback dispatcher: token %u is tombstoned",
                         (unsigned)token);
        ret = WEFT_ERR_NOT_FOUND;
        goto out_entry;
    }
    if (entry->kind != WEFT_REG_KIND_FUNC) {
        set_resolver_err(errbuf, errlen,
                         "callback dispatcher: token %u is not callable",
                         (unsigned)token);
        ret = WEFT_ERR_CONFLICT;
        goto out_entry;
    }
    if (entry->signature == NULL ||
        strcmp(entry->signature, signature) != 0) {
        set_resolver_err(errbuf, errlen,
                         "callback dispatcher: signature mismatch for token "
                         "%u",
                         (unsigned)token);
        ret = WEFT_ERR_CONFLICT;
        goto out_entry;
    }
    if (entry->entry != host_entry && entry->host_entry != host_entry) {
        set_resolver_err(errbuf, errlen,
                         "callback dispatcher: host entry mismatch for token "
                         "%u",
                         (unsigned)token);
        ret = WEFT_ERR_CONFLICT;
        goto out_entry;
    }

    memset(&in_frame, 0, sizeof(in_frame));
    in_frame.regs = *in_regs;
    memset(&out_frame, 0, sizeof(out_frame));
    rc = weft_runtime_call_enter_callback(w);
    if (rc != WEFT_OK) {
        set_resolver_err(errbuf, errlen, "callback dispatcher: %s",
                         weft_thread_nesting_error());
        ret = rc;
        goto out_entry;
    }
    in_call = 1;
    rc = weft_bridge_vaargs_call_entry(entry, &in_frame, &out_frame, errbuf,
                                       errlen);
    weft_runtime_call_leave(w);
    in_call = 0;
    if (rc != WEFT_OK) {
        ret = rc;
        goto out_entry;
    }

    *out_regs = out_frame.regs;
    memcpy(x87_ret, out_frame.x87_ret, 16);
    if (return_type_uses_x87(entry->parsed != NULL ? &entry->parsed->ret
                                                   : NULL))
        *out_flags |= WEFT_ENGINE_CALLBACK_X87_RETURN;
    ret = WEFT_OK;

out_entry:
    if (in_call)
        weft_runtime_call_leave(w);
    if (entry != NULL)
        weft_registry_entry_release(entry);
out_unpin:
    weft_runtime_ctx_unpin(w);
out_state:
    state_release(state);
    return ret;
}

/* ------------------------------------------------------------------------- */
/* Registration helper                                                       */
/* ------------------------------------------------------------------------- */

/* Roll back only an entry atomically created by this registration call and
 * still unbound. Returns 1 when this call actually tombstoned the entry. */
static int rollback_created_registration(callback_ctx_state *state,
                                         const void *fn, const char *name,
                                         int created)
{
    int rolled_back = 0;

    if (!created)
        return 0;
    cb_lock();
    if (state->reg != NULL) {
        rolled_back =
            weft_registry_unregister_if_unbound(state->reg, fn, name) ==
            WEFT_OK;
    }
    cb_unlock();
    return rolled_back;
}

static int callback_metadata_equal(const weft_reg_entry *a,
                                   const weft_reg_entry *b)
{
    if (a == NULL || b == NULL)
        return 0;
    if (a->callback_mode != b->callback_mode)
        return 0;
    if (a->callback_mode != WEFT_REG_CALLBACK_NONE) {
        if (a->c_entry != b->c_entry ||
            a->callback_arg_index != b->callback_arg_index)
            return 0;
        if ((a->c_signature == NULL) != (b->c_signature == NULL))
            return 0;
        if (a->c_signature != NULL &&
            strcmp(a->c_signature, b->c_signature) != 0)
            return 0;
    }
    if (a->vaargs_policy != b->vaargs_policy)
        return 0;
    if (a->vaargs_policy != WEFT_VAARGS_NONE) {
        if (a->vaargs_type != b->vaargs_type ||
            a->include_terminator != b->include_terminator)
            return 0;
    }
    return 1;
}

typedef struct bridge_token_scan {
    const void *entry;
    const char *signature;
    uint32_t want_token;              /* 0 = any active alias */
    const weft_reg_entry *preferred;  /* optional metadata match template */
    uint32_t token;
    int found_exact;
    int fallback_set;
} bridge_token_scan;

static int bridge_token_visit(const weft_reg_entry *ent, void *user)
{
    bridge_token_scan *scan = (bridge_token_scan *)user;
    uint32_t token;

    if (ent == NULL || scan == NULL || ent->kind != WEFT_REG_KIND_FUNC ||
        ent->entry != scan->entry || ent->signature == NULL ||
        strcmp(ent->signature, scan->signature) != 0)
        return 0;
    token = atomic_load_explicit(&ent->token, memory_order_acquire);
    if (token == 0)
        return 0;
    if (scan->want_token != 0) {
        if (token == scan->want_token) {
            scan->token = token;
            scan->found_exact = 1;
            return 1;
        }
        return 0;
    }
    if (!scan->fallback_set) {
        scan->token = token;
        scan->fallback_set = 1;
    }
    if (scan->preferred != NULL &&
        callback_metadata_equal(ent, scan->preferred)) {
        scan->token = token;
        scan->found_exact = 1;
        return 1;
    }
    return 0;
}

/* Caller must not hold g_cb_lock. Returns an active registry alias token for
 * the host entry/signature, preferring an alias whose callback/vaargs metadata
 * matches `preferred` (falling back to any active alias token). */
static uint32_t active_bridge_token(callback_ctx_state *state,
                                    const void *entry,
                                    const char *signature,
                                    const weft_reg_entry *preferred)
{
    bridge_token_scan scan;

    if (state == NULL || entry == NULL || signature == NULL)
        return 0;
    scan.entry = entry;
    scan.signature = signature;
    scan.want_token = 0;
    scan.preferred = preferred;
    scan.token = 0;
    scan.found_exact = 0;
    scan.fallback_set = 0;
    cb_lock();
    if (state->reg != NULL)
        (void)weft_registry_foreach(state->reg, 0, bridge_token_visit, &scan);
    cb_unlock();
    return scan.token;
}

/* Scans ALL active aliases for an exact token match (never just the first
 * matching alias). */
static int bridge_token_is_active(callback_ctx_state *state, const void *entry,
                                  const char *signature, uint32_t token)
{
    bridge_token_scan scan;

    if (state == NULL || entry == NULL || signature == NULL || token == 0)
        return 0;
    scan.entry = entry;
    scan.signature = signature;
    scan.want_token = token;
    scan.preferred = NULL;
    scan.token = 0;
    scan.found_exact = 0;
    scan.fallback_set = 0;
    cb_lock();
    if (state->reg != NULL)
        (void)weft_registry_foreach(state->reg, 0, bridge_token_visit, &scan);
    cb_unlock();
    return scan.found_exact;
}

/* Reconcile the engine bridge record with the registry's authoritative active
 * entry token. Runs engine hooks with no callback locks held; if a concurrent
 * register/unregister changed the active binding between the snapshot and the
 * hook call, retries against the new authoritative token (or invalidates when
 * no active alias remains). Returns WEFT_OK only after the engine token is
 * observed aligned with an active registry entry, or after invalidation with
 * no active entry present. */
static int sync_engine_bridge_to_registry(weft_ctx *w,
                                          callback_ctx_state *state,
                                          const void *fn,
                                          const char *signature,
                                          const weft_reg_entry *preferred,
                                          const callback_engine_fns *fns)
{
    for (;;) {
        uint32_t active =
            active_bridge_token(state, fn, signature, preferred);

        if (active != 0) {
            void *railed;
            if (!fns->make_bridge) {
                if (w != NULL)
                    weft_error_set(w, "weft_register_hostfunc: engine hook "
                                      "API unavailable");
                return WEFT_ERR_NOT_INIT;
            }
            weft_runtime_lock_order_require_none(
                "engine make_callback_bridge");
            railed = fns->make_bridge(state->engine, fn, signature, active);
            if (railed == NULL) {
                const char *detail =
                    fns->dlerror ? fns->dlerror(state->engine) : NULL;
                if (w != NULL)
                    weft_error_set(w,
                                   "weft_register_hostfunc: failed to retarget "
                                   "callback bridge token (%s): %s",
                                   signature,
                                   detail != NULL && detail[0]
                                       ? detail
                                       : "engine error");
                return WEFT_ERR_UNSUPPORTED;
            }
            if (bridge_token_is_active(state, fn, signature, active))
                return WEFT_OK;
            continue;
        }

        if (!fns->invalidate_bridge) {
            if (w != NULL)
                weft_error_set(w, "weft_register_hostfunc: engine hook API "
                                  "unavailable");
            return WEFT_ERR_NOT_INIT;
        }
        weft_runtime_lock_order_require_none("engine invalidate_bridge");
        {
            int rc = fns->invalidate_bridge(state->engine, fn, signature);
            if (rc == WEFT_ERR_NOT_FOUND)
                rc = WEFT_OK;
            if (rc != WEFT_OK) {
                const char *detail =
                    fns->dlerror ? fns->dlerror(state->engine) : NULL;
                if (w != NULL)
                    weft_error_set(w,
                                   "weft_register_hostfunc: failed to "
                                   "invalidate callback bridge (%d%s%s)",
                                   rc, detail ? ": " : "",
                                   detail ? detail : "");
                return rc;
            }
        }
        if (active_bridge_token(state, fn, signature, preferred) == 0)
            return WEFT_OK;
        /* A concurrent registration published an active alias after our
         * invalidation; loop to reactivate/retarget it. */
    }
}

static void release_reserved_token(callback_ctx_state *state, uint32_t token)
{
    if (state == NULL || token == 0)
        return;
    cb_lock();
    if (state->reg != NULL)
        weft_registry_release_token(state->reg, token);
    cb_unlock();
}

static int finish_func_registration(weft_ctx *w,
                                     callback_ctx_state *state,
                                     weft_reg_entry *entry,
                                     const void *fn, const char *name,
                                     const char *signature, int created)
{
    callback_engine_fns fns;
    void *existing_bridge;
    uint32_t existing_token;
    uint32_t token = 0;
    uint32_t authoritative = 0;
    void *bridge;
    int rc;
    int token_reserved = 0;

    existing_bridge =
        atomic_load_explicit(&entry->guest_bridge, memory_order_acquire);
    existing_token = atomic_load_explicit(&entry->token, memory_order_acquire);
    if (existing_bridge != NULL && existing_token != 0) {
        rc = ensure_hooks(state);
        if (rc != WEFT_OK) {
            (void)rollback_created_registration(state, fn, name, created);
            weft_error_set(w, "weft_register_hostfunc: %s",
                           "failed to install engine hooks");
        }
        return rc;
    }

    rc = ensure_hooks(state);
    if (rc != WEFT_OK) {
        (void)rollback_created_registration(state, fn, name, created);
        return rc;
    }

    engine_get_fns(&fns);
    if (!fns.make_bridge || !fns.invalidate_bridge) {
        (void)rollback_created_registration(state, fn, name, created);
        weft_error_set(w, "weft_register_hostfunc: engine hook API "
                          "unavailable");
        return WEFT_ERR_NOT_INIT;
    }

    /* Reserve the token in the registry before make_bridge so concurrent
     * registrations cannot publish out of monotonic allocation order and get
     * spuriously rejected. The reservation is consumed by set_bridge(), or
     * explicitly released on failure without ever reusing the token. */
    cb_lock();
    if (state->reg == NULL)
        rc = WEFT_ERR_INVALID;
    else
        rc = weft_registry_reserve_token(state->reg, &token);
    cb_unlock();
    if (rc != WEFT_OK) {
        (void)rollback_created_registration(state, fn, name, created);
        if (rc == WEFT_ERR_CONFLICT) {
            weft_error_set(w, "weft_register_hostfunc: callback token space "
                              "exhausted");
        } else {
            weft_error_set(w, "weft_register_hostfunc: failed to reserve "
                              "callback bridge token: status %d", rc);
        }
        return rc;
    }
    token_reserved = 1;

    /* Engine bridge creation runs with no internal locks held. Multiple
     * concurrent registrations may all enter here with distinct reserved
     * tokens; the registry write-once binding selects the authoritative
     * published token and every caller retargets the engine record back to it
     * below. */
    weft_runtime_lock_order_require_none("engine make_callback_bridge");
    bridge = fns.make_bridge(state->engine, fn, signature, token);
    if (bridge == NULL) {
        const char *detail = fns.dlerror ? fns.dlerror(state->engine) : NULL;
        if (token_reserved) {
            release_reserved_token(state, token);
            token_reserved = 0;
        }
        (void)rollback_created_registration(state, fn, name, created);
        (void)sync_engine_bridge_to_registry(w, state, fn, signature, entry,
                                             &fns);
        weft_error_set(w,
                       "weft_register_hostfunc: failed to create callback "
                       "bridge for '%s' (%s): %s",
                       name, signature,
                       detail != NULL && detail[0] ? detail
                                                   : "engine error");
        return WEFT_ERR_UNSUPPORTED;
    }

    cb_lock();
    if (state->reg == NULL) {
        rc = WEFT_ERR_INVALID;
    } else {
        void *published_bridge =
            atomic_load_explicit(&entry->guest_bridge, memory_order_acquire);
        uint32_t published_token =
            atomic_load_explicit(&entry->token, memory_order_acquire);
        if (published_bridge != NULL && published_token != 0) {
            if (published_bridge == bridge) {
                authoritative = published_token;
                rc = WEFT_OK;
            } else {
                rc = WEFT_ERR_CONFLICT;
            }
            if (token_reserved) {
                weft_registry_release_token(state->reg, token);
                token_reserved = 0;
            }
        } else {
            rc = weft_registry_set_bridge(state->reg, fn, name, bridge,
                                          token);
            if (rc == WEFT_OK) {
                authoritative = token;
                token_reserved = 0; /* consumed by set_bridge */
            } else if (rc == WEFT_ERR_CONFLICT) {
                const weft_reg_entry *cur = NULL;
                if (weft_registry_find_by_name(state->reg, name,
                                               WEFT_REG_KIND_FUNC,
                                               &cur) == WEFT_OK &&
                    cur != NULL) {
                    void *cur_bridge = atomic_load_explicit(
                        &cur->guest_bridge, memory_order_acquire);
                    uint32_t cur_token = atomic_load_explicit(
                        &cur->token, memory_order_acquire);
                    if (cur_bridge == bridge && cur_token != 0) {
                        /* Another concurrent registration already published
                         * the same engine bridge; the registry token is the
                         * sole authoritative token. */
                        authoritative = cur_token;
                        rc = WEFT_OK;
                    }
                    weft_registry_entry_release(cur);
                }
                if (token_reserved) {
                    weft_registry_release_token(state->reg, token);
                    token_reserved = 0;
                }
            } else if (token_reserved) {
                weft_registry_release_token(state->reg, token);
                token_reserved = 0;
            }
        }
    }
    cb_unlock();
    if (token_reserved) {
        release_reserved_token(state, token);
        token_reserved = 0;
    }

    if (rc == WEFT_OK && authoritative == 0)
        rc = WEFT_ERR_INVALID;
    if (rc == WEFT_OK) {
        /* No callback locks held: force the engine record's token back to the
         * registry-authoritative published token. This fixes the split where
         * our initial make_bridge call retargeted the engine record to our
         * (losing) token while another thread won set_bridge. */
        for (;;) {
            void *confirmed;
            weft_runtime_lock_order_require_none(
                "engine make_callback_bridge");
            confirmed = fns.make_bridge(state->engine, fn, signature,
                                        authoritative);
            if (confirmed == NULL || confirmed != bridge) {
                const char *detail =
                    fns.dlerror ? fns.dlerror(state->engine) : NULL;
                rc = confirmed == NULL ? WEFT_ERR_UNSUPPORTED
                                       : WEFT_ERR_CONFLICT;
                (void)rollback_created_registration(state, fn, name, created);
                (void)sync_engine_bridge_to_registry(w, state, fn, signature,
                                                     entry, &fns);
                weft_error_set(w,
                               "weft_register_hostfunc: failed to confirm "
                               "callback bridge token for '%s': %s",
                               name, detail != NULL && detail[0]
                                         ? detail
                                         : "engine error");
                return rc;
            }
            if (bridge_token_is_active(state, fn, signature, authoritative))
                break;
            /* The authoritative alias/entry was unregistered concurrently;
             * retarget to a surviving active alias or invalidate. */
            {
                uint32_t next =
                    active_bridge_token(state, fn, signature, entry);
                if (next == 0) {
                    (void)sync_engine_bridge_to_registry(w, state, fn,
                                                         signature, entry,
                                                         &fns);
                    break;
                }
                authoritative = next;
            }
        }
        return WEFT_OK;
    }

    {
        int rolled_back =
            rollback_created_registration(state, fn, name, created);
        (void)rolled_back;
        (void)sync_engine_bridge_to_registry(w, state, fn, signature, entry,
                                             &fns);
        weft_error_set(w,
                       "weft_register_hostfunc: failed to bind callback "
                       "bridge token for '%s': status %d",
                       name, rc);
        return rc;
    }
}

/* ------------------------------------------------------------------------- */
/* Public API implementations (called with the context actively pinned)      */
/* ------------------------------------------------------------------------- */

static int register_hostfunc_impl(weft_ctx *w, const void *entry,
                                  const char *name, const char *signature)
{
    callback_ctx_state *state;
    weft_reg_entry *ent = NULL;
    int rc;
    int created = 0;

    if (!ctx_is_live_or_error(w, "weft_register_hostfunc"))
        return WEFT_ERR_INVALID;
    if (entry == NULL || name == NULL || name[0] == '\0' ||
        signature == NULL || signature[0] == '\0') {
        weft_error_set(w, "weft_register_hostfunc: NULL entry or empty "
                          "name/signature");
        return WEFT_ERR_INVALID;
    }
    cb_lock();
    state = state_get_locked(w, 1);
    if (state == NULL) {
        cb_unlock();
        return g_state_get_status;
    }
    rc = weft_registry_register_func_ex(state->reg, entry, name, signature,
                                        &ent, &created);
    if (rc == WEFT_OK && ent != NULL)
        weft_registry_entry_acquire(ent);
    cb_unlock();
    if (rc != WEFT_OK) {
        state_release(state);
        return rc;
    }
    rc = finish_func_registration(w, state, ent, entry, name, signature,
                                  created);
    weft_registry_entry_release(ent);
    state_release(state);
    return rc;
}

static int register_hostfunc_with_callback_impl(
    weft_ctx *w, const void *entry, const char *name, const char *signature,
    const void *c_entry, const char *c_signature)
{
    callback_ctx_state *state;
    weft_reg_entry *ent = NULL;
    int rc;
    int created = 0;

    if (!ctx_is_live_or_error(w, "weft_register_hostfunc_with_callback"))
        return WEFT_ERR_INVALID;
    if (entry == NULL || name == NULL || name[0] == '\0' ||
        signature == NULL || signature[0] == '\0' || c_entry == NULL ||
        c_signature == NULL || c_signature[0] == '\0') {
        weft_error_set(w, "weft_register_hostfunc_with_callback: invalid "
                          "argument");
        return WEFT_ERR_INVALID;
    }
    cb_lock();
    state = state_get_locked(w, 1);
    if (state == NULL) {
        cb_unlock();
        return g_state_get_status;
    }
    rc = weft_registry_register_func_with_callback_ex(
        state->reg, entry, name, signature, c_entry, c_signature, &ent,
        &created);
    if (rc == WEFT_OK && ent != NULL)
        weft_registry_entry_acquire(ent);
    cb_unlock();
    if (rc != WEFT_OK) {
        state_release(state);
        return rc;
    }
    rc = finish_func_registration(w, state, ent, entry, name, signature,
                                  created);
    weft_registry_entry_release(ent);
    state_release(state);
    return rc;
}

static int register_hostfunc_with_callback_arg_impl(
    weft_ctx *w, const void *entry, const char *name, const char *signature,
    const void *c_entry, const char *c_signature, int callback_arg_index)
{
    callback_ctx_state *state;
    weft_reg_entry *ent = NULL;
    int rc;
    int created = 0;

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
    cb_lock();
    state = state_get_locked(w, 1);
    if (state == NULL) {
        cb_unlock();
        return g_state_get_status;
    }
    rc = weft_registry_register_func_with_callback_arg_ex(
        state->reg, entry, name, signature, c_entry, c_signature,
        callback_arg_index, &ent, &created);
    if (rc == WEFT_OK && ent != NULL)
        weft_registry_entry_acquire(ent);
    cb_unlock();
    if (rc != WEFT_OK) {
        state_release(state);
        return rc;
    }
    rc = finish_func_registration(w, state, ent, entry, name, signature,
                                  created);
    weft_registry_entry_release(ent);
    state_release(state);
    return rc;
}

static int register_hostfunc_with_vaargs_policy_impl(
    weft_ctx *w, const void *entry, const char *name, const char *signature,
    weft_vaargs_policy policy, char vaargs_type, int include_terminator)
{
    callback_ctx_state *state;
    weft_reg_entry *ent = NULL;
    int rc;
    int created = 0;

    if (!ctx_is_live_or_error(w, "weft_register_hostfunc_with_vaargs_policy"))
        return WEFT_ERR_INVALID;
    if (entry == NULL || name == NULL || name[0] == '\0' ||
        signature == NULL || signature[0] == '\0') {
        weft_error_set(w, "weft_register_hostfunc_with_vaargs_policy: invalid "
                          "argument");
        return WEFT_ERR_INVALID;
    }
    cb_lock();
    state = state_get_locked(w, 1);
    if (state == NULL) {
        cb_unlock();
        return g_state_get_status;
    }
    rc = weft_registry_register_func_with_vaargs_policy_ex(
        state->reg, entry, name, signature, policy, vaargs_type,
        include_terminator, &ent, &created);
    if (rc == WEFT_OK && ent != NULL)
        weft_registry_entry_acquire(ent);
    cb_unlock();
    if (rc != WEFT_OK) {
        state_release(state);
        return rc;
    }
    rc = finish_func_registration(w, state, ent, entry, name, signature,
                                  created);
    weft_registry_entry_release(ent);
    state_release(state);
    return rc;
}

static int register_hostdata_impl(weft_ctx *w, const void *addr,
                                  const char *name)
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
    cb_lock();
    state = state_get_locked(w, 1);
    cb_unlock();
    if (state == NULL)
        return g_state_get_status;
    rc = ensure_hooks(state);
    if (rc != WEFT_OK) {
        state_release(state);
        return rc;
    }
    cb_lock();
    rc = state->reg != NULL
             ? weft_registry_register_hostdata(state->reg, addr, name, NULL)
             : WEFT_ERR_INVALID;
    cb_unlock();
    state_release(state);
    return rc;
}

static int unregister_hostfunc_impl(weft_ctx *w, const void *entry,
                                    const char *name)
{
    callback_ctx_state *state;
    const weft_reg_entry *ent = NULL;
    weft_reg_kind kind;
    const char *signature = NULL;
    weft_engine *engine = NULL;
    int rc;

    if (!ctx_is_live_or_error(w, "weft_unregister_hostfunc"))
        return WEFT_ERR_INVALID;
    if (entry == NULL || name == NULL || name[0] == '\0') {
        weft_error_set(w, "weft_unregister_hostfunc: NULL entry or empty "
                          "name");
        return WEFT_ERR_INVALID;
    }
    cb_lock();
    state = state_get_locked(w, 0);
    if (state == NULL) {
        int st_rc = g_state_get_status;
        cb_unlock();
        if (st_rc == WEFT_ERR_BUSY)
            return WEFT_ERR_BUSY;
        weft_error_set(w, "weft_unregister_hostfunc: symbol '%s' is not "
                          "registered",
                       name);
        return WEFT_ERR_NOT_FOUND;
    }
    rc = weft_registry_find_by_name_acquire(state->reg, name,
                                            WEFT_REG_KIND_ANY, &ent);
    if (rc != WEFT_OK || ent == NULL || ent->entry != entry) {
        weft_error_set(w, "weft_unregister_hostfunc: entry/name '%s' not "
                          "found",
                       name);
        if (ent != NULL)
            weft_registry_entry_release(ent);
        cb_unlock();
        state_release(state);
        return WEFT_ERR_NOT_FOUND;
    }
    kind = ent->kind;
    signature = ent->signature;
    rc = weft_registry_unregister(state->reg, entry, name);
    if (rc != WEFT_OK) {
        weft_registry_entry_release(ent);
        cb_unlock();
        state_release(state);
        return rc;
    }
    engine = state->engine;
    cb_unlock();
    if (kind == WEFT_REG_KIND_FUNC && signature != NULL) {
        callback_engine_fns fns;
        engine_get_fns(&fns);
        weft_stub_cif_cache_clear();
        if (!fns.invalidate_bridge || engine == NULL) {
            weft_error_set(w,
                           "weft_unregister_hostfunc: engine callback "
                           "invalidation hook unavailable");
            weft_registry_entry_release(ent);
            state_release(state);
            return WEFT_ERR_NOT_INIT;
        }
        /* Another alias of the same host entry/signature may remain active:
         * retarget the shared engine bridge token to a live entry (and retry
         * if concurrent register/unregister changed the binding), otherwise
         * invalidate. Engine hooks run without callback locks held. */
        rc = sync_engine_bridge_to_registry(NULL, state, entry, signature,
                                            ent, &fns);
        if (rc != WEFT_OK) {
            const char *detail = fns.dlerror ? fns.dlerror(engine) : NULL;
            weft_error_set(w,
                           "weft_unregister_hostfunc: failed to reconcile "
                           "callback bridge (%d%s%s)",
                           rc, detail ? ": " : "", detail ? detail : "");
            weft_registry_entry_release(ent);
            state_release(state);
            return rc;
        }
    }
    weft_registry_entry_release(ent);
    state_release(state);
    return WEFT_OK;
}

#define CB_PUBLIC_PIN(w, op, failval)                                        \
    do {                                                                     \
        int pin_rc_ = callback_ctx_pin((w), (op));                           \
        if (pin_rc_ != WEFT_OK)                                              \
            return pin_rc_ == WEFT_ERR_BUSY ? WEFT_ERR_BUSY : (failval);     \
    } while (0)

int weft_register_hostfunc(weft_ctx *w, const void *entry, const char *name,
                           const char *signature)
{
    int rc;
    CB_PUBLIC_PIN(w, "weft_register_hostfunc", WEFT_ERR_INVALID);
    rc = register_hostfunc_impl(w, entry, name, signature);
    weft_runtime_ctx_unpin(w);
    return rc;
}

int weft_register_hostfunc_with_callback(weft_ctx *w, const void *entry,
                                         const char *name,
                                         const char *signature,
                                         const void *c_entry,
                                         const char *c_signature)
{
    int rc;
    CB_PUBLIC_PIN(w, "weft_register_hostfunc_with_callback",
                  WEFT_ERR_INVALID);
    rc = register_hostfunc_with_callback_impl(w, entry, name, signature,
                                              c_entry, c_signature);
    weft_runtime_ctx_unpin(w);
    return rc;
}

int weft_register_hostfunc_with_callback_arg(
    weft_ctx *w, const void *entry, const char *name, const char *signature,
    const void *c_entry, const char *c_signature, int callback_arg_index)
{
    int rc;
    CB_PUBLIC_PIN(w, "weft_register_hostfunc_with_callback_arg",
                  WEFT_ERR_INVALID);
    rc = register_hostfunc_with_callback_arg_impl(
        w, entry, name, signature, c_entry, c_signature, callback_arg_index);
    weft_runtime_ctx_unpin(w);
    return rc;
}

int weft_register_hostfunc_with_vaargs_policy(
    weft_ctx *w, const void *entry, const char *name, const char *signature,
    weft_vaargs_policy policy, char vaargs_type, int include_terminator)
{
    int rc;
    CB_PUBLIC_PIN(w, "weft_register_hostfunc_with_vaargs_policy",
                  WEFT_ERR_INVALID);
    rc = register_hostfunc_with_vaargs_policy_impl(
        w, entry, name, signature, policy, vaargs_type, include_terminator);
    weft_runtime_ctx_unpin(w);
    return rc;
}

int weft_register_hostdata(weft_ctx *w, const void *addr, const char *name)
{
    int rc;
    CB_PUBLIC_PIN(w, "weft_register_hostdata", WEFT_ERR_INVALID);
    rc = register_hostdata_impl(w, addr, name);
    weft_runtime_ctx_unpin(w);
    return rc;
}

int weft_unregister_hostfunc(weft_ctx *w, const void *entry, const char *name)
{
    int rc;
    CB_PUBLIC_PIN(w, "weft_unregister_hostfunc", WEFT_ERR_INVALID);
    rc = unregister_hostfunc_impl(w, entry, name);
    weft_runtime_ctx_unpin(w);
    return rc;
}

#undef CB_PUBLIC_PIN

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
    callback_ctx_state *st;
    callback_engine_fns fns;
    callback_bridge_invalidate_ctx inv;
    weft_engine *engine = NULL;
    weft_registry *reg = NULL;
    int waited = 0;

    if (!w)
        return;
    cb_lock();
    while (g_cb_destroying) {
        waited = 1;
        pthread_cond_wait(&g_cb_cond, &g_cb_lock);
    }
    if (waited) {
        /* Duplicate concurrent destroy: the first caller already owns the
         * teardown and may have cleared hooks/state; do not destroy any new
         * state that could be created after that teardown completed. */
        cb_unlock();
        return;
    }
    st = g_cb_state;
    if (st == NULL || !st->initialized || st->ctx != w) {
        cb_unlock();
        return;
    }
    /* Detach and block new resolver/dispatcher/state creation under the lock,
     * wait for already-acquired in-flight references, and keep destroying set
     * across the unlocked hook/registry cleanup so concurrent creates/destroys
     * cannot race with hook invalidation. Stale hook user tags never match the
     * next state tag (monotonic generation token), preventing reload ABA. */
    g_cb_state = NULL;
    g_cb_destroying = 1;
    atomic_store_explicit(&st->closing, 1, memory_order_release);
    st->initialized = 0;
    pthread_cond_broadcast(&g_cb_cond);
    while (atomic_load_explicit(&st->refs, memory_order_acquire) > 1)
        pthread_cond_wait(&g_cb_cond, &g_cb_lock);
    engine = st->engine;
    reg = st->reg;
    st->reg = NULL;
    st->engine = NULL;
    cb_unlock();

    memset(&fns, 0, sizeof(fns));
    if (engine)
        engine_get_fns(&fns);

    weft_runtime_lock_order_require_none("callback teardown hooks");
    /* Tombstone every registered callback bridge before destroying the
     * registry so stale guest pointers cannot fall back to direct host calls
     * after this context is gone. */
    if (engine && reg && fns.invalidate_bridge) {
        inv.engine = engine;
        inv.invalidate = fns.invalidate_bridge;
        (void)weft_registry_foreach(reg, 0,
                                    callback_invalidate_entry_cb, &inv);
    }

    if (reg)
        weft_registry_destroy(reg);
    weft_stub_cif_cache_clear();

    if (engine) {
        if (fns.set_resolver)
            (void)fns.set_resolver(engine, NULL, NULL);
        if (fns.set_dispatcher)
            (void)fns.set_dispatcher(engine, NULL, NULL);
    }
    cb_lock();
    g_cb_destroying = 0;
    pthread_cond_broadcast(&g_cb_cond);
    cb_unlock();
    /* Release the global owner reference; state memory is freed here since
     * all in-flight references were drained above. */
    state_release(st);
}

void weft_callback_after_fork(void)
{
    pthread_mutex_init(&g_cb_lock, NULL);
    pthread_cond_init(&g_cb_cond, NULL);
    weft_stub_cif_cache_after_fork();
}
