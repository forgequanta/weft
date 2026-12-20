/*
 * compat/weft_nbl_runtime.c -- Weft-backed NBL generated-wrapper runtime.
 *
 * Drop-in replacement for the loong-apps nbl-bridge runtime/nbl_runtime.c:
 * same API (nbl_rt_ensure / nbl_rt_resolve / nbl_rt_register_cb / logging),
 * but the underlying loader and callback bridge are libweft.so public APIs.
 * It never links or loads libnbl.so / libbox64-shared.so.
 *
 * Environment overrides (all optional):
 *   WEFT_NBL_LIB_PATH (or BE_LIB_PATH)
 *       x86_64 guest library to load; default <shim dir>/libbrowserengine-x86_64.so
 *   WEFT_NBL_LIBRARY_PATH (or NBL_GUEST_LIBRARY_PATH)
 *       guest library search paths passed through weft_config.library_paths
 *   WEFT_NBL_DYNAREC (or BE_NBL_DYNAREC) = 0/1
 *   BE_NBL_HOST_SIGNAL=1 / WEFT_NBL_HOST_SIGNAL=1 -> host_dispatch_signal=1
 *   WEFT_NBL_LOG=1 / BE_NBL_LOG=1 / BE_DEBUG=1 -> diagnostics
 */
#define _GNU_SOURCE 1

#include "runtime/nbl_runtime.h"

#include <dlfcn.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "weft.h"

/* ------------------------------------------------------------------ */
/* diagnostics                                                         */
/* ------------------------------------------------------------------ */

static int diag_enabled(void)
{
    static int cached = -1;
    int v = __atomic_load_n(&cached, __ATOMIC_RELAXED);
    if (v >= 0)
        return v;
    const char *vals[] = {
        getenv("WEFT_NBL_LOG"), getenv("BE_NBL_LOG"), getenv("BE_DEBUG")
    };
    v = 0;
    for (size_t i = 0; i < sizeof(vals) / sizeof(vals[0]); i++) {
        if (vals[i] && *vals[i] && strcmp(vals[i], "0") != 0) {
            v = 1;
            break;
        }
    }
    __atomic_store_n(&cached, v, __ATOMIC_RELAXED);
    return v;
}

static void vlog(const char *tag, const char *fmt, va_list ap)
{
    fprintf(stderr, "[weft-nbl] %s: ", tag);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    fflush(stderr);
}

void nbl_rt_log(const char *fmt, ...)
{
    if (!diag_enabled())
        return;
    va_list ap;
    va_start(ap, fmt);
    vlog("info", fmt, ap);
    va_end(ap);
}

void nbl_rt_error(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vlog("error", fmt, ap);
    va_end(ap);
}

/* ------------------------------------------------------------------ */
/* paths / environment                                                 */
/* ------------------------------------------------------------------ */

/* Exported probe keeps dladdr() returning this shared object's own path. */
__attribute__((visibility("default")))
int weft_nbl_shim_probe(void)
{
    return 1;
}

static int shim_dir(char *out, size_t cap)
{
    Dl_info info;
    char tmp[PATH_MAX];
    char *slash;

    if (!dladdr((void *)&weft_nbl_shim_probe, &info) || !info.dli_fname)
        return -1;
    if (snprintf(tmp, sizeof(tmp), "%s", info.dli_fname) >= (int)sizeof(tmp))
        return -1;
    slash = strrchr(tmp, '/');
    if (slash == NULL)
        return -1;
    if (slash == tmp)
        slash[1] = '\0';
    else
        *slash = '\0';
    if (snprintf(out, cap, "%s", tmp) >= (int)cap)
        return -1;
    return 0;
}

static const char *env_nonempty(const char *a, const char *b)
{
    const char *v = getenv(a);
    if (v && *v)
        return v;
    v = getenv(b);
    if (v && *v)
        return v;
    return NULL;
}

static int env_flag(const char *name)
{
    const char *v = getenv(name);
    return (v && *v && strcmp(v, "0") != 0) ? 1 : 0;
}

/* ------------------------------------------------------------------ */
/* runtime state                                                       */
/* ------------------------------------------------------------------ */

typedef struct rt_cb_entry {
    struct rt_cb_entry *next;
    void *fn_ptr;
    uint32_t proto_id;
    char *name;
    char *sig;
} rt_cb_entry;

static pthread_mutex_t g_init_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_init_state = 0; /* 0 = not tried, 1 = ok, -1 = failed */

static pthread_mutex_t g_resolve_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_cb_mu = PTHREAD_MUTEX_INITIALIZER;

static weft_ctx *g_ctx;
static void *g_lib_handle;
static char g_guest_path[PATH_MAX];
static char g_lib_paths[PATH_MAX * 4];
static rt_cb_entry *g_cb_head;

