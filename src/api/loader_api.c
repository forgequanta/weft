#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "loader/dl_api.h"
#include "loader/dl_elf.h"
#include "runtime/weft_runtime.h"
#include "api/signature_api.h"

#include <dlfcn.h>
#include <link.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

/*
 * Public loader API integration (task 5.6).
 *
 * Implements weft_dlopen/weft_dlclose/weft_dlsym/weft_dlinfo on top of the
 * process-wide engine stored in weft_ctx and forwards errors through the
 * shared per-context dl_api error storage (weft_dlerror lives in error.c).
 *
 * Link model: libweft.so does not link libweft-engine.so directly. Engine
 * entry points are weak references here; if they are unresolved (NULL) the
 * module attempts to dlopen libweft-engine.so next to libweft.so ($ORIGIN)
 * or from the normal library search path and resolves the symbols with
 * dlsym. Nothing depends on the current working directory.
 */

extern void *weft_engine_dlopen(weft_engine *e, const char *path, int mode)
    __attribute__((weak));
extern void *weft_engine_dlsym(weft_engine *e, void *handle, const char *name)
    __attribute__((weak));
extern int weft_engine_dlclose(weft_engine *e, void *handle)
    __attribute__((weak));
extern int weft_engine_dlinfo(weft_engine *e, void *handle, int req, void *arg)
    __attribute__((weak));
extern const char *weft_engine_dlerror(weft_engine *e)
    __attribute__((weak));
extern int weft_engine_call(weft_engine *e, void *entry, weft_guest_regs *regs)
    __attribute__((weak));

typedef void *(*loader_engine_dlopen_fn)(weft_engine *, const char *, int);
typedef void *(*loader_engine_dlsym_fn)(weft_engine *, void *, const char *);
typedef int (*loader_engine_dlclose_fn)(weft_engine *, void *);
typedef int (*loader_engine_dlinfo_fn)(weft_engine *, void *, int, void *);
typedef const char *(*loader_engine_dlerror_fn)(weft_engine *);
typedef int (*loader_engine_call_fn)(weft_engine *, void *, weft_guest_regs *);

typedef struct loader_engine_fns {
    loader_engine_dlopen_fn dlopen;
    loader_engine_dlsym_fn dlsym;
    loader_engine_dlclose_fn dlclose;
    loader_engine_dlinfo_fn dlinfo;
    loader_engine_dlerror_fn dlerror;
    loader_engine_call_fn call;
} loader_engine_fns;

static pthread_mutex_t g_engine_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_engine_resolved = 0;
static void *g_engine_dl_handle = NULL;
static loader_engine_fns g_engine_fns;
static const char g_origin_anchor;

static void engine_bind_missing(void *dl_handle)
{
    void *sym = NULL;

    if (!g_engine_fns.dlopen && dl_handle) {
        sym = dlsym(dl_handle, "weft_engine_dlopen");
        if (sym)
            g_engine_fns.dlopen = (loader_engine_dlopen_fn)sym;
    }
    if (!g_engine_fns.dlsym && dl_handle) {
        sym = dlsym(dl_handle, "weft_engine_dlsym");
        if (sym)
            g_engine_fns.dlsym = (loader_engine_dlsym_fn)sym;
    }
    if (!g_engine_fns.dlclose && dl_handle) {
        sym = dlsym(dl_handle, "weft_engine_dlclose");
        if (sym)
            g_engine_fns.dlclose = (loader_engine_dlclose_fn)sym;
    }
    if (!g_engine_fns.dlinfo && dl_handle) {
        sym = dlsym(dl_handle, "weft_engine_dlinfo");
        if (sym)
            g_engine_fns.dlinfo = (loader_engine_dlinfo_fn)sym;
    }
    if (!g_engine_fns.dlerror && dl_handle) {
        sym = dlsym(dl_handle, "weft_engine_dlerror");
        if (sym)
            g_engine_fns.dlerror = (loader_engine_dlerror_fn)sym;
    }
    if (!g_engine_fns.call && dl_handle) {
        sym = dlsym(dl_handle, "weft_engine_call");
        if (sym)
            g_engine_fns.call = (loader_engine_call_fn)sym;
    }
}

