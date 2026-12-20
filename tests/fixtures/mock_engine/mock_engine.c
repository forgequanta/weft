/*
 * Full mock libweft-engine.so for task 2.1 red tests.
 *
 * Exports the current 13 weft_engine_* symbols (no new ABI-version export is
 * introduced; task 2.1/2.2 keep the engine export count at 13) plus a few
 * mock-only counter getters used by the tests. Compile with -DMOCK_OMIT_CALL
 * to produce an incomplete engine missing weft_engine_call.
 */
#include "weft_engine.h"

#include <stdint.h>

static int g_mock_engine_token;
static int g_mock_handle_token;
static int g_mock_symbol_token;
static int g_mock_bridge_token;

static int g_init_calls;
static int g_cleanup_calls;
static int g_dlopen_calls;
static int g_dlsym_calls;
static int g_dlclose_calls;
static int g_dlinfo_calls;
static int g_call_calls;
static int g_make_bridge_calls;
static int g_set_resolver_calls;
static int g_set_dispatcher_calls;
static int g_invalidate_calls;
static int g_handle_signal_calls;

int weft_engine_init(const weft_engine_config *cfg, weft_engine **out)
{
    (void)cfg;
    g_init_calls++;
    if (!out)
        return WEFT_ERR_INVALID;
    *out = (weft_engine *)(void *)&g_mock_engine_token;
    return WEFT_OK;
}

void weft_engine_cleanup(weft_engine *e)
{
    (void)e;
    g_cleanup_calls++;
}

void *weft_engine_dlopen(weft_engine *e, const char *path, int mode)
{
    (void)e;
    (void)path;
    (void)mode;
    g_dlopen_calls++;
    return (void *)&g_mock_handle_token;
}

void *weft_engine_dlsym(weft_engine *e, void *handle, const char *name)
{
    (void)e;
    (void)handle;
    (void)name;
    g_dlsym_calls++;
    return (void *)&g_mock_symbol_token;
}

int weft_engine_dlclose(weft_engine *e, void *handle)
{
    (void)e;
    (void)handle;
    g_dlclose_calls++;
    return WEFT_OK;
}

int weft_engine_dlinfo(weft_engine *e, void *handle, int req, void *arg)
{
    (void)e;
    (void)handle;
    (void)req;
    (void)arg;
    g_dlinfo_calls++;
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
    g_call_calls++;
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
    g_make_bridge_calls++;
    return (void *)&g_mock_bridge_token;
}

int weft_engine_set_symbol_resolver(weft_engine *e, void *fn, void *user)
{
    (void)e;
    (void)fn;
    (void)user;
    g_set_resolver_calls++;
    return WEFT_OK;
}

int weft_engine_set_callback_dispatcher(
    weft_engine *e, weft_engine_callback_dispatch_fn fn, void *user)
{
    (void)e;
    (void)fn;
    (void)user;
    g_set_dispatcher_calls++;
    return WEFT_OK;
}

int weft_engine_invalidate_callback_bridge(weft_engine *e,
                                           const void *host_entry,
                                           const char *signature)
{
    (void)e;
    (void)host_entry;
    (void)signature;
    g_invalidate_calls++;
    return WEFT_OK;
}

int weft_engine_handle_signal(weft_engine *e, int sig, siginfo_t *info,
                              ucontext_t *uc)
{
    (void)e;
    (void)sig;
    (void)info;
    (void)uc;
    g_handle_signal_calls++;
    return WEFT_SIGNAL_HANDLED;
}

/* Mock-only control getters (not part of the production engine ABI). */
int mock_engine_init_calls(void) { return g_init_calls; }
int mock_engine_cleanup_calls(void) { return g_cleanup_calls; }
int mock_engine_dlopen_calls(void) { return g_dlopen_calls; }
int mock_engine_dlsym_calls(void) { return g_dlsym_calls; }
int mock_engine_dlclose_calls(void) { return g_dlclose_calls; }
int mock_engine_dlinfo_calls(void) { return g_dlinfo_calls; }
int mock_engine_call_calls(void) { return g_call_calls; }
int mock_engine_make_bridge_calls(void) { return g_make_bridge_calls; }
int mock_engine_set_resolver_calls(void) { return g_set_resolver_calls; }
int mock_engine_set_dispatcher_calls(void) { return g_set_dispatcher_calls; }
int mock_engine_invalidate_calls(void) { return g_invalidate_calls; }
int mock_engine_handle_signal_calls(void) { return g_handle_signal_calls; }
