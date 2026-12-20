/*
 * Strong mock libweft-engine.so for the signal stress fixtures.
 *
 * Compiled at test runtime beside a copied test executable so deterministic
 * $ORIGIN engine resolution works without the unsanitized box64 engine. It
 * tracks active handler entries and marks a violation if cleanup overlaps an
 * active handler; the tests themselves guarantee legal quiescent unload.
 */
#include "signal_mock_engine.h"

static mock_signal_engine_state *g_state;
static volatile int g_init_calls;
static volatile int g_cleanup_calls;
static volatile int g_handle_calls;
static volatile int g_violation;
static int g_handle_token;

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
    st->init_calls = __atomic_add_fetch(&g_init_calls, 1, __ATOMIC_RELAXED);
    __atomic_store_n(&g_state, st, __ATOMIC_RELEASE);
    *out = (weft_engine *)(void *)st;
    return WEFT_OK;
}

void weft_engine_cleanup(weft_engine *e)
{
    mock_signal_engine_state *st = (mock_signal_engine_state *)(void *)e;

    if (st != NULL) {
        if (__atomic_load_n(&st->active_handlers, __ATOMIC_ACQUIRE) != 0)
            __atomic_store_n(&g_violation, 1, __ATOMIC_RELEASE);
        __atomic_store_n(&st->alive, 0, __ATOMIC_RELEASE);
        if (__atomic_load_n(&g_state, __ATOMIC_ACQUIRE) == st)
            __atomic_store_n(&g_state, NULL, __ATOMIC_RELEASE);
        free(st);
    }
    __atomic_add_fetch(&g_cleanup_calls, 1, __ATOMIC_RELAXED);
}

void *weft_engine_dlopen(weft_engine *e, const char *path, int mode)
{
    (void)e;
    (void)path;
    (void)mode;
    return &g_handle_token;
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
        __atomic_store_n(&g_violation, 1, __ATOMIC_RELEASE);
        return WEFT_SIGNAL_INVALID;
    }
    __atomic_add_fetch(&st->active_handlers, 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&st->wait_in_handler, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&st->handler_entered, 1, __ATOMIC_RELEASE);
        while (!__atomic_load_n(&st->handler_release, __ATOMIC_ACQUIRE))
            sched_yield();
    }
    if (!__atomic_load_n(&st->alive, __ATOMIC_ACQUIRE))
        __atomic_store_n(&g_violation, 1, __ATOMIC_RELEASE);
    __atomic_add_fetch(&g_handle_calls, 1, __ATOMIC_RELAXED);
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

/* Mock-only control exports used by the re-executed test process. */
void mock_sig_reset_counters(void)
{
    __atomic_store_n(&g_init_calls, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_cleanup_calls, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_handle_calls, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_violation, 0, __ATOMIC_RELAXED);
}

int mock_sig_cleanup_calls(void)
{
    return __atomic_load_n(&g_cleanup_calls, __ATOMIC_RELAXED);
}

int mock_sig_handle_calls(void)
{
    return __atomic_load_n(&g_handle_calls, __ATOMIC_RELAXED);
}

int mock_sig_violation(void)
{
    return __atomic_load_n(&g_violation, __ATOMIC_RELAXED);
}

mock_signal_engine_state *mock_sig_state(void)
{
    return __atomic_load_n(&g_state, __ATOMIC_ACQUIRE);
}
