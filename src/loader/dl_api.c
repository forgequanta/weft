#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "loader/dl_api.h"

#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define WEFT_DLAPI_TLS_SLOTS 32

/* ------------------------------------------------------------------------- */
/* Global context registry (mutex protected)                                 */
/* ------------------------------------------------------------------------- */

typedef struct weft_dlapi_ctx_node {
    const weft_ctx *ctx;
    weft_dlapi_ops ops;
    int has_ops;
    void **handles;
    size_t handle_count;
    size_t handle_cap;
    struct weft_dlapi_ctx_node *next;
    unsigned active_ops; /* copied ops hooks currently executing */
    int clearing_ops;    /* quiesce gate for set/clear/error_destroy */
} weft_dlapi_ctx_node;

static pthread_mutex_t g_registry_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_registry_cond = PTHREAD_COND_INITIALIZER;
static weft_dlapi_ctx_node *g_registry;

/* Reserved default context (NULL) for handles/ops routing. */
static weft_dlapi_ctx_node g_default_node;

static weft_dlapi_ctx_node *registry_find_locked(const weft_ctx *ctx)
{
    weft_dlapi_ctx_node *node;

    if (ctx == NULL)
        return &g_default_node;
    for (node = g_registry; node; node = node->next) {
        if (node->ctx == ctx)
            return node;
    }
    return NULL;
}

static weft_dlapi_ctx_node *registry_find_or_create_locked(const weft_ctx *ctx,
                                                           int *status)
{
    weft_dlapi_ctx_node *node = registry_find_locked(ctx);

    if (node)
        return node;
    node = (weft_dlapi_ctx_node *)calloc(1, sizeof(*node));
    if (!node) {
        if (status)
            *status = WEFT_ERR_NOMEM;
        return NULL;
    }
    node->ctx = ctx;
    node->next = g_registry;
    g_registry = node;
    if (status)
        *status = WEFT_OK;
    return node;
}

/* Caller holds g_registry_lock: block new hook starts and wait until every
 * already-copied ops hook returns before clearing/freeing ops state. */
static void node_quiesce_locked(weft_dlapi_ctx_node *node)
{
    if (node == NULL)
        return;
    node->clearing_ops = 1;
    while (node->active_ops > 0)
        pthread_cond_wait(&g_registry_cond, &g_registry_lock);
    node->clearing_ops = 0;
}

static void node_clear_payload(weft_dlapi_ctx_node *node)
{
    free(node->handles);
    node->handles = NULL;
    node->handle_count = 0;
    node->handle_cap = 0;
    memset(&node->ops, 0, sizeof(node->ops));
    node->has_ops = 0;
}

/* ------------------------------------------------------------------------- */
/* Thread-local error slots                                                  */
/* ------------------------------------------------------------------------- */

typedef struct weft_dlapi_error_slot {
    uintptr_t key;
    uint64_t last_used;
    int used;
    int has_error;
    char msg[WEFT_DLAPI_ERROR_MAX];
} weft_dlapi_error_slot;

static _Thread_local weft_dlapi_error_slot
    g_tls_slots[WEFT_DLAPI_TLS_SLOTS];
static _Thread_local uint64_t g_tls_clock;

/* Fixed-capacity thread-local error slots keyed directly by the opaque ctx
 * pointer value (0 is reserved for the global/NULL context). No global dl_api
 * node or heap allocation is ever created just to store an error message,
 * including for forged or already-unloaded handles. Because keys are pointer
 * values without a generation token (keeping the signal fast path lock-free),
 * a persistent-handle reload clears the current thread's ctx slot in
 * context.c; another thread's stale slot for the same pointer key is a known
 * documented boundary that is overwritten on its next use of that key. */