static void free_cb_list_locked(void)
{
    rt_cb_entry *e = g_cb_head;
    g_cb_head = NULL;
    while (e != NULL) {
        rt_cb_entry *next = e->next;
        free(e->name);
        free(e->sig);
        free(e);
        e = next;
    }
}

static int init_locked(void)
{
    char app_dir[PATH_MAX];
    const char *env_lib;
    const char *env_paths;
    const char *env_dyn;
    weft_config cfg;
    const char *err;

    if (shim_dir(app_dir, sizeof(app_dir)) != 0) {
        nbl_rt_error("cannot determine shim directory via dladdr");
        return -1;
    }

    env_lib = env_nonempty("WEFT_NBL_LIB_PATH", "BE_LIB_PATH");
    if (env_lib != NULL) {
        if (snprintf(g_guest_path, sizeof(g_guest_path), "%s", env_lib) >=
            (int)sizeof(g_guest_path))
            return -1;
    } else {
        if (snprintf(g_guest_path, sizeof(g_guest_path),
                     "%s/libbrowserengine-x86_64.so", app_dir) >=
            (int)sizeof(g_guest_path))
            return -1;
    }

    env_paths = env_nonempty("WEFT_NBL_LIBRARY_PATH",
                             "NBL_GUEST_LIBRARY_PATH");
    if (env_paths != NULL) {
        if (snprintf(g_lib_paths, sizeof(g_lib_paths), "%s", env_paths) >=
            (int)sizeof(g_lib_paths))
            return -1;
    } else {
        int n = snprintf(
            g_lib_paths, sizeof(g_lib_paths),
            "%s:%s/x86_64:"
            "/usr/gnemul/lat-x86_64/usr/lib/x86_64-linux-gnu:"
            "/usr/gnemul/lat-x86_64/usr/lib:"
            "/usr/gnemul/lat-x86_64/lib/x86_64-linux-gnu:"
            "/usr/gnemul/lat-x86_64/lib",
            app_dir, app_dir);
        if (n <= 0 || (size_t)n >= sizeof(g_lib_paths))
            return -1;
    }

    memset(&cfg, 0, sizeof(cfg));
    cfg.struct_size = sizeof(cfg);
    cfg.abi_version = WEFT_ABI_VERSION;
    cfg.library_paths = g_lib_paths;
    cfg.dynarec = -1;
    env_dyn = env_nonempty("WEFT_NBL_DYNAREC", "BE_NBL_DYNAREC");
    if (env_dyn != NULL) {
        if (strcmp(env_dyn, "0") == 0)
            cfg.dynarec = 0;
        else if (strcmp(env_dyn, "1") == 0)
            cfg.dynarec = 1;
        else {
            nbl_rt_error("invalid WEFT_NBL_DYNAREC/BE_NBL_DYNAREC value: %s",
                         env_dyn);
            return -1;
        }
    }
    cfg.trace = env_flag("WEFT_NBL_TRACE");
    cfg.exit_policy = WEFT_EXIT_LINUX;
    cfg.host_dispatch_signal = env_flag("WEFT_NBL_HOST_SIGNAL") ||
                               env_flag("BE_NBL_HOST_SIGNAL");

    g_ctx = weft_load(&cfg);
    if (g_ctx == NULL) {
        err = weft_dlerror(NULL);
        nbl_rt_error("weft_load failed: %s", err ? err : "(no error)");
        return -1;
    }

    g_lib_handle = weft_dlopen(g_ctx, g_guest_path, RTLD_NOW);
    if (g_lib_handle == NULL) {
        err = weft_dlerror(g_ctx);
        nbl_rt_error("weft_dlopen(%s) failed: %s", g_guest_path,
                     err ? err : "(no error)");
        (void)weft_unload(g_ctx);
        g_ctx = NULL;
        return -1;
    }

    nbl_rt_log("initialized: guest=%s library_paths=%s", g_guest_path,
               g_lib_paths);
    return 0;
}

bool nbl_rt_ensure(void)
{
    int st = __atomic_load_n(&g_init_state, __ATOMIC_ACQUIRE);
    if (st != 0)
        return st > 0;
    pthread_mutex_lock(&g_init_mu);
    if (g_init_state == 0)
        g_init_state = (init_locked() == 0) ? 1 : -1;
    st = g_init_state;
    pthread_mutex_unlock(&g_init_mu);
    return st > 0;
}

void nbl_rt_shutdown(void)
{
    pthread_mutex_lock(&g_init_mu);
    pthread_mutex_lock(&g_cb_mu);
    free_cb_list_locked();
    pthread_mutex_unlock(&g_cb_mu);
    if (g_ctx != NULL) {
        if (g_lib_handle != NULL)
            (void)weft_dlclose(g_ctx, g_lib_handle);
        (void)weft_unload(g_ctx);
    }
    g_ctx = NULL;
    g_lib_handle = NULL;
    g_init_state = 0;
    pthread_mutex_unlock(&g_init_mu);
}

