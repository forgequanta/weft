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
#include <stdlib.h>
#include <string.h>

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

static int bridge_copy_path_dir(const char *path, char *out, size_t outlen)
{
    const char *slash = strrchr(path, '/');
    size_t dlen;

    if (slash == NULL)
        return -1;
    dlen = (size_t)(slash - path);
    if (dlen == 0) {
        if (outlen < 2)
            return -1;
        out[0] = '/';
        out[1] = '\0';
        return 0;
    }
    if (dlen + 1 > outlen)
        return -1;
    memcpy(out, path, dlen);
    out[dlen] = '\0';
    return 0;
}

/* Derive the directory containing this library (ELF $ORIGIN). Absolute paths
 * are used directly without any cwd dependency. For a DSO loaded by bare
 * soname or a relative path, ask the loader for its actual origin directory
 * (RTLD_NOLOAD avoids loading a second copy), falling back to the canonical
 * path of a relative filename. */
static int bridge_origin_dir(char *out, size_t outlen)
{
    Dl_info info;

    memset(&info, 0, sizeof(info));
    if (dladdr((const void *)&g_bridge_origin_anchor, &info) == 0 ||
        info.dli_fname == NULL || info.dli_fname[0] == '\0')
        return -1;
    if (info.dli_fname[0] == '/')
        return bridge_copy_path_dir(info.dli_fname, out, outlen);
    {
        void *self = dlopen(info.dli_fname,
                            RTLD_NOW | RTLD_NOLOAD | RTLD_LOCAL);
        char origin[PATH_MAX];
        size_t olen;
        int ok;

        if (self != NULL) {
            ok = dlinfo(self, RTLD_DI_ORIGIN, origin);
            dlclose(self);
            if (ok == 0 && origin[0] != '\0') {
                olen = strlen(origin);
                if (olen + 1 > outlen)
                    return -1;
                memcpy(out, origin, olen + 1);
                return 0;
            }
        }
    }
    {
        char resolved[PATH_MAX];
        if (realpath(info.dli_fname, resolved) == NULL)
            return -1;
        return bridge_copy_path_dir(resolved, out, outlen);
    }
}

static void *bridge_open_engine(char *path_out, size_t path_cap)
{
    static const char suffix[] = "/libweft-engine.so";
    char dir[PATH_MAX];
    size_t dlen;
    size_t slen = sizeof(suffix) - 1;

    if (path_out != NULL && path_cap > 0)
        path_out[0] = '\0';
    if (bridge_origin_dir(dir, sizeof(dir)) != 0)
        return NULL;
    dlen = strlen(dir);
    if (dlen + slen + 1 > sizeof(dir))
        return NULL;
    memcpy(dir + dlen, suffix, slen + 1);
    if (path_out != NULL && path_cap > 0) {
        if (strlen(dir) + 1 > path_cap)
            path_out[0] = '\0';
        else
            memcpy(path_out, dir, strlen(dir) + 1);
    }
    return dlopen(dir, RTLD_NOW | RTLD_LOCAL);
}

static int bridge_resolve_locked(weft_engine_fns *out)
{
    weft_engine_fns fns;
    char path[PATH_MAX];
    void *h;
    const char *missing;
    const char *de;

    if (g_bridge_resolved) {
        if (out)
            *out = g_bridge_fns;
        return WEFT_OK;
    }

    memset(&fns, 0, sizeof(fns));
    h = bridge_open_engine(path, sizeof(path));
    if (h == NULL) {
        if (path[0]) {
            de = dlerror();
            bridge_set_error("libweft-engine.so unavailable at %s: %s", path,
                             de && de[0] ? de : "dlopen failed");
        } else {
            bridge_set_error(
                "libweft-engine.so unavailable: cannot determine $ORIGIN");
        }
        if (out)
            memset(out, 0, sizeof(*out));
        return WEFT_ERR_NOT_INIT;
    }

#define BRIDGE_BIND(field, symname)                                            \
    do {                                                                       \
        void *sym__ = dlsym(h, symname);                                       \
        if (sym__ != NULL)                                                     \
            fns.field = (__typeof__(fns.field))sym__;                          \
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

int weft_engine_bridge_find_owner_ex(const weft_engine_fns *fns,
                                     weft_engine *e, const void *entry,
                                     void **owner_out, uint32_t *flags_out)
{
    weft_engine_find_owner_request req;
    int rc;

    if (owner_out != NULL)
        *owner_out = NULL;
    if (flags_out != NULL)
        *flags_out = 0;
    if (fns == NULL || fns->dlinfo == NULL || e == NULL || entry == NULL ||
        owner_out == NULL)
        return WEFT_ERR_INVALID;
    memset(&req, 0, sizeof(req));
    req.entry = entry;
    weft_engine_protocol_init_header(&req.header, sizeof(req));
    rc = fns->dlinfo(e, (void *)(uintptr_t)entry,
                     WEFT_ENGINE_PROTOCOL_FIND_OWNER, &req);
    if (rc == WEFT_OK) {
        *owner_out = req.owner;
        if (flags_out != NULL)
            *flags_out = req.result_flags;
    }
    return rc;
}

int weft_engine_bridge_find_owner(const weft_engine_fns *fns,
                                  weft_engine *e, const void *entry,
                                  void **owner_out)
{
    return weft_engine_bridge_find_owner_ex(fns, e, entry, owner_out, NULL);
}

const char *weft_engine_bridge_last_error(void)
{
    return g_bridge_error[0] ? g_bridge_error : "engine API unavailable";
}

void weft_engine_bridge_after_fork(void)
{
    pthread_mutex_init(&g_bridge_lock, NULL);
}