static weft_dlapi_error_slot *slot_find_key(uintptr_t key, int create)
{
    size_t i;
    weft_dlapi_error_slot *empty = NULL;
    weft_dlapi_error_slot *oldest = NULL;

    for (i = 0; i < WEFT_DLAPI_TLS_SLOTS; i++) {
        weft_dlapi_error_slot *slot = &g_tls_slots[i];
        if (slot->used && slot->key == key) {
            slot->last_used = ++g_tls_clock;
            return slot;
        }
        if (!slot->used && empty == NULL)
            empty = slot;
        if (oldest == NULL || slot->last_used < oldest->last_used)
            oldest = slot;
    }
    if (!create)
        return NULL;

    {
        weft_dlapi_error_slot *slot = empty ? empty : oldest;
        memset(slot, 0, sizeof(*slot));
        slot->used = 1;
        slot->key = key;
        slot->last_used = ++g_tls_clock;
        return slot;
    }
}

static void slot_clear_key(uintptr_t key)
{
    size_t i;

    for (i = 0; i < WEFT_DLAPI_TLS_SLOTS; i++) {
        weft_dlapi_error_slot *slot = &g_tls_slots[i];
        if (slot->used && slot->key == key)
            memset(slot, 0, sizeof(*slot));
    }
}

static void buf_printf(char *buf, size_t len, const char *fmt, ...)
{
    va_list ap;

    if (!buf || len == 0)
        return;
    va_start(ap, fmt);
    vsnprintf(buf, len, fmt, ap);
    va_end(ap);
    buf[len - 1] = '\0';
}

/* ------------------------------------------------------------------------- */
/* Error API                                                                 */
/* ------------------------------------------------------------------------- */

int weft_dlapi_error_init(const weft_ctx *ctx)
{
    /* Error storage is fixed thread-local state keyed by pointer value; no
     * per-context global node needs to be created here. */
    (void)ctx;
    return WEFT_OK;
}

void weft_dlapi_error_destroy(const weft_ctx *ctx)
{
    weft_dlapi_ctx_node *node;
    weft_dlapi_ctx_node *prev = NULL;

    /* Clear the current thread's error slot for this key. Other threads'
     * slots for the same pointer are harmlessly overwritten on reuse. */
    slot_clear_key((uintptr_t)ctx);

    /* Handles/ops still live in the route registry; remove any node there.
     * Quiesce in-flight copied ops hooks before freeing ops.user/handles so
     * callers may release ops.user once error_destroy returns. */
    pthread_mutex_lock(&g_registry_lock);
    if (ctx == NULL) {
        node_quiesce_locked(&g_default_node);
        node_clear_payload(&g_default_node);
    } else {
        for (node = g_registry; node; prev = node, node = node->next) {
            if (node->ctx == ctx)
                break;
        }
        if (node) {
            node_quiesce_locked(node);
            if (prev)
                prev->next = node->next;
            else
                g_registry = node->next;
            node_clear_payload(node);
            free(node);
        }
    }
    pthread_mutex_unlock(&g_registry_lock);
}

int weft_dlapi_error_set_v(const weft_ctx *ctx, const char *fmt, va_list ap)
{
    weft_dlapi_error_slot *slot;

    if (!fmt)
        return WEFT_ERR_INVALID;
    slot = slot_find_key((uintptr_t)ctx, 1);
    if (slot == NULL)
        return WEFT_ERR_NOMEM;
    vsnprintf(slot->msg, sizeof(slot->msg), fmt, ap);
    slot->msg[sizeof(slot->msg) - 1] = '\0';
    slot->has_error = 1;
    return WEFT_OK;
}

int weft_dlapi_error_set(const weft_ctx *ctx, const char *fmt, ...)
{
    va_list ap;
    int status;

    if (!fmt)
        return WEFT_ERR_INVALID;
    va_start(ap, fmt);
    status = weft_dlapi_error_set_v(ctx, fmt, ap);
    va_end(ap);
    return status;
}

int weft_dlapi_error_set_text(const weft_ctx *ctx, const char *text)
{
    weft_dlapi_error_slot *slot;
    size_t i = 0;
    const size_t cap = sizeof(slot->msg);

    if (!text)
        return WEFT_ERR_INVALID;
    slot = slot_find_key((uintptr_t)ctx, 1);
    if (slot == NULL)
        return WEFT_ERR_NOMEM;
    /* Bounded direct copy: pure TLS memory, no vsnprintf/locks/allocation.
     * This entry is suitable for fixed diagnostics on signal-safe paths. */
    while (i + 1u < cap && text[i] != '\0') {
        slot->msg[i] = text[i];
        i++;
    }
    slot->msg[i] = '\0';
    slot->has_error = 1;
    return WEFT_OK;
}

