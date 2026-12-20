#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "api/engine_bridge.h"

#include <dlfcn.h>
#include <limits.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* Weak engine entry points: a real libweft-engine.so can be linked directly by
 * the host/test, or resolved via $ORIGIN/loader search at runtime. All 13 must
 * be present before the bridge publishes a resolved table. */
extern int weft_engine_init(const weft_engine_config *, weft_engine **)
    __attribute__((weak));
extern void weft_engine_cleanup(weft_engine *) __attribute__((weak));
extern void *weft_engine_dlopen(weft_engine *, const char *, int)
    __attribute__((weak));
extern void *weft_engine_dlsym(weft_engine *, void *, const char *)
    __attribute__((weak));
extern int weft_engine_dlclose(weft_engine *, void *) __attribute__((weak));
extern int weft_engine_dlinfo(weft_engine *, void *, int, void *)
    __attribute__((weak));
extern const char *weft_engine_dlerror(weft_engine *)
    __attribute__((weak));
extern int weft_engine_call(weft_engine *, void *, weft_guest_regs *)
    __attribute__((weak));
extern void *weft_engine_make_callback_bridge(weft_engine *, const void *,
                                              const char *, uint32_t)
    __attribute__((weak));
extern int weft_engine_set_symbol_resolver(weft_engine *, void *, void *)
    __attribute__((weak));
extern int weft_engine_handle_signal(weft_engine *, int, siginfo_t *,
                                     ucontext_t *) __attribute__((weak));
extern int weft_engine_set_callback_dispatcher(
    weft_engine *, weft_engine_callback_dispatch_fn, void *)
    __attribute__((weak));
extern int weft_engine_invalidate_callback_bridge(weft_engine *, const void *,
                                                  const char *)
    __attribute__((weak));

static pthread_mutex_t g_bridge_lock = PTHREAD_MUTEX_INITIALIZER;
static weft_engine_fns g_bridge_fns;
static int g_bridge_resolved = 0;
static void *g_bridge_handle = NULL;
static _Thread_local char g_bridge_error[512] = "";

/* Anchor inside libweft.so/libweft_core for $ORIGIN resolution. */
static const char g_bridge_origin_anchor;

static void bridge_set_error(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_bridge_error, sizeof(g_bridge_error), fmt, ap);
    va_end(ap);
    g_bridge_error[sizeof(g_bridge_error) - 1] = '\0';
}

static void bridge_copy_error(char *errbuf, size_t errlen)
{
    if (errbuf == NULL || errlen == 0)
        return;
    snprintf(errbuf, errlen, "%s",
             g_bridge_error[0] ? g_bridge_error : "engine API unavailable");
    errbuf[errlen - 1] = '\0';
}

static void bridge_fill_weak(weft_engine_fns *fns)
{
    memset(fns, 0, sizeof(*fns));
    fns->init = weft_engine_init;
    fns->cleanup = weft_engine_cleanup;
    fns->dlopen = weft_engine_dlopen;
    fns->dlsym = weft_engine_dlsym;
    fns->dlclose = weft_engine_dlclose;
    fns->dlinfo = weft_engine_dlinfo;
    fns->dlerror = weft_engine_dlerror;
    fns->call = weft_engine_call;
    fns->make_bridge = weft_engine_make_callback_bridge;
    fns->set_resolver = weft_engine_set_symbol_resolver;
    fns->handle_signal = weft_engine_handle_signal;
    fns->set_dispatcher = weft_engine_set_callback_dispatcher;
    fns->invalidate_bridge = weft_engine_invalidate_callback_bridge;
}

static int bridge_table_complete(const weft_engine_fns *fns)
{
    return fns->init && fns->cleanup && fns->dlopen && fns->dlsym &&
           fns->dlclose && fns->dlinfo && fns->dlerror && fns->call &&
           fns->make_bridge && fns->set_resolver && fns->handle_signal &&
           fns->set_dispatcher && fns->invalidate_bridge;
}

static const char *bridge_first_missing(const weft_engine_fns *fns)
{
    if (!fns->init) return "weft_engine_init";
    if (!fns->cleanup) return "weft_engine_cleanup";
    if (!fns->dlopen) return "weft_engine_dlopen";
    if (!fns->dlsym) return "weft_engine_dlsym";
    if (!fns->dlclose) return "weft_engine_dlclose";
    if (!fns->dlinfo) return "weft_engine_dlinfo";
    if (!fns->dlerror) return "weft_engine_dlerror";
    if (!fns->call) return "weft_engine_call";
    if (!fns->make_bridge) return "weft_engine_make_callback_bridge";
    if (!fns->set_resolver) return "weft_engine_set_symbol_resolver";
    if (!fns->handle_signal) return "weft_engine_handle_signal";
    if (!fns->set_dispatcher) return "weft_engine_set_callback_dispatcher";
    if (!fns->invalidate_bridge)
        return "weft_engine_invalidate_callback_bridge";
    return NULL;
}

