/*
 * Strong mock libweft-engine.so for the runtime thread-pool reload fixture.
 *
 * Compiled at test runtime beside a copied test executable so deterministic
 * $ORIGIN engine resolution works under ASan+UBSan and TSan without box64.
 * Captures the production resolver/dispatcher hooks installed by callback_api
 * and tracks host_entry -> token bindings for legal concurrent dispatch.
 */
#include "weft_engine.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <string.h>

#define RUNTIME_MOCK_MAX_HOSTS 8

typedef struct runtime_mock_host_slot {
    const void *entry;
    _Atomic uint32_t token;
    _Atomic int bridge_calls;
} runtime_mock_host_slot;

static runtime_mock_host_slot g_hosts[RUNTIME_MOCK_MAX_HOSTS];
static int g_host_count;
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static weft_engine_symbol_resolver_fn g_resolver;
static void *g_resolver_user;
static weft_engine_callback_dispatch_fn g_dispatcher;
static void *g_dispatcher_user;
static int g_engine_tok;
static int g_handle_tok;
static int g_symbol_tok;
static int g_bridge_tok;
static _Atomic int g_cleanup_calls;
static _Atomic int g_make_bridge_calls;
static _Atomic int g_invalidate_calls;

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
    atomic_fetch_add_explicit(&g_cleanup_calls, 1, memory_order_relaxed);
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
    if (regs)
        regs->rax = 0;
    return WEFT_OK;
}

void *weft_engine_make_callback_bridge(weft_engine *e, const void *host_entry,
                                       const char *signature, uint32_t token)
{
    (void)e;
    (void)signature;
    atomic_fetch_add_explicit(&g_make_bridge_calls, 1, memory_order_relaxed);
    for (int i = 0; i < g_host_count; i++) {
        if (g_hosts[i].entry == host_entry) {
            atomic_store_explicit(&g_hosts[i].token, token,
                                  memory_order_release);
            atomic_fetch_add_explicit(&g_hosts[i].bridge_calls, 1,
                                      memory_order_relaxed);
        }
    }
    return (void *)&g_bridge_tok;
}

int weft_engine_set_symbol_resolver(weft_engine *e, void *fn, void *user)
{
    (void)e;
    pthread_mutex_lock(&g_mu);
    g_resolver = (weft_engine_symbol_resolver_fn)fn;
    g_resolver_user = fn ? user : NULL;
    pthread_mutex_unlock(&g_mu);
    return WEFT_OK;
}

int weft_engine_set_callback_dispatcher(
    weft_engine *e, weft_engine_callback_dispatch_fn fn, void *user)
{
    (void)e;
    pthread_mutex_lock(&g_mu);
    g_dispatcher = fn;
    g_dispatcher_user = fn ? user : NULL;
    pthread_mutex_unlock(&g_mu);
    return WEFT_OK;
}

int weft_engine_invalidate_callback_bridge(weft_engine *e,
                                           const void *host_entry,
                                           const char *signature)
{
    (void)e;
    (void)host_entry;
    (void)signature;
    atomic_fetch_add_explicit(&g_invalidate_calls, 1, memory_order_relaxed);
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

/* Mock-only control exports used by the re-executed test process. */
void stress_mock_set_hosts(const void *const *entries, int count)
{
    if (count > RUNTIME_MOCK_MAX_HOSTS)
        count = RUNTIME_MOCK_MAX_HOSTS;
    g_host_count = count;
    for (int i = 0; i < count; i++) {
        g_hosts[i].entry = entries[i];
        atomic_store_explicit(&g_hosts[i].token, 0, memory_order_release);
        atomic_store_explicit(&g_hosts[i].bridge_calls, 0,
                              memory_order_relaxed);
    }
}

void stress_mock_get_hooks(weft_engine_symbol_resolver_fn *resolver,
                           void **resolver_user,
                           weft_engine_callback_dispatch_fn *dispatcher,
                           void **dispatcher_user)
{
    pthread_mutex_lock(&g_mu);
    if (resolver)
        *resolver = g_resolver;
    if (resolver_user)
        *resolver_user = g_resolver_user;
    if (dispatcher)
        *dispatcher = g_dispatcher;
    if (dispatcher_user)
        *dispatcher_user = g_dispatcher_user;
    pthread_mutex_unlock(&g_mu);
}

uint32_t stress_mock_host_token(int index)
{
    if (index < 0 || index >= g_host_count)
        return 0;
    return atomic_load_explicit(&g_hosts[index].token, memory_order_acquire);
}

int stress_mock_host_bridge_calls(int index)
{
    if (index < 0 || index >= g_host_count)
        return 0;
    return atomic_load_explicit(&g_hosts[index].bridge_calls,
                                memory_order_relaxed);
}

int stress_mock_cleanup_calls(void)
{
    return atomic_load_explicit(&g_cleanup_calls, memory_order_relaxed);
}

int stress_mock_make_bridge_calls(void)
{
    return atomic_load_explicit(&g_make_bridge_calls, memory_order_relaxed);
}