void weft_dlapi_error_clear(const weft_ctx *ctx)
{
    weft_dlapi_error_slot *slot =
        slot_find_key((uintptr_t)ctx, 0);
    if (slot) {
        slot->has_error = 0;
        slot->msg[0] = '\0';
    }
}

const char *weft_dlapi_error_get(const weft_ctx *ctx)
{
    weft_dlapi_error_slot *slot =
        slot_find_key((uintptr_t)ctx, 0);
    if (!slot || !slot->has_error)
        return NULL;
    slot->has_error = 0;
    return slot->msg;
}

const char *weft_dlapi_dlerror(const weft_ctx *ctx)
{
    return weft_dlapi_error_get(ctx);
}

const char *weft_dlapi_error_peek(const weft_ctx *ctx)
{
    weft_dlapi_error_slot *slot =
        slot_find_key((uintptr_t)ctx, 0);
    if (!slot || !slot->has_error)
        return NULL;
    return slot->msg;
}

int weft_dlapi_error_is_set(const weft_ctx *ctx)
{
    return weft_dlapi_error_peek(ctx) != NULL ? 1 : 0;
}

int weft_dlapi_set_dlopen_error(const weft_ctx *ctx, const char *path,
                                const char *detail)
{
    const char *p = (path && path[0]) ? path : "<null>";
    const char *d = (detail && detail[0]) ? detail : "unknown error";

    return weft_dlapi_error_set(ctx,
                                "weft_dlopen: failed to load library '%s': %s",
                                p, d);
}

int weft_dlapi_set_dlsym_error(const weft_ctx *ctx, void *handle,
                               const char *symbol)
{
    return weft_dlapi_error_set(
        ctx, "weft_dlsym: symbol '%s' not found in handle %p",
        (symbol && symbol[0]) ? symbol : "<null>", handle);
}

int weft_dlapi_set_dlinfo_error(const weft_ctx *ctx, void *handle, int request,
                                const char *detail)
{
    return weft_dlapi_error_set(ctx,
                                "weft_dlinfo: handle %p request %d failed: %s",
                                handle, request,
                                (detail && detail[0]) ? detail
                                                      : "unknown error");
}

/* ------------------------------------------------------------------------- */
/* Handle validation, ops and forwarding                                     */
/* ------------------------------------------------------------------------- */

int weft_dlapi_register_handle(const weft_ctx *ctx, void *handle)
{
    weft_dlapi_ctx_node *node;
    int status = WEFT_OK;
    size_t i;

    if (!handle)
        return WEFT_ERR_INVALID;

    pthread_mutex_lock(&g_registry_lock);
    node = registry_find_or_create_locked(ctx, &status);
    if (!node) {
        pthread_mutex_unlock(&g_registry_lock);
        return status;
    }
    for (i = 0; i < node->handle_count; i++) {
        if (node->handles[i] == handle) {
            pthread_mutex_unlock(&g_registry_lock);
            return WEFT_OK;
        }
    }
    if (node->handle_count == node->handle_cap) {
        size_t new_cap = node->handle_cap ? node->handle_cap * 2 : 16;
        void **new_handles =
            (void **)realloc(node->handles, new_cap * sizeof(void *));
        if (!new_handles) {
            pthread_mutex_unlock(&g_registry_lock);
            return WEFT_ERR_NOMEM;
        }
        node->handles = new_handles;
        node->handle_cap = new_cap;
    }
    node->handles[node->handle_count++] = handle;
    pthread_mutex_unlock(&g_registry_lock);
    return WEFT_OK;
}