static void *bridge_open_engine(void)
{
    void *h = NULL;
    Dl_info info;

    memset(&info, 0, sizeof(info));
    if (dladdr((const void *)&g_bridge_origin_anchor, &info) != 0 &&
        info.dli_fname != NULL && info.dli_fname[0] != '\0') {
        const char *slash = strrchr(info.dli_fname, '/');
        if (slash != NULL) {
            char path[PATH_MAX];
            size_t dlen = (size_t)(slash - info.dli_fname);
            if (dlen + sizeof("/libweft-engine.so") < sizeof(path)) {
                memcpy(path, info.dli_fname, dlen);
                memcpy(path + dlen, "/libweft-engine.so",
                       sizeof("/libweft-engine.so"));
                h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
            }
        }
    }
    if (h == NULL)
        h = dlopen("libweft-engine.so", RTLD_NOW | RTLD_LOCAL);
    return h;
}

static int bridge_resolve_locked(weft_engine_fns *out)
{
    weft_engine_fns fns;
    void *h;
    const char *missing;
    const char *de;

    if (g_bridge_resolved) {
        if (out)
            *out = g_bridge_fns;
        return WEFT_OK;
    }

    bridge_fill_weak(&fns);
    if (bridge_table_complete(&fns)) {
        g_bridge_fns = fns;
        __atomic_store_n(&g_bridge_resolved, 1, __ATOMIC_RELEASE);
        g_bridge_error[0] = '\0';
        if (out)
            *out = g_bridge_fns;
        return WEFT_OK;
    }

    h = bridge_open_engine();
    if (h == NULL) {
        de = dlerror();
        bridge_set_error("libweft-engine.so unavailable: %s",
                         de && de[0] ? de : "dlopen failed");
        if (out)
            memset(out, 0, sizeof(*out));
        return WEFT_ERR_NOT_INIT;
    }

#define BRIDGE_BIND(field, symname)                                            \
    do {                                                                       \
        if (fns.field == NULL) {                                               \
            void *sym__ = dlsym(h, symname);                                   \
            if (sym__ != NULL)                                                 \
                fns.field = (__typeof__(fns.field))sym__;                      \
        }                                                                      \
    } while (0)

    BRIDGE_BIND(init, "weft_engine_init");
    BRIDGE_BIND(cleanup, "weft_engine_cleanup");
    BRIDGE_BIND(dlopen, "weft_engine_dlopen");
    BRIDGE_BIND(dlsym, "weft_engine_dlsym");
    BRIDGE_BIND(dlclose, "weft_engine_dlclose");
    BRIDGE_BIND(dlinfo, "weft_engine_dlinfo");
    BRIDGE_BIND(dlerror, "weft_engine_dlerror");
    BRIDGE_BIND(call, "weft_engine_call");
    BRIDGE_BIND(make_bridge, "weft_engine_make_callback_bridge");
    BRIDGE_BIND(set_resolver, "weft_engine_set_symbol_resolver");
    BRIDGE_BIND(handle_signal, "weft_engine_handle_signal");
    BRIDGE_BIND(set_dispatcher, "weft_engine_set_callback_dispatcher");
    BRIDGE_BIND(invalidate_bridge, "weft_engine_invalidate_callback_bridge");
#undef BRIDGE_BIND

    missing = bridge_first_missing(&fns);
    if (missing != NULL) {
        bridge_set_error("libweft-engine.so missing required symbol %s",
                         missing);
        dlclose(h);
        if (out)
            memset(out, 0, sizeof(*out));
        return WEFT_ERR_NOT_INIT;
    }

    g_bridge_fns = fns;
    g_bridge_handle = h;
    __atomic_store_n(&g_bridge_resolved, 1, __ATOMIC_RELEASE);
    g_bridge_error[0] = '\0';
    if (out)
        *out = g_bridge_fns;
    return WEFT_OK;
}

int weft_engine_bridge_resolve(weft_engine_fns *out, char *errbuf,
                               size_t errlen)
{
    weft_engine_fns local;
    int rc;

    if (out == NULL)
        out = &local;
    if (__atomic_load_n(&g_bridge_resolved, __ATOMIC_ACQUIRE)) {
        *out = g_bridge_fns;
        return WEFT_OK;
    }
    pthread_mutex_lock(&g_bridge_lock);
    rc = bridge_resolve_locked(out);
    pthread_mutex_unlock(&g_bridge_lock);
    if (rc != WEFT_OK)
        bridge_copy_error(errbuf, errlen);
    else if (errbuf && errlen)
        errbuf[0] = '\0';
    return rc;
}

int weft_engine_bridge_try_get(weft_engine_fns *out)
{
    if (!__atomic_load_n(&g_bridge_resolved, __ATOMIC_ACQUIRE))
        return 0;
    if (out)
        *out = g_bridge_fns;
    return 1;
}

const char *weft_engine_bridge_last_error(void)
{
    return g_bridge_error[0] ? g_bridge_error : "engine API unavailable";
}

void weft_engine_bridge_after_fork(void)
{
    pthread_mutex_init(&g_bridge_lock, NULL);
}