static void engine_resolve_locked(void)
{
    Dl_info info;
    char path[4096];
    void *h = NULL;

    if (g_engine_resolved)
        return;
    g_engine_resolved = 1;

    memset(&g_engine_fns, 0, sizeof(g_engine_fns));
    if (weft_engine_dlopen)
        g_engine_fns.dlopen = weft_engine_dlopen;
    if (weft_engine_dlsym)
        g_engine_fns.dlsym = weft_engine_dlsym;
    if (weft_engine_dlclose)
        g_engine_fns.dlclose = weft_engine_dlclose;
    if (weft_engine_dlinfo)
        g_engine_fns.dlinfo = weft_engine_dlinfo;
    if (weft_engine_dlerror)
        g_engine_fns.dlerror = weft_engine_dlerror;
    if (weft_engine_call)
        g_engine_fns.call = weft_engine_call;

    if (g_engine_fns.dlopen && g_engine_fns.dlsym &&
        g_engine_fns.dlclose && g_engine_fns.dlinfo &&
        g_engine_fns.dlerror && g_engine_fns.call)
        return;

    /* Resolve the engine library relative to this shared object. */
    memset(&info, 0, sizeof(info));
    if (dladdr((const void *)&g_origin_anchor, &info) && info.dli_fname) {
        const char *slash = strrchr(info.dli_fname, '/');
        if (slash) {
            size_t dlen = (size_t)(slash - info.dli_fname);
            int n = snprintf(path, sizeof(path), "%.*s/libweft-engine.so",
                             (int)dlen, info.dli_fname);
            if (n > 0 && (size_t)n < sizeof(path))
                h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
        }
    }
    if (!h)
        h = dlopen("libweft-engine.so", RTLD_NOW | RTLD_LOCAL);
    if (h) {
        g_engine_dl_handle = h;
        engine_bind_missing(h);
    }
}

static void engine_get_fns(loader_engine_fns *out)
{
    pthread_mutex_lock(&g_engine_lock);
    engine_resolve_locked();
    *out = g_engine_fns;
    pthread_mutex_unlock(&g_engine_lock);
}

/* ------------------------------------------------------------------------- */
/* Per-context loader state and liveness tracking                            */
/* ------------------------------------------------------------------------- */

static char g_ctx_sentinel_storage;
static char g_global_pseudo_storage;

typedef struct loader_handle_rec {
    void *handle;
    unsigned refs;
} loader_handle_rec;

typedef struct loader_ctx_state {
    weft_ctx *ctx;
    uint64_t generation;
    int ops_installed;
    unsigned pseudo_refs;
    loader_handle_rec *handles;
    size_t handle_count;
    size_t handle_cap;
    struct loader_ctx_state *next;
} loader_ctx_state;

static pthread_mutex_t g_loader_lock;
static pthread_once_t g_loader_lock_once = PTHREAD_ONCE_INIT;
static loader_ctx_state *g_ctx_states = NULL;

static void loader_lock_init(void)
{
    pthread_mutexattr_t attr;

    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&g_loader_lock, &attr);
    pthread_mutexattr_destroy(&attr);
}

static void loader_lock(void)
{
    pthread_once(&g_loader_lock_once, loader_lock_init);
    pthread_mutex_lock(&g_loader_lock);
}

static void loader_unlock(void)
{
    pthread_mutex_unlock(&g_loader_lock);
}

static int loader_sig_engine_call(weft_ctx *w, void *entry,
                                  weft_guest_regs *regs,
                                  unsigned char x87_ret[16], void *user);
static int loader_sig_dlsym(weft_ctx *w, void *handle, const char *name,
                            void **out_entry, void *user);
static int loader_dlapi_dlinfo_hook(const weft_ctx *ctx, void *handle,
                                    int request, void *arg, void *user);
static int loader_dlapi_dlsym_hook(const weft_ctx *ctx, void *handle,
                                   const char *symbol, void **out,
                                   void *user);

static const char *detail_or_default(const char *detail)
{
    return (detail && detail[0]) ? detail : "unknown error";
}

static int handle_is_pseudo(const void *handle)
{
    return handle == (const void *)&g_global_pseudo_storage;
}

static loader_ctx_state *state_find_locked(weft_ctx *w)
{
    loader_ctx_state *st;

    for (st = g_ctx_states; st; st = st->next) {
        if (st->ctx == w)
            return st;
    }
    return NULL;
}

static void state_reset_for_cycle(loader_ctx_state *st, uint64_t generation)
{
    st->generation = generation;
    st->ops_installed = 0;
    st->pseudo_refs = 0;
    st->handle_count = 0;
    /* keep the allocated handle array for reuse */
}