int weft_dlapi_unregister_handle(const weft_ctx *ctx, void *handle)
{
    weft_dlapi_ctx_node *node;
    size_t i;

    if (!handle)
        return WEFT_ERR_INVALID;

    pthread_mutex_lock(&g_registry_lock);
    node = registry_find_locked(ctx);
    if (!node) {
        pthread_mutex_unlock(&g_registry_lock);
        return WEFT_ERR_NOT_FOUND;
    }
    for (i = 0; i < node->handle_count; i++) {
        if (node->handles[i] == handle) {
            node->handles[i] = node->handles[node->handle_count - 1];
            node->handle_count--;
            pthread_mutex_unlock(&g_registry_lock);
            return WEFT_OK;
        }
    }
    pthread_mutex_unlock(&g_registry_lock);
    return WEFT_ERR_NOT_FOUND;
}

int weft_dlapi_validate_handle(const weft_ctx *ctx, void *handle,
                               char *errbuf, size_t errlen)
{
    weft_dlapi_ctx_node *node;
    int found = 0;
    size_t i;

    if (errbuf && errlen > 0)
        errbuf[0] = '\0';
    if (!handle) {
        buf_printf(errbuf, errlen, "weft_dlapi: handle is NULL");
        return WEFT_ERR_INVALID;
    }

    pthread_mutex_lock(&g_registry_lock);
    node = registry_find_locked(ctx);
    if (node) {
        for (i = 0; i < node->handle_count; i++) {
            if (node->handles[i] == handle) {
                found = 1;
                break;
            }
        }
    }
    pthread_mutex_unlock(&g_registry_lock);

    if (!found) {
        buf_printf(errbuf, errlen,
                   "weft_dlapi: unknown or closed handle %p", handle);
        return WEFT_ERR_NOT_FOUND;
    }
    return WEFT_OK;
}

int weft_dlapi_set_ops(const weft_ctx *ctx, const weft_dlapi_ops *ops)
{
    weft_dlapi_ctx_node *node;
    int status = WEFT_OK;

    if (!ops)
        return weft_dlapi_clear_ops(ctx);

    pthread_mutex_lock(&g_registry_lock);
    node = registry_find_or_create_locked(ctx, &status);
    if (!node) {
        pthread_mutex_unlock(&g_registry_lock);
        return status;
    }
    node_quiesce_locked(node);
    node->ops = *ops;
    node->has_ops = 1;
    node->clearing_ops = 0;
    pthread_cond_broadcast(&g_registry_cond);
    pthread_mutex_unlock(&g_registry_lock);
    return WEFT_OK;
}

int weft_dlapi_clear_ops(const weft_ctx *ctx)
{
    weft_dlapi_ctx_node *node;

    pthread_mutex_lock(&g_registry_lock);
    node = registry_find_locked(ctx);
    if (node) {
        node_quiesce_locked(node);
        memset(&node->ops, 0, sizeof(node->ops));
        node->has_ops = 0;
        node->clearing_ops = 0;
        pthread_cond_broadcast(&g_registry_cond);
    }
    pthread_mutex_unlock(&g_registry_lock);
    return WEFT_OK;
}

/* Caller must pair a successful copy_ops() with ops_release(ctx) after the
 * copied hook invocation returns, so clear_ops/error_destroy can quiesce. */
static int copy_ops(const weft_ctx *ctx, weft_dlapi_ops *out)
{
    weft_dlapi_ctx_node *node;
    int found = 0;

    pthread_mutex_lock(&g_registry_lock);
    node = registry_find_locked(ctx);
    if (node && node->has_ops && !node->clearing_ops) {
        *out = node->ops;
        node->active_ops++;
        found = 1;
    }
    pthread_mutex_unlock(&g_registry_lock);
    return found;
}

static void ops_release(const weft_ctx *ctx)
{
    weft_dlapi_ctx_node *node;

    pthread_mutex_lock(&g_registry_lock);
    node = registry_find_locked(ctx);
    if (node && node->active_ops > 0)
        node->active_ops--;
    pthread_cond_broadcast(&g_registry_cond);
    pthread_mutex_unlock(&g_registry_lock);
}

