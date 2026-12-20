/*
 * Minimal mock libweft-engine.so used by deterministic $ORIGIN engine-layout
 * tests (callback/dl_api/API-loading/fork stress). It exports the current 13
 * weft_engine_* symbols plus atomic mock-only counter getters; it is not the
 * fault-injecting loader lifecycle mock used by test_dlclose.c.
 *
 * Compile with -DMOCK_OMIT_CALL to produce an incomplete engine missing
 * weft_engine_call for ABI/error-path tests.
 */
#include "weft_engine.h"
#include "weft_engine_protocol.h"

#include <stdatomic.h>
#include <stdint.h>
#include <string.h>

static int g_mock_engine_token;
static int g_mock_handle_token;
static int g_mock_symbol_token;
static int g_mock_bridge_token;

static atomic_int g_init_calls;
static atomic_int g_cleanup_calls;
static atomic_int g_dlopen_calls;
static atomic_int g_dlsym_calls;
static atomic_int g_dlclose_calls;
static atomic_int g_dlinfo_calls;
static atomic_int g_call_calls;
static atomic_int g_make_bridge_calls;
static atomic_int g_set_resolver_calls;
static atomic_int g_set_dispatcher_calls;
static atomic_int g_invalidate_calls;
static atomic_int g_handle_signal_calls;
static atomic_int g_handle_refs;

static void counter_inc(atomic_int *counter)
{
    atomic_fetch_add_explicit(counter, 1, memory_order_relaxed);
}

static int counter_get(const atomic_int *counter)
{
    return atomic_load_explicit(counter, memory_order_relaxed);
}

int weft_engine_init(const weft_engine_config *cfg, weft_engine **out)
{
    (void)cfg;
    counter_inc(&g_init_calls);
    if (!out)
        return WEFT_ERR_INVALID;
    *out = (weft_engine *)(void *)&g_mock_engine_token;
    return WEFT_OK;
}

void weft_engine_cleanup(weft_engine *e)
{
    (void)e;
    counter_inc(&g_cleanup_calls);
}

void *weft_engine_dlopen(weft_engine *e, const char *path, int mode)
{
    (void)e;
    (void)path;
    (void)mode;
    counter_inc(&g_dlopen_calls);
    counter_inc(&g_handle_refs);
    return (void *)&g_mock_handle_token;
}

void *weft_engine_dlsym(weft_engine *e, void *handle, const char *name)
{
    (void)e;
    (void)handle;
    (void)name;
    counter_inc(&g_dlsym_calls);
    return (void *)&g_mock_symbol_token;
}

int weft_engine_dlclose(weft_engine *e, void *handle)
{
    (void)e;
    (void)handle;
    counter_inc(&g_dlclose_calls);
    if (handle == (void *)&g_mock_handle_token) {
        int refs = atomic_load_explicit(&g_handle_refs, memory_order_relaxed);
        if (refs > 0)
            atomic_fetch_sub_explicit(&g_handle_refs, 1,
                                      memory_order_relaxed);
    }
    return WEFT_OK;
}

int weft_engine_dlinfo(weft_engine *e, void *handle, int req, void *arg)
{
    (void)e;
    (void)handle;
    counter_inc(&g_dlinfo_calls);
    if ((unsigned)req ==
        (unsigned)WEFT_ENGINE_PROTOCOL_FIND_OWNER) {
        weft_engine_find_owner_request *r =
            (weft_engine_find_owner_request *)arg;
        if (r == NULL ||
            !weft_engine_protocol_header_valid(&r->header, sizeof(*r)))
            return WEFT_ERR_INVALID;
        r->owner = NULL;
        r->result_flags = 0;
        if (r->entry == (const void *)&g_mock_symbol_token) {
            if (atomic_load_explicit(&g_handle_refs,
                                     memory_order_acquire) > 0) {
                r->owner = &g_mock_handle_token;
            } else {
                /* The mock engine never unmaps its static tokens. */
                r->result_flags = WEFT_ENGINE_FIND_OWNER_RESULT_RETAINED;
            }
            return WEFT_OK;
        }
        return WEFT_ERR_NOT_FOUND;
    }
    return WEFT_OK;
}

const char *weft_engine_dlerror(weft_engine *e)
{
    (void)e;
    return "mock engine error";
}

#ifndef MOCK_OMIT_CALL
int weft_engine_call(weft_engine *e, void *entry, weft_guest_regs *regs)
{
    (void)e;
    (void)entry;
    if (regs)
        regs->rax = 0;
    counter_inc(&g_call_calls);
    return WEFT_OK;
}
#endif

void *weft_engine_make_callback_bridge(weft_engine *e, const void *host_entry,
                                       const char *signature, uint32_t token)
{
    (void)e;
    (void)host_entry;
    (void)signature;
    (void)token;
    counter_inc(&g_make_bridge_calls);
    return (void *)&g_mock_bridge_token;
}

int weft_engine_set_symbol_resolver(weft_engine *e, void *fn, void *user)
{
    (void)e;
    (void)fn;
    (void)user;
    counter_inc(&g_set_resolver_calls);
    return WEFT_OK;
}

int weft_engine_set_callback_dispatcher(
    weft_engine *e, weft_engine_callback_dispatch_fn fn, void *user)
{
    (void)e;
    (void)fn;
    (void)user;
    counter_inc(&g_set_dispatcher_calls);
    return WEFT_OK;
}

int weft_engine_invalidate_callback_bridge(weft_engine *e,
                                           const void *host_entry,
                                           const char *signature)
{
    (void)e;
    (void)host_entry;
    (void)signature;
    counter_inc(&g_invalidate_calls);
    return WEFT_OK;
}

int weft_engine_handle_signal(weft_engine *e, int sig, siginfo_t *info,
                              ucontext_t *uc)
{
    (void)e;
    (void)sig;
    (void)info;
    (void)uc;
    counter_inc(&g_handle_signal_calls);
    return WEFT_SIGNAL_HANDLED;
}

/* Mock-only control getters (not part of the production engine ABI). */
int mock_engine_init_calls(void) { return counter_get(&g_init_calls); }
int mock_engine_cleanup_calls(void) { return counter_get(&g_cleanup_calls); }
int mock_engine_dlopen_calls(void) { return counter_get(&g_dlopen_calls); }
int mock_engine_dlsym_calls(void) { return counter_get(&g_dlsym_calls); }
int mock_engine_dlclose_calls(void) { return counter_get(&g_dlclose_calls); }
int mock_engine_dlinfo_calls(void) { return counter_get(&g_dlinfo_calls); }
int mock_engine_call_calls(void) { return counter_get(&g_call_calls); }
int mock_engine_make_bridge_calls(void)
{
    return counter_get(&g_make_bridge_calls);
}
int mock_engine_set_resolver_calls(void)
{
    return counter_get(&g_set_resolver_calls);
}
int mock_engine_set_dispatcher_calls(void)
{
    return counter_get(&g_set_dispatcher_calls);
}
int mock_engine_invalidate_calls(void)
{
    return counter_get(&g_invalidate_calls);
}
int mock_engine_handle_signal_calls(void)
{
    return counter_get(&g_handle_signal_calls);
}