static int install_ctx_ops_locked(weft_ctx *w, loader_ctx_state *st)
{
    weft_dlapi_ops dlops;
    weft_api_signature_ops sigops;
    int rc;

    memset(&dlops, 0, sizeof(dlops));
    dlops.dlinfo = loader_dlapi_dlinfo_hook;
    dlops.dlsym = loader_dlapi_dlsym_hook;
    dlops.user = st;
    rc = weft_dlapi_set_ops(w, &dlops);
    if (rc != WEFT_OK) {
        weft_dlapi_error_set(w,
                             "weft loader: failed to install dl_api hooks (%d)",
                             rc);
        return rc;
    }

    memset(&sigops, 0, sizeof(sigops));
    sigops.engine_call = loader_sig_engine_call;
    sigops.dlsym = loader_sig_dlsym;
    /* alloc_sret/free_sret stay unset: signature_api falls back to host
     * heap, which is sufficient until the guest allocator is wired in 3.8. */
    sigops.user = st;
    rc = weft_api_signature_set_ops(w, &sigops);
    if (rc != WEFT_OK) {
        weft_dlapi_error_set(
            w, "weft loader: failed to install signature hooks (%d)", rc);
        return rc;
    }
    st->ops_installed = 1;
    return WEFT_OK;
}

static int prepare_ctx_locked(weft_ctx *w, const char *op,
                              loader_ctx_state **out)
{
    loader_ctx_state *st;
    uintptr_t addr = (uintptr_t)w;
    int rc;

    *out = NULL;
    if (!w) {
        weft_error_set(NULL, "%s: context is NULL", op);
        return WEFT_ERR_INVALID;
    }
    if (addr < 0x1000u || (addr & (sizeof(void *) - 1u)) != 0) {
        weft_error_set(NULL, "%s: invalid context pointer %p", op, (void *)w);
        return WEFT_ERR_INVALID;
    }
    if (!weft_ctx_is_live(w)) {
        /* Key the error by the stale handle value (never dereferenced) so
         * weft_dlerror(stale) can report the failure as documented. */
        weft_error_set(w, "%s: context %p is unloaded or invalid", op,
                       (void *)w);
        return WEFT_ERR_NOT_INIT;
    }

    st = state_find_locked(w);
    if (st) {
        int vrc = weft_dlapi_validate_handle(w, &g_ctx_sentinel_storage, NULL,
                                             0);
        if (vrc == WEFT_OK) {
            /* Sentinel is present: same live context generation. */
        } else {
            /* Sentinel disappeared: either the context was unloaded or the
             * allocator recycled this address for a new weft_load(). */
            uint64_t gen = w->generation;
            if (gen != st->generation) {
                state_reset_for_cycle(st, gen);
                rc = weft_dlapi_register_handle(w, &g_ctx_sentinel_storage);
                if (rc != WEFT_OK) {
                    weft_dlapi_error_set(
                        w, "%s: out of memory registering context", op);
                    return rc;
                }
                if (!w->engine || !w->core) {
                    weft_dlapi_unregister_handle(w, &g_ctx_sentinel_storage);
                    weft_dlapi_error_set(
                        w, "%s: context %p is not initialized", op, (void *)w);
                    return WEFT_ERR_NOT_INIT;
                }
            } else {
                weft_dlapi_error_set(
                    w,
                    "%s: context %p is not initialized or already unloaded",
                    op, (void *)w);
                return WEFT_ERR_NOT_INIT;
            }
        }
    } else {
        st = (loader_ctx_state *)calloc(1, sizeof(*st));
        if (!st) {
            weft_dlapi_error_set(w, "%s: out of memory", op);
            return WEFT_ERR_NOMEM;
        }
        rc = weft_dlapi_register_handle(w, &g_ctx_sentinel_storage);
        if (rc != WEFT_OK) {
            free(st);
            weft_dlapi_error_set(w, "%s: out of memory registering context",
                                 op);
            return rc;
        }
        if (!w->engine || !w->core) {
            weft_dlapi_unregister_handle(w, &g_ctx_sentinel_storage);
            free(st);
            weft_dlapi_error_set(w, "%s: context %p is not initialized", op,
                                 (void *)w);
            return WEFT_ERR_NOT_INIT;
        }
        st->ctx = w;
        st->generation = w->generation;
        st->next = g_ctx_states;
        g_ctx_states = st;
    }

    if (!st->ops_installed) {
        rc = install_ctx_ops_locked(w, st);
        if (rc != WEFT_OK)
            return rc;
    }
    *out = st;
    return WEFT_OK;
}

static int state_handle_add_locked(loader_ctx_state *st, void *handle)
{
    size_t i;

    for (i = 0; i < st->handle_count; i++) {
        if (st->handles[i].handle == handle) {
            st->handles[i].refs++;
            return WEFT_OK;
        }
    }
    if (st->handle_count == st->handle_cap) {
        size_t new_cap = st->handle_cap ? st->handle_cap * 2 : 8;
        loader_handle_rec *n = (loader_handle_rec *)realloc(
            st->handles, new_cap * sizeof(*n));
        if (!n)
            return WEFT_ERR_NOMEM;
        st->handles = n;
        st->handle_cap = new_cap;
    }
    st->handles[st->handle_count].handle = handle;
    st->handles[st->handle_count].refs = 1;
    st->handle_count++;
    return WEFT_OK;
}

