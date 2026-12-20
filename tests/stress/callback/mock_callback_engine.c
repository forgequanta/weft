/*
 * Minimal thread-safe mock libweft-engine.so for callback lifecycle stress
 * fixtures. Compiled at test runtime and placed in a temp $ORIGIN directory.
 *
 * Captures the production resolver/dispatcher hooks installed by callback_api
 * and tracks host_entry -> token bindings so the test can exercise legal
 * concurrent register/resolve/dispatch/unregister of distinct entries.
 */
#include "weft_engine.h"

#include <pthread.h>
#include <stdint.h>
#include <string.h>

#define MOCK_MAX_HOSTS 64

typedef struct mock_host_binding {
    const void *entry;
    uint32_t token;
    int valid;
} mock_host_binding;

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static weft_engine_symbol_resolver_fn g_resolver;
static void *g_resolver_user;
static weft_engine_callback_dispatch_fn g_dispatcher;
static void *g_dispatcher_user;
static mock_host_binding g_bindings[MOCK_MAX_HOSTS];
static int g_binding_count;
static int g_engine_tok;
static int g_handle_tok;
static int g_symbol_tok;
static int g_bridge_tok;
static int g_make_bridge_calls;
static int g_invalidate_calls;
static int g_cleanup_calls;

void stress_mock_engine_reset(void)
{
    pthread_mutex_lock(&g_mu);
    g_resolver = NULL;
    g_resolver_user = NULL;
    g_dispatcher = NULL;
    g_dispatcher_user = NULL;
    memset(g_bindings, 0, sizeof(g_bindings));
    g_binding_count = 0;
    g_make_bridge_calls = 0;
    g_invalidate_calls = 0;
    g_cleanup_calls = 0;
    pthread_mutex_unlock(&g_mu);
}

int stress_mock_get_resolver(weft_engine_symbol_resolver_fn *fn, void **user)
{
    pthread_mutex_lock(&g_mu);
    if (fn != NULL)
        *fn = g_resolver;
    if (user != NULL)
        *user = g_resolver_user;
    pthread_mutex_unlock(&g_mu);
    return (g_resolver != NULL && g_resolver_user != NULL) ? 0 : -1;
}

int stress_mock_get_dispatcher(weft_engine_callback_dispatch_fn *fn,
                               void **user)
{
    pthread_mutex_lock(&g_mu);
    if (fn != NULL)
        *fn = g_dispatcher;
    if (user != NULL)
        *user = g_dispatcher_user;
    pthread_mutex_unlock(&g_mu);
    return (g_dispatcher != NULL && g_dispatcher_user != NULL) ? 0 : -1;
}

int stress_mock_get_token(const void *host_entry, uint32_t *token)
{
    int i;
    int found = 0;

    if (token != NULL)
        *token = 0;
    pthread_mutex_lock(&g_mu);
    for (i = 0; i < g_binding_count; i++) {
        if (g_bindings[i].entry == host_entry && g_bindings[i].valid) {
            if (token != NULL)
                *token = g_bindings[i].token;
            found = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g_mu);
    return found ? 0 : -1;
}

int stress_mock_make_bridge_calls(void)
{
    int n;
    pthread_mutex_lock(&g_mu);
    n = g_make_bridge_calls;
    pthread_mutex_unlock(&g_mu);
    return n;
}

int stress_mock_invalidate_calls(void)
{
    int n;
    pthread_mutex_lock(&g_mu);
    n = g_invalidate_calls;
    pthread_mutex_unlock(&g_mu);
    return n;
}

int stress_mock_cleanup_calls(void)
{
    int n;
    pthread_mutex_lock(&g_mu);
    n = g_cleanup_calls;
    pthread_mutex_unlock(&g_mu);
    return n;
}

int weft_engine_init(const weft_engine_config *cfg, weft_engine **out)
{
    (void)cfg;
    if (out == NULL)
        return WEFT_ERR_INVALID;
    *out = (weft_engine *)(void *)&g_engine_tok;
    return WEFT_OK;
}

void weft_engine_cleanup(weft_engine *e)
{
    (void)e;
    pthread_mutex_lock(&g_mu);
    g_cleanup_calls++;
    pthread_mutex_unlock(&g_mu);
}

void *weft_engine_dlopen(weft_engine *e, const char *path, int mode)
{
    (void)e;
    (void)path;
    (void)mode;
    return (void *)&g_handle_tok;
}

void *weft_engine_dlsym(weft_engine *e, void *handle, const char *name)
{
    (void)e;
    (void)handle;
    (void)name;
    return (void *)&g_symbol_tok;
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
    return "";
}

int weft_engine_call(weft_engine *e, void *entry, weft_guest_regs *regs)
{
    (void)e;
    (void)entry;
    if (regs != NULL)
        regs->rax = 0;
    return WEFT_OK;
}

void *weft_engine_make_callback_bridge(weft_engine *e, const void *host_entry,
                                       const char *signature, uint32_t token)
{
    int i;
    (void)e;
    (void)signature;
    if (host_entry == NULL || token == 0)
        return NULL;
    pthread_mutex_lock(&g_mu);
    g_make_bridge_calls++;
    for (i = 0; i < g_binding_count; i++) {
        if (g_bindings[i].entry == host_entry) {
            g_bindings[i].token = token;
            g_bindings[i].valid = 1;
            break;
        }
    }
    if (i == g_binding_count && g_binding_count < MOCK_MAX_HOSTS) {
        g_bindings[i].entry = host_entry;
        g_bindings[i].token = token;
        g_bindings[i].valid = 1;
        g_binding_count++;
    }
    pthread_mutex_unlock(&g_mu);
    return (void *)&g_bridge_tok;
}

int weft_engine_set_symbol_resolver(weft_engine *e, void *fn, void *user)
{
    (void)e;
    pthread_mutex_lock(&g_mu);
    g_resolver = (weft_engine_symbol_resolver_fn)fn;
    g_resolver_user = fn != NULL ? user : NULL;
    pthread_mutex_unlock(&g_mu);
    return WEFT_OK;
}

int weft_engine_set_callback_dispatcher(
    weft_engine *e, weft_engine_callback_dispatch_fn fn, void *user)
{
    (void)e;
    pthread_mutex_lock(&g_mu);
    g_dispatcher = fn;
    g_dispatcher_user = fn != NULL ? user : NULL;
    pthread_mutex_unlock(&g_mu);
    return WEFT_OK;
}

int weft_engine_invalidate_callback_bridge(weft_engine *e,
                                           const void *host_entry,
                                           const char *signature)
{
    int i;
    int found = 0;
    (void)e;
    (void)signature;
    pthread_mutex_lock(&g_mu);
    g_invalidate_calls++;
    for (i = 0; i < g_binding_count; i++) {
        if (g_bindings[i].entry == host_entry) {
            g_bindings[i].valid = 0;
            g_bindings[i].token = 0;
            found = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g_mu);
    return found ? WEFT_OK : WEFT_ERR_NOT_FOUND;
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
