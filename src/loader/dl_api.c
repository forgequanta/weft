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
    uint64_t id;
    weft_dlapi_ops ops;
    int has_ops;
    void **handles;
    size_t handle_count;
    size_t handle_cap;
    struct weft_dlapi_ctx_node *next;
} weft_dlapi_ctx_node;

static pthread_mutex_t g_registry_lock = PTHREAD_MUTEX_INITIALIZER;
static weft_dlapi_ctx_node *g_registry;
static uint64_t g_next_ctx_id = 2;

/* Reserved default context (NULL) with stable generation id 1. */
static weft_dlapi_ctx_node g_default_node = {
    NULL, 1, {NULL, NULL, NULL}, 0, NULL, 0, 0, NULL};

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
    node->id = g_next_ctx_id++;
    node->next = g_registry;
    g_registry = node;
    if (status)
        *status = WEFT_OK;
    return node;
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
    uint64_t ctx_id;
    uint64_t last_used;
    int used;
    int has_error;
    char msg[WEFT_DLAPI_ERROR_MAX];
} weft_dlapi_error_slot;

static _Thread_local weft_dlapi_error_slot
    g_tls_slots[WEFT_DLAPI_TLS_SLOTS];
static _Thread_local uint64_t g_tls_clock;

static weft_dlapi_error_slot *slot_find_locked(uint64_t ctx_id, int create)
{
    size_t i;
    weft_dlapi_error_slot *empty = NULL;
    weft_dlapi_error_slot *oldest = NULL;

    if (ctx_id == 0)
        return NULL;
    for (i = 0; i < WEFT_DLAPI_TLS_SLOTS; i++) {
        weft_dlapi_error_slot *slot = &g_tls_slots[i];
        if (slot->used && slot->ctx_id == ctx_id) {
            slot->last_used = ++g_tls_clock;
            return slot;
        }
        if (!slot->used && !empty)
            empty = slot;
        if (!oldest || slot->last_used < oldest->last_used)
            oldest = slot;
    }
    if (!create)
        return NULL;

    {
        weft_dlapi_error_slot *slot = empty ? empty : oldest;
        memset(slot, 0, sizeof(*slot));
        slot->used = 1;
        slot->ctx_id = ctx_id;
        slot->last_used = ++g_tls_clock;
        return slot;
    }
}

static void slot_clear_id(uint64_t ctx_id)
{
    size_t i;

    if (ctx_id == 0)
        return;
    for (i = 0; i < WEFT_DLAPI_TLS_SLOTS; i++) {
        weft_dlapi_error_slot *slot = &g_tls_slots[i];
        if (slot->used && slot->ctx_id == ctx_id) {
            memset(slot, 0, sizeof(*slot));
            return;
        }
    }
}

static uint64_t error_ctx_id(const weft_ctx *ctx, int create, int *status)
{
    weft_dlapi_ctx_node *node;
    uint64_t id = 0;

    if (status)
        *status = WEFT_OK;
    if (ctx == NULL)
        return g_default_node.id;

    pthread_mutex_lock(&g_registry_lock);
    node = create ? registry_find_or_create_locked(ctx, status)
                  : registry_find_locked(ctx);
    if (node)
        id = node->id;
    pthread_mutex_unlock(&g_registry_lock);
    return id;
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
    int status = WEFT_OK;

    pthread_mutex_lock(&g_registry_lock);
    (void)registry_find_or_create_locked(ctx, &status);
    pthread_mutex_unlock(&g_registry_lock);
    return status;
}

void weft_dlapi_error_destroy(const weft_ctx *ctx)
{
    uint64_t id = 0;
    weft_dlapi_ctx_node *node;
    weft_dlapi_ctx_node *prev = NULL;

    pthread_mutex_lock(&g_registry_lock);
    if (ctx == NULL) {
        id = g_default_node.id;
        node_clear_payload(&g_default_node);
    } else {
        for (node = g_registry; node; prev = node, node = node->next) {
            if (node->ctx == ctx)
                break;
        }
        if (node) {
            id = node->id;
            if (prev)
                prev->next = node->next;
            else
                g_registry = node->next;
            node_clear_payload(node);
            free(node);
        }
    }
    pthread_mutex_unlock(&g_registry_lock);

    if (id != 0)
        slot_clear_id(id);
}

int weft_dlapi_error_set_v(const weft_ctx *ctx, const char *fmt, va_list ap)
{
    uint64_t id;
    int status = WEFT_OK;
    weft_dlapi_error_slot *slot;

    if (!fmt)
        return WEFT_ERR_INVALID;
    id = error_ctx_id(ctx, 1, &status);
    if (id == 0)
        return status != WEFT_OK ? status : WEFT_ERR_NOMEM;
    slot = slot_find_locked(id, 1);
    if (!slot)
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
    if (!text)
        return WEFT_ERR_INVALID;
    return weft_dlapi_error_set(ctx, "%s", text);
}

void weft_dlapi_error_clear(const weft_ctx *ctx)
{
    uint64_t id;
    int status = WEFT_OK;
    weft_dlapi_error_slot *slot;

    id = error_ctx_id(ctx, 0, &status);
    if (id == 0)
        return;
    slot = slot_find_locked(id, 0);
    if (slot) {
        slot->has_error = 0;
        slot->msg[0] = '\0';
    }
}

const char *weft_dlapi_error_get(const weft_ctx *ctx)
{
    uint64_t id;
    int status = WEFT_OK;
    weft_dlapi_error_slot *slot;

    id = error_ctx_id(ctx, 0, &status);
    if (id == 0)
        return NULL;
    slot = slot_find_locked(id, 0);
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
    uint64_t id;
    int status = WEFT_OK;
    weft_dlapi_error_slot *slot;

    id = error_ctx_id(ctx, 0, &status);
    if (id == 0)
        return NULL;
    slot = slot_find_locked(id, 0);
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
    node->ops = *ops;
    node->has_ops = 1;
    pthread_mutex_unlock(&g_registry_lock);
    return WEFT_OK;
}

int weft_dlapi_clear_ops(const weft_ctx *ctx)
{
    weft_dlapi_ctx_node *node;

    pthread_mutex_lock(&g_registry_lock);
    node = registry_find_locked(ctx);
    if (node) {
        memset(&node->ops, 0, sizeof(node->ops));
        node->has_ops = 0;
    }
    pthread_mutex_unlock(&g_registry_lock);
    return WEFT_OK;
}

static int copy_ops(const weft_ctx *ctx, weft_dlapi_ops *out)
{
    weft_dlapi_ctx_node *node;
    int found = 0;

    pthread_mutex_lock(&g_registry_lock);
    node = registry_find_locked(ctx);
    if (node && node->has_ops) {
        *out = node->ops;
        found = 1;
    }
    pthread_mutex_unlock(&g_registry_lock);
    return found;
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

    if (!copy_ops(ctx, &ops) || !ops.dlinfo) {
        weft_dlapi_error_set(
            ctx, "weft_dlinfo: no engine dlinfo hook registered for context");
        return WEFT_ERR_NOT_INIT;
    }

    status = ops.dlinfo(ctx, handle, request, arg, ops.user);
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
    if (!copy_ops(ctx, &ops) || !ops.dlsym) {
        weft_dlapi_error_set(
            ctx, "weft_dlsym: no engine dlsym hook registered for context");
        return NULL;
    }

    status = ops.dlsym(ctx, handle, symbol, &result, ops.user);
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
    pthread_mutex_init(&g_registry_lock, NULL);
}