/* Returns remaining refs after release, or 0 if not found. */
static unsigned state_handle_release_locked(loader_ctx_state *st, void *handle)
{
    size_t i;

    for (i = 0; i < st->handle_count; i++) {
        if (st->handles[i].handle == handle) {
            if (st->handles[i].refs > 1) {
                st->handles[i].refs--;
                return st->handles[i].refs;
            }
            st->handles[i] = st->handles[st->handle_count - 1];
            st->handle_count--;
            return 0;
        }
    }
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Engine hook wrappers                                                      */
/* ------------------------------------------------------------------------- */

static int loader_sig_engine_call(weft_ctx *w, void *entry,
                                  weft_guest_regs *regs,
                                  unsigned char x87_ret[16], void *user)
{
    loader_engine_fns fns;
    weft_engine *e;
    int rc;
    int guard_rc;

    (void)user;
    if (x87_ret)
        memset(x87_ret, 0, 16);
    if (!w || !entry || !regs) {
        if (w)
            weft_dlapi_error_set(w,
                                 "weft_engine_call: invalid argument (%s)",
                                 !w ? "context NULL"
                                    : (!entry ? "entry NULL" : "regs NULL"));
        return WEFT_ERR_INVALID;
    }
    e = w->engine;
    if (!e) {
        weft_dlapi_error_set(w, "weft_engine_call: engine is not initialized");
        return WEFT_ERR_NOT_INIT;
    }
    engine_get_fns(&fns);
    if (!fns.call) {
        weft_dlapi_error_set(w,
                             "weft_engine_call: engine call API unavailable");
        return WEFT_ERR_NOT_INIT;
    }
    guard_rc = weft_runtime_call_enter(w);
    if (guard_rc != WEFT_OK)
        return guard_rc;
    rc = fns.call(e, entry, regs);
    weft_runtime_call_leave(w);
    if (rc != WEFT_OK) {
        const char *detail = fns.dlerror ? fns.dlerror(e) : NULL;
        weft_dlapi_error_set(w, "weft_engine_call: failed (%d): %s", rc,
                             detail_or_default(detail));
    }
    /* The current engine_call ABI does not expose the x87 return register;
     * x87_ret stays zeroed until 3.8 wires the extended return path. */
    return rc;
}

static int resolve_symbol_for_ctx(weft_ctx *w, void *handle, const char *name,
                                  void **out)
{
    loader_engine_fns fns;
    weft_engine *e;
    void *normalized = handle;
    void *result;

    if (out)
        *out = NULL;
    if (!w || !name || !name[0]) {
        if (w)
            weft_dlapi_error_set(
                w, "weft_dlsym: %s",
                !w ? "context is NULL" : "symbol name is NULL or empty");
        return WEFT_ERR_INVALID;
    }
    if (handle_is_pseudo(handle))
        normalized = NULL;
    else if (handle == RTLD_NEXT) {
        weft_dlapi_error_set(
            w, "weft_dlsym: RTLD_NEXT is unsupported without a caller link map");
        return WEFT_ERR_UNSUPPORTED;
    } else if (handle != NULL && handle != RTLD_DEFAULT) {
        char errbuf[160];
        int vrc = weft_dlapi_validate_handle(w, handle, errbuf,
                                             sizeof(errbuf));
        if (vrc != WEFT_OK) {
            weft_dlapi_error_set(w,
                                 "weft_dlsym: unknown or closed handle %p",
                                 handle);
            return vrc;
        }
    }

    e = w->engine;
    if (!e) {
        weft_dlapi_error_set(w, "weft_dlsym: engine is not initialized");
        return WEFT_ERR_NOT_INIT;
    }
    engine_get_fns(&fns);
    if (!fns.dlsym) {
        weft_dlapi_error_set(w,
                             "weft_dlsym: engine dlsym API unavailable");
        return WEFT_ERR_NOT_INIT;
    }
    result = fns.dlsym(e, normalized, name);
    if (!result) {
        const char *detail = fns.dlerror ? fns.dlerror(e) : NULL;
        weft_dlapi_error_set(
            w, "weft_dlsym: symbol '%s' not found in handle %p: %s", name,
            normalized, detail_or_default(detail));
        return WEFT_ERR_NOT_FOUND;
    }
    if (out)
        *out = result;
    return WEFT_OK;
}

static int loader_sig_dlsym(weft_ctx *w, void *handle, const char *name,
                            void **out_entry, void *user)
{
    (void)user;
    return resolve_symbol_for_ctx(w, handle, name, out_entry);
}

static int loader_dlapi_dlinfo_hook(const weft_ctx *ctx, void *handle,
                                    int request, void *arg, void *user)
{
    loader_engine_fns fns;
    weft_ctx *w = (weft_ctx *)ctx;
    weft_engine *e;
    int rc;

    (void)user;
    if (!w) {
        weft_dlapi_error_set(NULL, "weft_dlinfo: context is NULL");
        return WEFT_ERR_INVALID;
    }
    e = w->engine;
    if (!e) {
        weft_dlapi_error_set(w, "weft_dlinfo: engine is not initialized");
        return WEFT_ERR_NOT_INIT;
    }
    engine_get_fns(&fns);
    if (!fns.dlinfo) {
        weft_dlapi_error_set(w, "weft_dlinfo: engine dlinfo API unavailable");
        return WEFT_ERR_NOT_INIT;
    }
    rc = fns.dlinfo(e, handle, request, arg);
    if (rc != WEFT_OK) {
        const char *detail = fns.dlerror ? fns.dlerror(e) : NULL;
        weft_dlapi_set_dlinfo_error(w, handle, request,
                                    detail_or_default(detail));
        return rc;
    }
    return WEFT_OK;
}

static int loader_dlapi_dlsym_hook(const weft_ctx *ctx, void *handle,
                                   const char *symbol, void **out,
                                   void *user)
{
    weft_ctx *w = (weft_ctx *)ctx;
    void *result = NULL;
    int rc;

    (void)user;
    rc = resolve_symbol_for_ctx(w, handle, symbol, &result);
    if (rc != WEFT_OK)
        return rc;
    if (!result) {
        weft_dlapi_set_dlsym_error(ctx, handle, symbol);
        return WEFT_ERR_NOT_FOUND;
    }
    if (out)
        *out = result;
    return WEFT_OK;
}

/* ------------------------------------------------------------------------- */
/* IFUNC eager-binding fixup                                                 */
/* ------------------------------------------------------------------------- */

/*
 * box64's eager relocation path stores the STT_GNU_IFUNC resolver address in
 * GOT/PLT slots instead of invoking the resolver (the lazy PltResolver path
 * does invoke it). After a successful engine dlopen, resolve any IFUNC
 * resolvers in the loaded link-map chain via weft_engine_call and patch the
 * affected relocation slots to the implementation address. This keeps
 * RTLD_NOW eager binding intact and avoids relying on the lazy resolver.
 */

#define LOADER_MAX_IFUNCS 64u
#define LOADER_MAX_LINKMAPS 32u

typedef struct loader_ifunc_rec {
    char name[256];
    uint64_t resolver;
    uint64_t impl;
} loader_ifunc_rec;

typedef struct loader_ifunc_collect {
    loader_ifunc_rec *recs;
    size_t count;
    uintptr_t base;
} loader_ifunc_collect;

static void ifunc_collect_cb(const char *name, uint64_t st_value, void *user)
{
    loader_ifunc_collect *c = (loader_ifunc_collect *)user;
    size_t i;

    if (!name || !name[0] || c->count >= LOADER_MAX_IFUNCS)
        return;
    for (i = 0; i < c->count; i++) {
        if (strcmp(c->recs[i].name, name) == 0)
            return;
    }
    snprintf(c->recs[c->count].name, sizeof(c->recs[c->count].name), "%s",
             name);
    c->recs[c->count].resolver = (uint64_t)c->base + st_value;
    c->recs[c->count].impl = 0;
    c->count++;
}

static int page_protection(uintptr_t addr, int *out_prot)
{
    FILE *f;
    char *line = NULL;
    size_t cap = 0;
    int found = 0;

    f = fopen("/proc/self/maps", "r");
    if (!f)
        return 0;
    while (getline(&line, &cap, f) > 0) {
        unsigned long start = 0, end = 0;
        char perms[8] = {0};
        if (sscanf(line, "%lx-%lx %7s", &start, &end, perms) != 3)
            continue;
        if (addr >= (uintptr_t)start && addr < (uintptr_t)end) {
            int prot = 0;
            if (perms[0] == 'r')
                prot |= PROT_READ;
            if (perms[1] == 'w')
                prot |= PROT_WRITE;
            if (perms[2] == 'x')
                prot |= PROT_EXEC;
            *out_prot = prot;
            found = 1;
            break;
        }
    }
    free(line);
    fclose(f);
    return found;
}

static int write_guest_u64(uintptr_t addr, uint64_t value)
{
    int prot = 0;
    long page_size = sysconf(_SC_PAGESIZE);
    uintptr_t page;
    int changed = 0;

    if (page_size <= 0)
        page_size = 4096;
    if (addr == 0 || !page_protection(addr, &prot))
        return 0;
    page = addr & ~((uintptr_t)page_size - 1u);
    if (!(prot & PROT_WRITE)) {
        if (mprotect((void *)page, (size_t)page_size, prot | PROT_WRITE) != 0)
            return 0;
        changed = 1;
    }
    memcpy((void *)addr, &value, sizeof(value));
    if (changed)
        (void)mprotect((void *)page, (size_t)page_size, prot);
    return 1;
}

typedef struct loader_ifunc_patch {
    loader_ifunc_rec *recs;
    size_t count;
    uintptr_t base;
} loader_ifunc_patch;

static void ifunc_patch_cb(const char *name, uint64_t r_offset,
                           int64_t addend, int reloc_type, void *user)
{
    loader_ifunc_patch *p = (loader_ifunc_patch *)user;
    size_t i;
    uintptr_t slot;
    uint64_t cur = 0;
    uint64_t want_old;
    uint64_t want_new;
    int prot = 0;

    (void)reloc_type;
    if (!name || !p->base)
        return;
    for (i = 0; i < p->count; i++) {
        if (strcmp(p->recs[i].name, name) == 0)
            break;
    }
    if (i == p->count || p->recs[i].impl == 0)
        return;
    slot = p->base + (uintptr_t)r_offset;
    if (!page_protection(slot, &prot))
        return;
    memcpy(&cur, (const void *)slot, sizeof(cur));
    want_old = p->recs[i].resolver + (uint64_t)addend;
    want_new = p->recs[i].impl + (uint64_t)addend;
    if (cur == want_new || cur != want_old)
        return;
    (void)write_guest_u64(slot, want_new);
}

static void fixup_ifunc_slots(weft_ctx *w, weft_engine *e, void *handle,
                              const loader_engine_fns *fns)
{
    const char *names[LOADER_MAX_LINKMAPS];
    uintptr_t bases[LOADER_MAX_LINKMAPS];
    loader_ifunc_rec recs[LOADER_MAX_IFUNCS];
    size_t nmaps = 0;
    size_t nrecs = 0;
    size_t i;
    struct link_map *lm = NULL;

    if (!e || !handle || !fns || !fns->dlinfo || !fns->call)
        return;
    if (fns->dlinfo(e, handle, RTLD_DI_LINKMAP, &lm) != WEFT_OK || !lm)
        return;
    while (lm && nmaps < LOADER_MAX_LINKMAPS) {
        names[nmaps] = lm->l_name;
        bases[nmaps] = (uintptr_t)lm->l_addr;
        nmaps++;
        lm = lm->l_next;
    }
    if (nmaps == 0)
        return;

    memset(recs, 0, sizeof(recs));
    for (i = 0; i < nmaps; i++) {
        loader_ifunc_collect c;
        if (!names[i] || !names[i][0] || !bases[i])
            continue;
        c.recs = recs;
        c.count = nrecs;
        c.base = bases[i];
        weft_loader_elf_visit_ifuncs(names[i], ifunc_collect_cb, &c);
        nrecs = c.count;
    }
    if (nrecs == 0)
        return;

    for (i = 0; i < nrecs; i++) {
        weft_guest_regs regs;
        int rc;
        memset(&regs, 0, sizeof(regs));
        regs.rflags = 0x202;
        if (w && weft_runtime_call_enter(w) != WEFT_OK)
            break;
        rc = fns->call(e, (void *)(uintptr_t)recs[i].resolver, &regs);
        if (w)
            weft_runtime_call_leave(w);
        if (rc == WEFT_OK && regs.rax != 0)
            recs[i].impl = regs.rax;
    }

    for (i = 0; i < nmaps; i++) {
        loader_ifunc_patch p;
        if (!names[i] || !names[i][0] || !bases[i])
            continue;
        p.recs = recs;
        p.count = nrecs;
        p.base = bases[i];
        weft_loader_elf_visit_reloc_slots(names[i], ifunc_patch_cb, &p);
    }
}

/* ------------------------------------------------------------------------- */
/* Public API                                                                */
/* ------------------------------------------------------------------------- */

void *weft_dlopen(weft_ctx *w, const char *path, int flags)
{
    loader_ctx_state *st = NULL;
    loader_engine_fns fns;
    weft_engine *e;
    void *handle;
    int rc;

    loader_lock();
    rc = prepare_ctx_locked(w, "weft_dlopen", &st);
    if (rc != WEFT_OK) {
        loader_unlock();
        return NULL;
    }
    weft_dlapi_error_clear(w);
    e = w->engine;

    if (!path || path[0] == '\0') {
        engine_get_fns(&fns);
        if (!fns.dlopen && !fns.dlsym) {
            weft_dlapi_error_set(
                w, "weft_dlopen: engine API unavailable for global handle");
            loader_unlock();
            return NULL;
        }
        if (st->pseudo_refs == 0) {
            rc = weft_dlapi_register_handle(w, &g_global_pseudo_storage);
            if (rc != WEFT_OK) {
                weft_dlapi_error_set(
                    w, "weft_dlopen: out of memory registering global handle");
                loader_unlock();
                return NULL;
            }
        }
        st->pseudo_refs++;
        weft_dlapi_error_clear(w);
        loader_unlock();
        return (void *)&g_global_pseudo_storage;
    }

    engine_get_fns(&fns);
    if (!fns.dlopen) {
        weft_dlapi_error_set(w,
                             "weft_dlopen: engine dlopen API unavailable");
        loader_unlock();
        return NULL;
    }
    {
        int graph_ifunc = weft_loader_elf_graph_has_ifunc(
            path, w->config.library_paths);
        int eager = (flags & RTLD_NOW) != 0 ||
                    weft_loader_elf_has_bind_now(path);
        handle = fns.dlopen(e, path, flags);
        if (handle && graph_ifunc && eager)
            fixup_ifunc_slots(w, e, handle, &fns);
    }
    if (!handle) {
        const char *detail = fns.dlerror ? fns.dlerror(e) : NULL;
        char versions[512];
        if (weft_loader_elf_required_versions(path, versions,
                                              sizeof(versions))) {
            weft_dlapi_error_set(
                w,
                "weft_dlopen: failed to load library '%s': %s "
                "(required symbol versions: %s)",
                path, detail_or_default(detail), versions);
        } else {
            weft_dlapi_set_dlopen_error(w, path, detail_or_default(detail));
        }
        loader_unlock();
        return NULL;
    }

    rc = state_handle_add_locked(st, handle);
    if (rc == WEFT_OK) {
        /* Ensure the handle is present in the dl_api registry (idempotent for
         * repeated dlopen of the same handle). */
        rc = weft_dlapi_register_handle(w, handle);
    }
    if (rc != WEFT_OK) {
        (void)state_handle_release_locked(st, handle);
        if (fns.dlclose)
            (void)fns.dlclose(e, handle);
        weft_dlapi_error_set(w,
                             "weft_dlopen: out of memory registering handle %p",
                             handle);
        loader_unlock();
        return NULL;
    }
    weft_dlapi_error_clear(w);
    loader_unlock();
    return handle;
}

int weft_dlclose(weft_ctx *w, void *handle)
{
    loader_ctx_state *st = NULL;
    loader_engine_fns fns;
    weft_engine *e;
    int rc;

    loader_lock();
    rc = prepare_ctx_locked(w, "weft_dlclose", &st);
    if (rc != WEFT_OK) {
        loader_unlock();
        return rc;
    }
    weft_dlapi_error_clear(w);

    if (!handle) {
        weft_dlapi_error_set(w, "weft_dlclose: handle is NULL");
        loader_unlock();
        return WEFT_ERR_INVALID;
    }
    if (handle_is_pseudo(handle)) {
        if (st->pseudo_refs == 0) {
            weft_dlapi_error_set(
                w, "weft_dlclose: unknown or already closed global handle %p",
                handle);
            loader_unlock();
            return WEFT_ERR_NOT_FOUND;
        }
        st->pseudo_refs--;
        if (st->pseudo_refs == 0)
            weft_dlapi_unregister_handle(w, &g_global_pseudo_storage);
        weft_dlapi_error_clear(w);
        loader_unlock();
        return WEFT_OK;
    }

    rc = weft_dlapi_validate_handle(w, handle, NULL, 0);
    if (rc != WEFT_OK) {
        weft_dlapi_error_set(w,
                             "weft_dlclose: unknown or already closed handle %p",
                             handle);
        loader_unlock();
        return rc;
    }

    e = w->engine;
    engine_get_fns(&fns);
    if (!fns.dlclose) {
        weft_dlapi_error_set(w,
                             "weft_dlclose: engine dlclose API unavailable");
        loader_unlock();
        return WEFT_ERR_NOT_INIT;
    }
    rc = fns.dlclose(e, handle);
    if (rc != WEFT_OK) {
        const char *detail = fns.dlerror ? fns.dlerror(e) : NULL;
        weft_dlapi_error_set(
            w, "weft_dlclose: failed to close handle %p: %s", handle,
            detail_or_default(detail));
        loader_unlock();
        return rc;
    }

    {
        unsigned remaining = state_handle_release_locked(st, handle);
        if (remaining == 0)
            weft_dlapi_unregister_handle(w, handle);
    }
    /* Stubs for code in the closed library must fail safely if called again. */
    weft_api_signature_invalidate_stubs(w);
    weft_dlapi_error_clear(w);
    loader_unlock();
    return WEFT_OK;
}

void *weft_dlsym(weft_ctx *w, void *handle, const char *name)
{
    loader_ctx_state *st = NULL;
    void *result = NULL;
    int rc;

    loader_lock();
    rc = prepare_ctx_locked(w, "weft_dlsym", &st);
    if (rc != WEFT_OK) {
        loader_unlock();
        return NULL;
    }
    (void)st;
    if (!name || !name[0]) {
        weft_dlapi_error_clear(w);
        weft_dlapi_error_set(w, "weft_dlsym: symbol name is NULL or empty");
        loader_unlock();
        return NULL;
    }
    if (handle_is_pseudo(handle)) {
        if (st->pseudo_refs == 0) {
            weft_dlapi_error_set(w, "weft_dlsym: global handle is closed");
            loader_unlock();
            return NULL;
        }
        rc = resolve_symbol_for_ctx(w, NULL, name, &result);
    } else if (handle == NULL || handle == RTLD_DEFAULT) {
        rc = resolve_symbol_for_ctx(w, NULL, name, &result);
    } else if (handle == RTLD_NEXT) {
        rc = resolve_symbol_for_ctx(w, handle, name, &result);
    } else {
        rc = weft_dlapi_validate_handle(w, handle, NULL, 0);
        if (rc != WEFT_OK) {
            weft_dlapi_error_clear(w);
            weft_dlapi_error_set(w, "weft_dlsym: unknown or closed handle %p",
                                 handle);
            loader_unlock();
            return NULL;
        }
        rc = resolve_symbol_for_ctx(w, handle, name, &result);
    }
    if (rc == WEFT_OK)
        weft_dlapi_error_clear(w);
    loader_unlock();
    return rc == WEFT_OK ? result : NULL;
}

int weft_dlinfo(weft_ctx *w, void *handle, int request, void *arg)
{
    loader_ctx_state *st = NULL;
    int rc;

    loader_lock();
    rc = prepare_ctx_locked(w, "weft_dlinfo", &st);
    if (rc != WEFT_OK) {
        loader_unlock();
        return rc;
    }
    (void)st;
    if (handle_is_pseudo(handle)) {
        if (st->pseudo_refs == 0) {
            weft_dlapi_error_set(w, "weft_dlinfo: global handle is closed");
            loader_unlock();
            return WEFT_ERR_NOT_FOUND;
        }
        weft_dlapi_error_clear(w);
        weft_dlapi_error_set(
            w, "weft_dlinfo: global pseudo-handle %p has no link map", handle);
        loader_unlock();
        return WEFT_ERR_UNSUPPORTED;
    }
    rc = weft_dlapi_dlinfo(w, handle, request, arg);
    loader_unlock();
    return rc;
}

/* Per-context teardown hook called from weft_runtime_ctx_teardown() during
 * weft_unload. Closes any libraries still referenced by this context, removes
 * handles and hooks from dl_api, and releases the per-context loader state. */
void weft_loader_ctx_destroy(weft_ctx *w)
{
    loader_ctx_state **link;
    loader_ctx_state *st = NULL;
    loader_engine_fns fns;
    weft_engine *e;
    size_t i;

    if (!w)
        return;
    loader_lock();
    link = &g_ctx_states;
    while (*link) {
        if ((*link)->ctx == w) {
            st = *link;
            *link = st->next;
            break;
        }
        link = &(*link)->next;
    }
    if (st) {
        memset(&fns, 0, sizeof(fns));
        e = w->engine;
        if (e)
            engine_get_fns(&fns);
        for (i = 0; i < st->handle_count; i++) {
            void *h = st->handles[i].handle;
            unsigned refs = st->handles[i].refs;
            weft_dlapi_unregister_handle(w, h);
            if (e && fns.dlclose) {
                while (refs > 0) {
                    if (fns.dlclose(e, h) != WEFT_OK)
                        break;
                    refs--;
                }
            }
        }
        if (st->pseudo_refs > 0)
            weft_dlapi_unregister_handle(w, &g_global_pseudo_storage);
        free(st->handles);
        free(st);
    }
    weft_dlapi_clear_ops(w);
    loader_unlock();
}

void weft_loader_after_fork(void)
{
    pthread_mutexattr_t attr;

    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&g_loader_lock, &attr);
    pthread_mutexattr_destroy(&attr);
    pthread_mutex_init(&g_engine_lock, NULL);
}
