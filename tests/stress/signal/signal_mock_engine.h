/*
 * Shared strong mock engine for task 6.3 signal stress fixtures.
 *
 * Stress targets link the real weft_core static library. Defining the 13
 * weft_engine_* entry points here lets weft_load()/weft_handle_signal()/unload
 * exercise the production signal/bridge/lifecycle code without requiring the
 * separately-built engine shared object.
 */
#ifndef WEFT_STRESS_SIGNAL_MOCK_ENGINE_H
#define WEFT_STRESS_SIGNAL_MOCK_ENGINE_H

#include "weft_engine.h"

#include <sched.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct mock_signal_engine_state {
    volatile int alive;
    volatile int active_handlers;
    volatile int wait_in_handler;
    volatile int handler_entered;
    volatile int handler_release;
    int handler_rc;
    int init_calls;
} mock_signal_engine_state;

static mock_signal_engine_state *g_mock_sig_state;
static volatile int g_mock_sig_init_calls;
static volatile int g_mock_sig_cleanup_calls;
static volatile int g_mock_sig_handle_calls;
static volatile int g_mock_sig_violation;
static int g_mock_sig_handle_token;

static inline void mock_sig_reset_counters(void)
{
    __atomic_store_n(&g_mock_sig_init_calls, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_mock_sig_cleanup_calls, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_mock_sig_handle_calls, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_mock_sig_violation, 0, __ATOMIC_RELAXED);
}

int weft_engine_init(const weft_engine_config *cfg, weft_engine **out)
{
    mock_signal_engine_state *st;

    (void)cfg;
    if (out == NULL)
        return WEFT_ERR_INVALID;
    st = (mock_signal_engine_state *)calloc(1, sizeof(*st));
    if (st == NULL)
        return WEFT_ERR_NOMEM;
    __atomic_store_n(&st->alive, 1, __ATOMIC_RELEASE);
    st->handler_rc = WEFT_SIGNAL_HANDLED;
    st->init_calls = __atomic_add_fetch(&g_mock_sig_init_calls, 1,
                                        __ATOMIC_RELAXED);
    g_mock_sig_state = st;
    *out = (weft_engine *)(void *)st;
    return WEFT_OK;
}

void weft_engine_cleanup(weft_engine *e)
{
    mock_signal_engine_state *st = (mock_signal_engine_state *)(void *)e;

    if (st != NULL) {
        if (__atomic_load_n(&st->active_handlers, __ATOMIC_ACQUIRE) != 0)
            __atomic_store_n(&g_mock_sig_violation, 1, __ATOMIC_RELEASE);
        __atomic_store_n(&st->alive, 0, __ATOMIC_RELEASE);
        if (g_mock_sig_state == st)
            g_mock_sig_state = NULL;
        free(st);
    }
    __atomic_add_fetch(&g_mock_sig_cleanup_calls, 1, __ATOMIC_RELAXED);
}

void *weft_engine_dlopen(weft_engine *e, const char *path, int mode)
{
    (void)e;
    (void)path;
    (void)mode;
    return &g_mock_sig_handle_token;
}

void *weft_engine_dlsym(weft_engine *e, void *handle, const char *name)
{
    (void)e;
    (void)handle;
    (void)name;
    return NULL;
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
    (void)regs;
    return WEFT_ERR_NOT_INIT;
}

void *weft_engine_make_callback_bridge(weft_engine *e, const void *host_entry,
                                       const char *signature, uint32_t token)
{
    (void)e;
    (void)host_entry;
    (void)signature;
    (void)token;
    return NULL;
}

int weft_engine_set_symbol_resolver(weft_engine *e, void *fn, void *user)
{
    (void)e;
    (void)fn;
    (void)user;
    return WEFT_OK;
}

int weft_engine_handle_signal(weft_engine *e, int sig, siginfo_t *info,
                              ucontext_t *uc)
{
    mock_signal_engine_state *st = (mock_signal_engine_state *)(void *)e;

    (void)sig;
    (void)info;
    (void)uc;
    if (st == NULL || !__atomic_load_n(&st->alive, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&g_mock_sig_violation, 1, __ATOMIC_RELEASE);
        return WEFT_SIGNAL_INVALID;
    }
    __atomic_add_fetch(&st->active_handlers, 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&st->wait_in_handler, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&st->handler_entered, 1, __ATOMIC_RELEASE);
        while (!__atomic_load_n(&st->handler_release, __ATOMIC_ACQUIRE))
            sched_yield();
    }
    if (!__atomic_load_n(&st->alive, __ATOMIC_ACQUIRE))
        __atomic_store_n(&g_mock_sig_violation, 1, __ATOMIC_RELEASE);
    __atomic_add_fetch(&g_mock_sig_handle_calls, 1, __ATOMIC_RELAXED);
    __atomic_sub_fetch(&st->active_handlers, 1, __ATOMIC_SEQ_CST);
    return st->handler_rc;
}

int weft_engine_set_callback_dispatcher(
    weft_engine *e, weft_engine_callback_dispatch_fn fn, void *user)
{
    (void)e;
    (void)fn;
    (void)user;
    return WEFT_OK;
}

int weft_engine_invalidate_callback_bridge(weft_engine *e,
                                           const void *host_entry,
                                           const char *signature)
{
    (void)e;
    (void)host_entry;
    (void)signature;
    return WEFT_OK;
}

#endif /* WEFT_STRESS_SIGNAL_MOCK_ENGINE_H */