/* ------------------------------------------------------------------ */
/* symbol stubs                                                        */
/* ------------------------------------------------------------------ */

void *nbl_rt_resolve(const char *name, const char *nbl_signature)
{
    void *stub;
    const char *err;

    if (name == NULL || nbl_signature == NULL)
        return NULL;
    if (!nbl_rt_ensure())
        return NULL;
    pthread_mutex_lock(&g_resolve_mu);
    stub = weft_dlsym_with_signature(g_ctx, g_lib_handle, name,
                                     nbl_signature);
    if (stub == NULL) {
        err = weft_dlerror(g_ctx);
        nbl_rt_error("dlsym_with_signature(%s, %s) failed: %s", name,
                     nbl_signature, err ? err : "(no error)");
    }
    pthread_mutex_unlock(&g_resolve_mu);
    return stub;
}

/* ------------------------------------------------------------------ */
/* callback registration                                               */
/* ------------------------------------------------------------------ */

int nbl_rt_register_cb(void *fn_ptr, uint32_t proto_id, const char *sig)
{
    rt_cb_entry *e;
    char name[96];
    int rc;
    const char *err;

    if (fn_ptr == NULL || sig == NULL)
        return 0;
    if (!nbl_rt_ensure())
        return -1;

    pthread_mutex_lock(&g_cb_mu);
    for (e = g_cb_head; e != NULL; e = e->next) {
        if (e->fn_ptr == fn_ptr) {
            uint32_t old_proto = e->proto_id;
            char *old_sig = strdup(e->sig);
            if (old_proto == proto_id && strcmp(e->sig, sig) == 0) {
                free(old_sig);
                pthread_mutex_unlock(&g_cb_mu);
                return 0;
            }
            pthread_mutex_unlock(&g_cb_mu);
            nbl_rt_error("callback pointer %p reused with different proto/sig "
                         "(old proto=%u sig=%s new proto=%u sig=%s)",
                         fn_ptr, old_proto, old_sig ? old_sig : "(null)",
                         proto_id, sig);
            free(old_sig);
            return -1;
        }
    }

    e = (rt_cb_entry *)calloc(1, sizeof(*e));
    if (e == NULL) {
        pthread_mutex_unlock(&g_cb_mu);
        return -1;
    }
    snprintf(name, sizeof(name), "nblcb_%08x_%llx", proto_id,
             (unsigned long long)(uintptr_t)fn_ptr);
    e->fn_ptr = fn_ptr;
    e->proto_id = proto_id;
    e->name = strdup(name);
    e->sig = strdup(sig);
    if (e->name == NULL || e->sig == NULL) {
        free(e->name);
        free(e->sig);
        free(e);
        pthread_mutex_unlock(&g_cb_mu);
        return -1;
    }

    rc = weft_register_hostfunc(g_ctx, fn_ptr, e->name, sig);
    if (rc != WEFT_OK) {
        err = weft_dlerror(g_ctx);
        nbl_rt_error("register_hostfunc(%p, %s, %s) failed (%d): %s", fn_ptr,
                     e->name, sig, rc, err ? err : "(no error)");
        free(e->name);
        free(e->sig);
        free(e);
        pthread_mutex_unlock(&g_cb_mu);
        return -1;
    }
    e->next = g_cb_head;
    g_cb_head = e;
    pthread_mutex_unlock(&g_cb_mu);
    nbl_rt_log("registered callback %p proto=%u sig=%s", fn_ptr, proto_id, sig);
    return 0;
}

int nbl_rt_unregister_cb(void *fn_ptr)
{
    rt_cb_entry **pp;
    rt_cb_entry *e = NULL;
    int rc;
    const char *err;

    if (fn_ptr == NULL)
        return -1;
    if (!nbl_rt_ensure())
        return -1;
    pthread_mutex_lock(&g_cb_mu);
    for (pp = &g_cb_head; *pp != NULL; pp = &(*pp)->next) {
        if ((*pp)->fn_ptr == fn_ptr) {
            e = *pp;
            *pp = e->next;
            break;
        }
    }
    if (e == NULL) {
        pthread_mutex_unlock(&g_cb_mu);
        nbl_rt_error("unregister_cb(%p): not registered", fn_ptr);
        return -1;
    }
    rc = weft_unregister_hostfunc(g_ctx, fn_ptr, e->name);
    if (rc != WEFT_OK) {
        err = weft_dlerror(g_ctx);
        nbl_rt_error("unregister_hostfunc(%p, %s) failed (%d): %s", fn_ptr,
                     e->name, rc, err ? err : "(no error)");
        /* Keep the local record so a later unregister can retry. */
        e->next = g_cb_head;
        g_cb_head = e;
        pthread_mutex_unlock(&g_cb_mu);
        return -1;
    }
    free(e->name);
    free(e->sig);
    free(e);
    pthread_mutex_unlock(&g_cb_mu);
    return 0;
}