int weft_dlapi_dlinfo(const weft_ctx *ctx, void *handle, int request,
                      void *arg)
{
    weft_dlapi_ops ops;
    int status;

    weft_dlapi_error_clear(ctx);

    if (!handle) {
        weft_dlapi_error_set(ctx, "weft_dlinfo: handle is NULL");
        return WEFT_ERR_INVALID;
    }
    status = weft_dlapi_validate_handle(ctx, handle, NULL, 0);
    if (status != WEFT_OK) {
        weft_dlapi_error_set(ctx, "weft_dlinfo: unknown or closed handle %p",
                             handle);
        return status;
    }

    /* Whitelist of supported requests: only RTLD_DI_LINKMAP for now. */
    if (request != RTLD_DI_LINKMAP) {
        weft_dlapi_error_set(
            ctx, "weft_dlinfo: unsupported request %d for handle %p", request,
            handle);
        return WEFT_ERR_UNSUPPORTED;
    }
    if (!arg) {
        weft_dlapi_error_set(
            ctx, "weft_dlinfo: request %d for handle %p requires a non-NULL arg",
            request, handle);
        return WEFT_ERR_INVALID;
    }

    if (!copy_ops(ctx, &ops)) {
        weft_dlapi_error_set(
            ctx, "weft_dlinfo: no engine dlinfo hook registered for context");
        return WEFT_ERR_NOT_INIT;
    }
    if (!ops.dlinfo) {
        ops_release(ctx);
        weft_dlapi_error_set(
            ctx, "weft_dlinfo: no engine dlinfo hook registered for context");
        return WEFT_ERR_NOT_INIT;
    }

    status = ops.dlinfo(ctx, handle, request, arg, ops.user);
    ops_release(ctx);
    if (status != WEFT_OK) {
        if (!weft_dlapi_error_is_set(ctx)) {
            weft_dlapi_error_set(
                ctx,
                "weft_dlinfo: request %d for handle %p failed with status %d",
                request, handle, status);
        }
        return status;
    }
    weft_dlapi_error_clear(ctx);
    return WEFT_OK;
}

void *weft_dlapi_dlsym(const weft_ctx *ctx, void *handle, const char *symbol)
{
    weft_dlapi_ops ops;
    int status;
    void *result = NULL;

    weft_dlapi_error_clear(ctx);

    if (!handle) {
        weft_dlapi_error_set(ctx, "weft_dlsym: handle is NULL");
        return NULL;
    }
    if (!symbol || !symbol[0]) {
        weft_dlapi_error_set(ctx, "weft_dlsym: symbol name is NULL or empty");
        return NULL;
    }
    status = weft_dlapi_validate_handle(ctx, handle, NULL, 0);
    if (status != WEFT_OK) {
        weft_dlapi_error_set(ctx, "weft_dlsym: unknown or closed handle %p",
                             handle);
        return NULL;
    }
    if (!copy_ops(ctx, &ops)) {
        weft_dlapi_error_set(
            ctx, "weft_dlsym: no engine dlsym hook registered for context");
        return NULL;
    }
    if (!ops.dlsym) {
        ops_release(ctx);
        weft_dlapi_error_set(
            ctx, "weft_dlsym: no engine dlsym hook registered for context");
        return NULL;
    }

    status = ops.dlsym(ctx, handle, symbol, &result, ops.user);
    ops_release(ctx);
    if (status != WEFT_OK) {
        if (!weft_dlapi_error_is_set(ctx)) {
            weft_dlapi_error_set(
                ctx,
                "weft_dlsym: symbol '%s' not found in handle %p (status %d)",
                symbol, handle, status);
        }
        return NULL;
    }
    if (!result) {
        if (!weft_dlapi_error_is_set(ctx)) {
            weft_dlapi_error_set(
                ctx, "weft_dlsym: symbol '%s' not found in handle %p", symbol,
                handle);
        }
        return NULL;
    }
    weft_dlapi_error_clear(ctx);
    return result;
}

void weft_dlapi_after_fork(void)
{
    weft_dlapi_ctx_node *node;

    pthread_mutex_init(&g_registry_lock, NULL);
    pthread_cond_init(&g_registry_cond, NULL);
    /* Fork child retains only the forking thread: reset inherited hook
     * quiesce counters so clear_ops/error_destroy cannot wait forever. */
    g_default_node.active_ops = 0;
    g_default_node.clearing_ops = 0;
    for (node = g_registry; node != NULL; node = node->next) {
        node->active_ops = 0;
        node->clearing_ops = 0;
    }
}
