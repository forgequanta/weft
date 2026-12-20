#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "api/engine_bridge.h"
#include "loader/dl_api.h"
#include "loader/dl_elf.h"
#include "loader/weft_loader.h"
#include "runtime/weft_runtime.h"
#include "api/signature_api.h"

#include <dlfcn.h>
#include <limits.h>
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

typedef weft_engine_fns loader_engine_fns;

/* Internal engine preflight request shared with libweft-engine.so (not a
 * public API/export). */
#define WEFT_LOADER_ENGINE_DI_PREFLIGHT_DLCLOSE 0x57454602
#define WEFT_LOADER_ENGINE_DI_CANCEL_DLCLOSE    0x57454603
#define WEFT_LOADER_ENGINE_DI_FIND_OWNER        0x57454605
#define WEFT_LOADER_ENGINE_DI_DLCLOSE_RANGES    0x57454606
#define WEFT_LOADER_ENGINE_DI_ROLLBACK_DLOPEN   0x57454607
#define WEFT_LOADER_ENGINE_DI_ROLLBACK_PREPARE  0x57454608
#define WEFT_LOADER_ENGINE_DI_CALL_FIXUP        0x57454609
#define WEFT_LOADER_PREFLIGHT_TIMEOUT_MS 2000

typedef struct loader_engine_fixup_call {
    void *entry;
    weft_guest_regs *regs;
    int supported;
} loader_engine_fixup_call;

typedef struct loader_range_query {
    void *handle;
    int capacity;
    int count;
    void **bases;
    size_t *sizes;
} loader_range_query;

static int engine_get_fns(loader_engine_fns *out)
{
    memset(out, 0, sizeof(*out));
    return weft_engine_bridge_resolve(out, NULL, 0);
}

/* Single loader policy decision path consumed by box64 NewLibrary through
 * weft_engine_config.library_policy. A per-call policy snapshot keeps the
 * callback thread-safe for concurrent guest dlopen calls and avoids
 * lifetime coupling with the pre-engine loader state; the owned path copy is
 * released before returning. */
int weft_loader_engine_library_policy(void *user, const char *path,
                                      const char *name)
{
    weft_ctx *w = (weft_ctx *)user;
    weft_loader_policy policy;
    char err[128];
    int rc;
    weft_load_decision decision;

    if (!w || (!path && !name))
        return WEFT_LOAD_DECISION_ERROR;
    memset(&policy, 0, sizeof(policy));
    policy.library_paths = w->config.library_paths;
    rc = weft_loader_policy_init(&policy);
    if (rc != WEFT_OK)
        return WEFT_LOAD_DECISION_ERROR;
    decision = weft_loader_decide(&policy,
                                  (path && path[0]) ? path : name,
                                  NULL, err, sizeof(err));
    weft_loader_policy_free(&policy);
    return (int)decision;
}

/* ------------------------------------------------------------------------- */
/* Per-context loader state and liveness tracking                            */
/* ------------------------------------------------------------------------- */

static char g_ctx_sentinel_storage;
static char g_global_pseudo_storage;

typedef struct loader_path_aliases {
    char **keys;
    size_t count;
} loader_path_aliases;

typedef struct loader_handle_rec {
    void *handle;
    unsigned refs;
    unsigned active;   /* in-flight dlsym/dlinfo claims */
    int closing;       /* dlclose claim in progress */
    loader_path_aliases aliases; /* canonical path/soname/alias keys */
} loader_handle_rec;

typedef struct loader_pending_open {
    loader_path_aliases aliases;
    unsigned count;
} loader_pending_open;

typedef struct loader_ctx_state {
    weft_ctx *ctx;
    uint64_t generation;
    int ops_installed;
    unsigned pseudo_refs;
    unsigned pseudo_active;
    loader_handle_rec *handles;
    size_t handle_count;
    size_t handle_cap;
    loader_pending_open *pending_opens;
    size_t pending_count;
    size_t pending_cap;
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
    weft_runtime_lock_order_enter(WEFT_LOCK_LEVEL_MODULE);
    pthread_mutex_lock(&g_loader_lock);
}

static void loader_unlock(void)
{
    pthread_mutex_unlock(&g_loader_lock);
    weft_runtime_lock_order_leave();
}

static int loader_ctx_pin(weft_ctx *w, const char *op)
{
    uintptr_t addr = (uintptr_t)w;
    int rc;

    if (!w) {
        weft_error_set(NULL, "%s: context is NULL", op);
        return WEFT_ERR_INVALID;
    }
    if (addr < 0x1000u || (addr & (sizeof(void *) - 1u)) != 0) {
        weft_error_set(NULL, "%s: invalid context pointer %p", op, (void *)w);
        return WEFT_ERR_INVALID;
    }
    rc = weft_runtime_ctx_pin(w);
    if (rc == WEFT_OK)
        return WEFT_OK;
    if (rc == WEFT_ERR_BUSY) {
        weft_error_set(w, "%s: context %p is closing/busy", op, (void *)w);
        return WEFT_ERR_BUSY;
    }
    weft_error_set(w, "%s: context %p is unloaded or invalid", op, (void *)w);
    return WEFT_ERR_NOT_INIT;
}

typedef struct loader_hook_claim {
    uint64_t generation;
    int normal;
    int pseudo;
} loader_hook_claim;

static loader_ctx_state *state_find_locked(weft_ctx *w);
static loader_handle_rec *state_handle_find_locked(loader_ctx_state *st,
                                                   void *handle);
static int state_handle_claim_locked(loader_ctx_state *st, void *handle,
                                     uint64_t *generation_out);
static void state_handle_unclaim_locked(loader_ctx_state *st, void *handle);
static int handle_is_pseudo(const void *handle);

/* Pin a handle for the duration of a loader hook invocation so a concurrent
 * dlclose cannot close/remove it while dlsym_with_signature/dlinfo uses it. */
static int loader_claim_hook(weft_ctx *w, void *handle,
                             loader_hook_claim *out)
{
    loader_ctx_state *st;
    int rc = WEFT_OK;

    memset(out, 0, sizeof(*out));
    if (!w || !handle || handle == RTLD_DEFAULT || handle == RTLD_NEXT)
        return WEFT_OK;
    loader_lock();
    st = state_find_locked(w);
    if (st == NULL) {
        loader_unlock();
        return WEFT_ERR_NOT_INIT;
    }
    if (handle_is_pseudo(handle)) {
        if (st->pseudo_refs == 0) {
            loader_unlock();
            return WEFT_ERR_NOT_FOUND;
        }
        st->pseudo_active++;
        out->pseudo = 1;
        out->generation = st->generation;
    } else {
        rc = state_handle_claim_locked(st, handle, &out->generation);
        if (rc == WEFT_OK)
            out->normal = 1;
    }
    loader_unlock();
    return rc;
}

static void loader_release_hook(weft_ctx *w, void *handle,
                                loader_hook_claim *claim)
{
    loader_ctx_state *st;
    if (!claim->normal && !claim->pseudo)
        return;
    loader_lock();
    st = state_find_locked(w);
    if (st != NULL && st->generation == claim->generation) {
        if (claim->normal)
            state_handle_unclaim_locked(st, handle);
        if (claim->pseudo && st->pseudo_active > 0)
            st->pseudo_active--;
    }
    loader_unlock();
    memset(claim, 0, sizeof(*claim));
}

/* Pin a registered loader handle (or global pseudo-handle) across a compound
 * public operation such as weft_dlsym_with_signature. Unknown handles are
 * deliberately untracked (kind 0) so injected mock hooks still work. */
int weft_loader_handle_claim(weft_ctx *w, void *handle,
                             uint64_t *generation_out, int *kind_out)
{
    loader_ctx_state *st;
    loader_handle_rec *rec;
    int rc = WEFT_OK;

    if (generation_out)
        *generation_out = 0;
    if (kind_out)
        *kind_out = 0;
    if (!w || !handle || handle == RTLD_DEFAULT || handle == RTLD_NEXT)
        return WEFT_OK;
    loader_lock();
    st = state_find_locked(w);
    if (st == NULL) {
        loader_unlock();
        return WEFT_OK;
    }
    if (handle_is_pseudo(handle)) {
        if (st->pseudo_refs == 0) {
            rc = WEFT_ERR_NOT_FOUND;
        } else {
            st->pseudo_active++;
            if (generation_out)
                *generation_out = st->generation;
            if (kind_out)
                *kind_out = 2;
        }
    } else {
        rec = state_handle_find_locked(st, handle);
        if (rec != NULL) {
            if (rec->closing) {
                rc = WEFT_ERR_BUSY;
            } else {
                rec->active++;
                if (generation_out)
                    *generation_out = st->generation;
                if (kind_out)
                    *kind_out = 1;
            }
        }
    }
    loader_unlock();
    return rc;
}

int weft_loader_handle_claim_resolved(weft_ctx *w, void *handle,
                                      uint64_t *generation_out)
{
    loader_ctx_state *st;
    loader_handle_rec *rec;
    int rc = WEFT_OK;

    if (generation_out)
        *generation_out = 0;
    if (!w || !handle || handle_is_pseudo(handle))
        return WEFT_ERR_INVALID;
    loader_lock();
    st = state_find_locked(w);
    if (st == NULL) {
        loader_unlock();
        return WEFT_ERR_NOT_INIT;
    }
    rec = state_handle_find_locked(st, handle);
    if (rec == NULL) {
        rc = WEFT_ERR_NOT_FOUND;
    } else if (rec->closing) {
        rc = WEFT_ERR_BUSY;
    } else {
        rec->active++;
        if (generation_out)
            *generation_out = st->generation;
    }
    loader_unlock();
    return rc;
}

void weft_loader_handle_release(weft_ctx *w, void *handle, uint64_t generation,
                                int kind)
{
    loader_ctx_state *st;

    if (!w || !handle || kind == 0)
        return;
    loader_lock();
    st = state_find_locked(w);
    if (st != NULL && st->generation == generation) {
        if (kind == 1)
            state_handle_unclaim_locked(st, handle);
        else if (kind == 2 && st->pseudo_active > 0)
            st->pseudo_active--;
    }
    loader_unlock();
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

static void loader_aliases_free(loader_path_aliases *a)
{
    size_t i;

    if (!a)
        return;
    for (i = 0; i < a->count; i++)
        free(a->keys[i]);
    free(a->keys);
    a->keys = NULL;
    a->count = 0;
}

static int loader_aliases_add_raw(loader_path_aliases *a, const char *key)
{
    size_t i;
    char **n;

    if (!a || !key || !key[0])
        return WEFT_ERR_INVALID;
    for (i = 0; i < a->count; i++) {
        if (a->keys[i] && strcmp(a->keys[i], key) == 0)
            return WEFT_OK;
    }
    n = (char **)realloc(a->keys, (a->count + 1) * sizeof(*n));
    if (!n)
        return WEFT_ERR_NOMEM;
    a->keys = n;
    a->keys[a->count] = strdup(key);
    if (!a->keys[a->count])
        return WEFT_ERR_NOMEM;
    a->count++;
    return WEFT_OK;
}

static int loader_aliases_add(loader_path_aliases *a, char kind,
                              const char *value)
{
    char *key;
    int rc;

    if (!a || !value || !value[0])
        return WEFT_ERR_INVALID;
    key = (char *)malloc(strlen(value) + 3);
    if (!key)
        return WEFT_ERR_NOMEM;
    key[0] = kind;
    key[1] = ':';
    strcpy(key + 2, value);
    rc = loader_aliases_add_raw(a, key);
    free(key);
    return rc;
}

static int loader_aliases_merge(loader_path_aliases *dst,
                                const loader_path_aliases *src)
{
    size_t i;
    int rc;

    if (!dst || !src)
        return WEFT_ERR_INVALID;
    for (i = 0; i < src->count; i++) {
        rc = loader_aliases_add_raw(dst, src->keys[i]);
        if (rc != WEFT_OK)
            return rc;
    }
    return WEFT_OK;
}

static int loader_key_kind(const char *key)
{
    return (key && key[0] && key[1] == ':') ? (unsigned char)key[0] : 0;
}

static int loader_key_is_strong(const char *key)
{
    int kind = loader_key_kind(key);
    return kind == 'P' || kind == 'W';
}

/* Strong identities (canonical realpath P and wrapped-name W) decide
 * cross-library overlap. Basename/SONAME keys are only weak aliases: they must
 * never make two different canonical libraries overlap, but an unresolved
 * bare soname (no canonical path) may still match a loaded library's recorded
 * SONAME/basename alias so full-path + DT_SONAME lookups keep their close
 * exclusion. Unresolved paths without strong identity match only by their
 * normalized request key R, never by shared basenames across directories. */
static int loader_aliases_overlap(const loader_path_aliases *a,
                                  const loader_path_aliases *b)
{
    size_t i, j;
    int a_strong = 0;
    int b_strong = 0;

    if (!a || !b || a->count == 0 || b->count == 0)
        return 0;
    for (i = 0; i < a->count; i++) {
        if (loader_key_is_strong(a->keys[i])) {
            a_strong = 1;
            break;
        }
    }
    for (j = 0; j < b->count; j++) {
        if (loader_key_is_strong(b->keys[j])) {
            b_strong = 1;
            break;
        }
    }
    if (a_strong || b_strong) {
        for (i = 0; i < a->count; i++) {
            if (!loader_key_is_strong(a->keys[i]))
                continue;
            for (j = 0; j < b->count; j++) {
                if (!loader_key_is_strong(b->keys[j]))
                    continue;
                if (strcmp(a->keys[i], b->keys[j]) == 0)
                    return 1;
            }
        }
        if (a_strong && !b_strong) {
            for (i = 0; i < a->count; i++) {
                if (loader_key_kind(a->keys[i]) != 'S')
                    continue;
                for (j = 0; j < b->count; j++) {
                    if (loader_key_kind(b->keys[j]) != 'S')
                        continue;
                    if (strcmp(a->keys[i], b->keys[j]) == 0)
                        return 1;
                }
            }
        } else if (b_strong && !a_strong) {
            for (i = 0; i < a->count; i++) {
                if (loader_key_kind(a->keys[i]) != 'S')
                    continue;
                for (j = 0; j < b->count; j++) {
                    if (loader_key_kind(b->keys[j]) != 'S')
                        continue;
                    if (strcmp(a->keys[i], b->keys[j]) == 0)
                        return 1;
                }
            }
        }
        return 0;
    }
    for (i = 0; i < a->count; i++) {
        if (loader_key_kind(a->keys[i]) != 'R')
            continue;
        for (j = 0; j < b->count; j++) {
            if (loader_key_kind(b->keys[j]) != 'R')
                continue;
            if (strcmp(a->keys[i], b->keys[j]) == 0)
                return 1;
        }
    }
    return 0;
}

static int loader_has_non_space(const char *s)
{
    if (!s)
        return 0;
    while (*s) {
        if (*s != ' ' && *s != '\t' && *s != '\n' && *s != '\r')
            return 1;
        s++;
    }
    return 0;
}

static void loader_effective_origin(char *out, size_t outlen)
{
    char exe[PATH_MAX];
    ssize_t n;
    char *slash;

    if (!out || outlen == 0)
        return;
    out[0] = '\0';
    n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (n <= 0)
        return;
    exe[n] = '\0';
    slash = strrchr(exe, '/');
    if (!slash)
        return;
    if (slash == exe)
        slash[1] = '\0';
    else
        *slash = '\0';
    if (strlen(exe) < outlen)
        snprintf(out, outlen, "%s", exe);
}

static int loader_expand_origin_path(const char *path, const char *origin,
                                     char *out, size_t outlen)
{
    size_t o = 0;
    size_t i = 0;

    if (!path || !out || outlen == 0)
        return 0;
    while (path[i]) {
        const char *tok = NULL;
        size_t tlen = 0;
        if (strncmp(path + i, "${ORIGIN}", 9) == 0) {
            tok = "${ORIGIN}";
            tlen = 9;
        } else if (strncmp(path + i, "$ORIGIN", 7) == 0) {
            tok = "$ORIGIN";
            tlen = 7;
        }
        if (tok) {
            size_t olen = origin ? strlen(origin) : 0;
            if (o + olen >= outlen)
                return 0;
            if (olen > 0) {
                memcpy(out + o, origin, olen);
                o += olen;
            }
            i += tlen;
        } else {
            if (o + 1 >= outlen)
                return 0;
            out[o++] = path[i++];
        }
    }
    out[o] = '\0';
    return 1;
}

static int loader_path_is_wrapped(weft_ctx *w, const char *path)
{
    weft_loader_policy policy;
    char err[128];
    int decision;

    if (!path || !path[0])
        return 0;
    memset(&policy, 0, sizeof(policy));
    policy.library_paths = w ? w->config.library_paths : NULL;
    if (weft_loader_policy_init(&policy) != WEFT_OK)
        return 0;
    decision = weft_loader_decide(&policy, path, NULL, err, sizeof(err));
    weft_loader_policy_free(&policy);
    return decision == WEFT_LOAD_DECISION_WRAPPED;
}

/* Build the canonical path/soname/alias key set used for open/close
 * exclusion. Must mirror the engine's effective search (explicit
 * library_paths or documented defaults, bare soname resolution, $ORIGIN
 * expansion, symlink/relative/.. realpath canonicalization and ELF SONAME)
 * so different spellings of the same loaded library cannot bypass pending
 * open / closing checks, while unrelated copies in other directories never
 * collide through weak basename/SONAME keys. */
static int loader_make_path_aliases(weft_ctx *w, const char *path,
                                    loader_path_aliases *out)
{
    char origin[PATH_MAX];
    char expanded[PATH_MAX];
    char resolved[PATH_MAX];
    char soname[PATH_MAX];
    const char *paths;
    const char *base;
    int has_slash;
    int have_resolved = 0;
    int is_wrapped;
    int rc;

    if (!path || !path[0] || !out)
        return WEFT_ERR_INVALID;
    memset(out, 0, sizeof(*out));
    loader_effective_origin(origin, sizeof(origin));
    if (!loader_expand_origin_path(path, origin, expanded, sizeof(expanded)))
        snprintf(expanded, sizeof(expanded), "%s", path);
    has_slash = (strchr(path, '/') != NULL || strchr(expanded, '/') != NULL);

    if (has_slash) {
        if (realpath(expanded, resolved) != NULL)
            have_resolved = 1;
    } else {
        char found[PATH_MAX];
        paths = (w && loader_has_non_space(w->config.library_paths))
                    ? w->config.library_paths
                    : weft_loader_default_search_paths();
        if (weft_loader_find_library(paths, path,
                                     origin[0] ? origin : NULL, found,
                                     sizeof(found)) == WEFT_OK) {
            if (realpath(found, resolved) != NULL) {
                have_resolved = 1;
            } else if (found[0]) {
                snprintf(resolved, sizeof(resolved), "%s", found);
                have_resolved = 1;
            }
        }
    }
    is_wrapped = loader_path_is_wrapped(
        w, have_resolved ? resolved : (has_slash ? expanded : path));
    rc = loader_aliases_add(out, 'R', expanded);
    if (rc != WEFT_OK)
        goto fail;

    if (have_resolved) {
        rc = loader_aliases_add(out, 'P', resolved);
        if (rc != WEFT_OK)
            goto fail;
        base = strrchr(resolved, '/');
        base = base ? base + 1 : resolved;
        rc = loader_aliases_add(out, 'S', base);
        if (rc != WEFT_OK)
            goto fail;
        if (weft_loader_elf_soname(resolved, soname, sizeof(soname)) == 1) {
            rc = loader_aliases_add(out, 'S', soname);
            if (rc != WEFT_OK)
                goto fail;
        }
        if (is_wrapped) {
            rc = loader_aliases_add(out, 'W', base);
            if (rc != WEFT_OK)
                goto fail;
        }
        if (!has_slash) {
            rc = loader_aliases_add(out, 'S', path);
            if (rc != WEFT_OK)
                goto fail;
        }
    } else if (!has_slash) {
        rc = loader_aliases_add(out, 'S', path);
        if (rc != WEFT_OK)
            goto fail;
        if (is_wrapped) {
            rc = loader_aliases_add(out, 'W', path);
            if (rc != WEFT_OK)
                goto fail;
        }
    }
    if (out->count == 0) {
        rc = loader_aliases_add(out, 'R', path);
        if (rc != WEFT_OK)
            goto fail;
    }
    return WEFT_OK;
fail:
    loader_aliases_free(out);
    return rc;
}

static loader_pending_open *pending_open_find_locked(
    loader_ctx_state *st, const loader_path_aliases *aliases)
{
    size_t i;

    if (!st || !aliases)
        return NULL;
    for (i = 0; i < st->pending_count; i++) {
        if (loader_aliases_overlap(&st->pending_opens[i].aliases, aliases))
            return &st->pending_opens[i];
    }
    return NULL;
}

static int pending_open_add_locked(loader_ctx_state *st,
                                   const loader_path_aliases *aliases)
{
    loader_pending_open *p;
    size_t i;
    int rc;

    if (!st || !aliases || aliases->count == 0)
        return WEFT_ERR_INVALID;
    p = pending_open_find_locked(st, aliases);
    if (p != NULL) {
        rc = loader_aliases_merge(&p->aliases, aliases);
        if (rc != WEFT_OK)
            return rc;
        p->count++;
        return WEFT_OK;
    }
    if (st->pending_count == st->pending_cap) {
        size_t new_cap = st->pending_cap ? st->pending_cap * 2 : 8;
        loader_pending_open *n = (loader_pending_open *)realloc(
            st->pending_opens, new_cap * sizeof(*n));
        if (!n)
            return WEFT_ERR_NOMEM;
        st->pending_opens = n;
        st->pending_cap = new_cap;
    }
    p = &st->pending_opens[st->pending_count];
    memset(p, 0, sizeof(*p));
    for (i = 0; i < aliases->count; i++) {
        rc = loader_aliases_add_raw(&p->aliases, aliases->keys[i]);
        if (rc != WEFT_OK) {
            loader_aliases_free(&p->aliases);
            return rc;
        }
    }
    p->count = 1;
    st->pending_count++;
    return WEFT_OK;
}

static void pending_open_remove_locked(loader_ctx_state *st,
                                       const loader_path_aliases *aliases)
{
    loader_pending_open *p;

    if (!st || !aliases)
        return;
    p = pending_open_find_locked(st, aliases);
    if (!p)
        return;
    if (p->count > 1) {
        p->count--;
        return;
    }
    loader_aliases_free(&p->aliases);
    st->pending_count--;
    if (p != &st->pending_opens[st->pending_count])
        *p = st->pending_opens[st->pending_count];
}

static int handle_closing_for_path_locked(loader_ctx_state *st,
                                          const loader_path_aliases *aliases)
{
    size_t i;

    if (!st || !aliases)
        return 0;
    for (i = 0; i < st->handle_count; i++) {
        loader_handle_rec *r = &st->handles[i];
        if (!r->closing)
            continue;
        if (loader_aliases_overlap(&r->aliases, aliases))
            return 1;
    }
    return 0;
}

static int pending_open_blocks_close_locked(loader_ctx_state *st,
                                            const loader_handle_rec *rec)
{
    size_t i;

    if (!st || st->pending_count == 0)
        return 0;
    if (!rec || rec->aliases.count == 0)
        return 1;
    for (i = 0; i < st->pending_count; i++) {
        if (loader_aliases_overlap(&st->pending_opens[i].aliases,
                                   &rec->aliases))
            return 1;
    }
    return 0;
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
    size_t i;

    st->generation = generation;
    st->ops_installed = 0;
    st->pseudo_refs = 0;
    st->pseudo_active = 0;
    for (i = 0; i < st->handle_count; i++)
        loader_aliases_free(&st->handles[i].aliases);
    st->handle_count = 0;
    for (i = 0; i < st->pending_count; i++)
        loader_aliases_free(&st->pending_opens[i].aliases);
    st->pending_count = 0;
    /* keep the allocated handle/pending arrays for reuse */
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

static loader_handle_rec *state_handle_find_locked(loader_ctx_state *st,
                                                   void *handle)
{
    size_t i;

    if (!st || !handle)
        return NULL;
    for (i = 0; i < st->handle_count; i++) {
        if (st->handles[i].handle == handle)
            return &st->handles[i];
    }
    return NULL;
}

static int state_handle_add_locked(loader_ctx_state *st, void *handle,
                                   const loader_path_aliases *aliases)
{
    size_t i;
    int rc;

    for (i = 0; i < st->handle_count; i++) {
        if (st->handles[i].handle == handle) {
            if (st->handles[i].closing)
                return WEFT_ERR_BUSY;
            rc = loader_aliases_merge(&st->handles[i].aliases, aliases);
            if (rc != WEFT_OK)
                return rc;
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
    memset(&st->handles[st->handle_count], 0,
           sizeof(st->handles[st->handle_count]));
    rc = loader_aliases_merge(&st->handles[st->handle_count].aliases,
                              aliases);
    if (rc != WEFT_OK)
        return rc;
    st->handles[st->handle_count].handle = handle;
    st->handles[st->handle_count].refs = 1;
    st->handles[st->handle_count].active = 0;
    st->handles[st->handle_count].closing = 0;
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
            loader_aliases_free(&st->handles[i].aliases);
            st->handles[i] = st->handles[st->handle_count - 1];
            st->handle_count--;
            return 0;
        }
    }
    return 0;
}

/* Acquire a per-handle claim before dropping loader_lock for an engine call. */
static int state_handle_claim_locked(loader_ctx_state *st, void *handle,
                                     uint64_t *generation_out)
{
    loader_handle_rec *rec = state_handle_find_locked(st, handle);

    if (!rec || rec->closing)
        return WEFT_ERR_NOT_FOUND;
    rec->active++;
    if (generation_out)
        *generation_out = st->generation;
    return WEFT_OK;
}

static void state_handle_unclaim_locked(loader_ctx_state *st, void *handle)
{
    loader_handle_rec *rec = state_handle_find_locked(st, handle);

    if (rec && rec->active > 0)
        rec->active--;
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
    if (regs && x87_ret)
        regs->x87_ret = x87_ret;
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
    weft_runtime_lock_order_require_none("engine call");
    rc = fns.call(e, entry, regs);
    weft_runtime_call_leave(w);
    if (rc != WEFT_OK) {
        const char *detail = fns.dlerror ? fns.dlerror(e) : NULL;
        if (x87_ret)
            memset(x87_ret, 0, 16);
        weft_dlapi_error_set(w, "weft_engine_call: failed (%d): %s", rc,
                             detail_or_default(detail));
    }
    return rc;
}

static void loader_invalidate_unload_targets(weft_ctx *w, weft_engine *e,
                                             const loader_engine_fns *fns,
                                             void *handle)
{
    loader_range_query q;
    void *stack_bases[256];
    size_t stack_sizes[256];
    void **bases = stack_bases;
    size_t *sizes = stack_sizes;
    int rc;

    if (!w || !e || !handle)
        return;
    if (!fns || !fns->dlinfo) {
        weft_api_signature_invalidate_global_stubs(w);
        return;
    }
    memset(&q, 0, sizeof(q));
    q.handle = handle;
    weft_runtime_lock_order_require_none("engine dlclose range query");
    rc = fns->dlinfo(e, handle, WEFT_LOADER_ENGINE_DI_DLCLOSE_RANGES, &q);
    if (rc != WEFT_OK || q.count < 0) {
        /* Any range-query failure (including transient NOMEM) is fail-closed:
         * conservatively tombstone all global/pseudo stubs before unmapping. */
        weft_api_signature_invalidate_global_stubs(w);
        return;
    }
    if (q.count == 0)
        return;
    if (q.count > (int)(sizeof(stack_bases) / sizeof(stack_bases[0]))) {
        bases = (void **)calloc((size_t)q.count, sizeof(*bases));
        sizes = (size_t *)calloc((size_t)q.count, sizeof(*sizes));
        if (!bases || !sizes) {
            free(bases);
            free(sizes);
            weft_api_signature_invalidate_global_stubs(w);
            return;
        }
    }
    memset(bases, 0, (size_t)q.count * sizeof(*bases));
    memset(sizes, 0, (size_t)q.count * sizeof(*sizes));
    q.capacity = q.count;
    q.bases = bases;
    q.sizes = sizes;
    weft_runtime_lock_order_require_none("engine dlclose ranges fill");
    rc = fns->dlinfo(e, handle, WEFT_LOADER_ENGINE_DI_DLCLOSE_RANGES, &q);
    if (rc != WEFT_OK || q.count < 0 || q.count > q.capacity) {
        /* Query error or the unload set grew beyond the queried snapshot:
         * conservatively tombstone every global/pseudo stub before commit. */
        weft_api_signature_invalidate_global_stubs(w);
    } else if (q.count > 0) {
        weft_api_signature_invalidate_entries(
            w, (const void *const *)bases, sizes, (size_t)q.count);
    }
    if (bases != stack_bases)
        free(bases);
    if (sizes != stack_sizes)
        free(sizes);
}

int weft_loader_resolve_entry_owner(weft_ctx *w, void *entry, void **owner_out)
{
    loader_engine_fns fns;
    weft_engine *e;
    int rc;

    if (owner_out)
        *owner_out = NULL;
    if (!w || !entry)
        return WEFT_ERR_INVALID;
    e = w->engine;
    if (!e)
        return WEFT_ERR_NOT_INIT;
    engine_get_fns(&fns);
    if (!fns.dlinfo)
        return WEFT_ERR_UNSUPPORTED;
    weft_runtime_lock_order_require_none("engine find owner");
    rc = fns.dlinfo(e, entry, WEFT_LOADER_ENGINE_DI_FIND_OWNER, owner_out);
    if (rc != WEFT_OK) {
        const char *detail = fns.dlerror ? fns.dlerror(e) : NULL;
        weft_dlapi_error_set(
            w, "weft_dlsym_with_signature: entry %p rejected: %s", entry,
            detail_or_default(detail));
        return rc;
    }
    return WEFT_OK;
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
    weft_runtime_lock_order_require_none("engine dlsym");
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
    loader_hook_claim claim;
    int rc;
    (void)user;
    rc = loader_claim_hook(w, handle, &claim);
    if (rc != WEFT_OK)
        return rc;
    rc = resolve_symbol_for_ctx(w, handle, name, out_entry);
    loader_release_hook(w, handle, &claim);
    return rc;
}

static int loader_dlapi_dlinfo_hook(const weft_ctx *ctx, void *handle,
                                    int request, void *arg, void *user)
{
    loader_engine_fns fns;
    weft_ctx *w = (weft_ctx *)ctx;
    weft_engine *e;
    loader_hook_claim claim;
    int rc;

    (void)user;
    if (!w) {
        weft_dlapi_error_set(NULL, "weft_dlinfo: context is NULL");
        return WEFT_ERR_INVALID;
    }
    rc = loader_claim_hook(w, handle, &claim);
    if (rc != WEFT_OK) {
        weft_dlapi_error_set(w, "weft_dlinfo: handle %p is closing/busy",
                             handle);
        return rc;
    }
    e = w->engine;
    if (!e) {
        loader_release_hook(w, handle, &claim);
        weft_dlapi_error_set(w, "weft_dlinfo: engine is not initialized");
        return WEFT_ERR_NOT_INIT;
    }
    engine_get_fns(&fns);
    if (!fns.dlinfo) {
        loader_release_hook(w, handle, &claim);
        weft_dlapi_error_set(w, "weft_dlinfo: engine dlinfo API unavailable");
        return WEFT_ERR_NOT_INIT;
    }
    weft_runtime_lock_order_require_none("engine dlinfo");
    rc = fns.dlinfo(e, handle, request, arg);
    loader_release_hook(w, handle, &claim);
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
    loader_hook_claim claim;
    int rc;

    (void)user;
    rc = loader_claim_hook(w, handle, &claim);
    if (rc != WEFT_OK)
        return rc;
    rc = resolve_symbol_for_ctx(w, handle, symbol, &result);
    loader_release_hook(w, handle, &claim);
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

#define LOADER_MAX_IFUNCS 65536u
#define LOADER_MAX_LINKMAPS 4096u

typedef struct loader_map_snap {
    char *path;
    uintptr_t base;
} loader_map_snap;

typedef struct loader_ifunc_rec {
    uintptr_t base;
    char *name;
    uint64_t resolver;
    uint64_t impl;
    int is_irelative;
} loader_ifunc_rec;

typedef struct loader_ifunc_collect {
    loader_ifunc_rec *recs;
    size_t *count;
    size_t *cap;
    uintptr_t base;
    const char *path;
    int *status;
} loader_ifunc_collect;

static void ifunc_rec_add(loader_ifunc_collect *c, const char *name,
                          uint64_t resolver, int is_irelative)
{
    size_t i;

    if (!c || c->status == NULL || *c->status != WEFT_OK)
        return;
    for (i = 0; i < *c->count; i++) {
        if (c->recs[i].base == c->base &&
            c->recs[i].resolver == resolver &&
            c->recs[i].is_irelative == is_irelative &&
            strcmp(c->recs[i].name, name) == 0)
            return;
    }
    if (*c->count >= LOADER_MAX_IFUNCS) {
        *c->status = WEFT_ERR_UNSUPPORTED;
        return;
    }
    if (*c->count == *c->cap) {
        size_t ncap = *c->cap ? *c->cap * 2u : 16u;
        loader_ifunc_rec *n;
        if (ncap > LOADER_MAX_IFUNCS)
            ncap = LOADER_MAX_IFUNCS;
        n = (loader_ifunc_rec *)realloc(c->recs, ncap * sizeof(*n));
        if (!n) {
            *c->status = WEFT_ERR_NOMEM;
            return;
        }
        c->recs = n;
        *c->cap = ncap;
    }
    c->recs[*c->count].name = strdup(name ? name : "");
    if (!c->recs[*c->count].name) {
        *c->status = WEFT_ERR_NOMEM;
        return;
    }
    c->recs[*c->count].base = c->base;
    c->recs[*c->count].resolver = resolver;
    c->recs[*c->count].impl = 0;
    c->recs[*c->count].is_irelative = is_irelative;
    (*c->count)++;
}

static void ifunc_collect_cb(const char *name, uint64_t st_value, void *user)
{
    loader_ifunc_collect *c = (loader_ifunc_collect *)user;
    if (!c || c->status == NULL || *c->status != WEFT_OK ||
        !name || !name[0])
        return;
    if (!weft_loader_elf_validate_range(c->path, st_value, 1)) {
        *c->status = WEFT_ERR_INVALID;
        return;
    }
    ifunc_rec_add(c, name, (uint64_t)c->base + st_value, 0);
}

static void ifunc_collect_irelative_cb(const char *name, uint64_t r_offset,
                                       int64_t addend, int reloc_type,
                                       void *user)
{
    loader_ifunc_collect *c = (loader_ifunc_collect *)user;
    (void)name;
    if (!c || c->status == NULL || *c->status != WEFT_OK ||
        reloc_type != R_X86_64_IRELATIVE)
        return;
    if (addend < 0 ||
        !weft_loader_elf_validate_range(c->path, r_offset, 8) ||
        !weft_loader_elf_validate_range(c->path, (uint64_t)addend, 1)) {
        *c->status = WEFT_ERR_INVALID;
        return;
    }
    {
        uintptr_t slot = c->base + (uintptr_t)r_offset;
        uint64_t resolver = (uint64_t)c->base + (uint64_t)addend;
        uint64_t cur = 0;
        memcpy(&cur, (const void *)slot, sizeof(cur));
        if (cur != resolver) {
            /* box64's eager relocation path (or an earlier pass) already
             * wrote the resolved implementation; do not invoke the resolver a
             * second time. */
            return;
        }
        ifunc_rec_add(c, "", resolver, 1);
    }
}

static int write_guest_u64(weft_ctx *w, uintptr_t addr, uint64_t value)
{
    weft_engine_memory_ops *ops;
    if (!w || addr == 0)
        return 0;
    ops = w->engine_config.memory_ops;
    if (!ops || ops->struct_size < sizeof(*ops) || !ops->write_guest)
        return 0;
    return ops->write_guest(ops->user, addr, &value, sizeof(value)) ? 1 : 0;
}

typedef struct loader_ifunc_patch {
    weft_ctx *w;
    loader_ifunc_rec *recs;
    size_t count;
    uintptr_t base;
    const char *path;
    int *status;
} loader_ifunc_patch;

static void ifunc_patch_cb(const char *name, uint64_t r_offset,
                           int64_t addend, int reloc_type, void *user)
{
    loader_ifunc_patch *p = (loader_ifunc_patch *)user;
    size_t i;
    uintptr_t slot;
    uint64_t cur = 0;

    if (!name || !p->base || !p->path || !p->status ||
        *p->status != WEFT_OK)
        return;
    if (!weft_loader_elf_validate_range(p->path, r_offset, 8)) {
        *p->status = WEFT_ERR_INVALID;
        return;
    }
    if (reloc_type == R_X86_64_IRELATIVE && addend < 0) {
        *p->status = WEFT_ERR_INVALID;
        return;
    }
    /* Filter candidate records by metadata before reading the slot so
     * unrelated relocations never perform stray reads. IRELATIVE records are
     * strictly keyed by (owner base, resolver). Normal symbol relocations use
     * (base, name) when the defining IFUNC lives in the relocation owner's ELF,
     * falling back to cross-ELF dependency records resolved by current slot
     * value, still filtered by name before any slot read. */
    if (reloc_type == R_X86_64_IRELATIVE) {
        for (i = 0; i < p->count; i++) {
            uint64_t want_old = 0;
            uint64_t want_new = 0;
            if (p->recs[i].impl == 0 || !p->recs[i].is_irelative ||
                p->recs[i].base != p->base)
                continue;
            if (p->recs[i].resolver !=
                (uint64_t)p->base + (uint64_t)addend)
                continue;
            slot = p->base + (uintptr_t)r_offset;
            memcpy(&cur, (const void *)slot, sizeof(cur));
            weft_loader_ifunc_patch_values(1, p->recs[i].resolver,
                                           p->recs[i].impl, addend,
                                           &want_old, &want_new);
            if (cur == want_new)
                return;
            if (cur != want_old)
                continue;
            if (!write_guest_u64(p->w, slot, want_new)) {
                *p->status = WEFT_ERR_IO;
                return;
            }
            return;
        }
        return;
    }
    {
        int have_same_base = 0;
        for (i = 0; i < p->count; i++) {
            if (p->recs[i].impl == 0 || p->recs[i].is_irelative)
                continue;
            if (strcmp(p->recs[i].name, name) != 0)
                continue;
            if (p->recs[i].base == p->base) {
                have_same_base = 1;
                break;
            }
        }
        for (i = 0; i < p->count; i++) {
            uint64_t want_old = 0;
            uint64_t want_new = 0;
            if (p->recs[i].impl == 0 || p->recs[i].is_irelative)
                continue;
            if (strcmp(p->recs[i].name, name) != 0)
                continue;
            if (have_same_base && p->recs[i].base != p->base)
                continue;
            slot = p->base + (uintptr_t)r_offset;
            memcpy(&cur, (const void *)slot, sizeof(cur));
            weft_loader_ifunc_patch_values(0, p->recs[i].resolver,
                                           p->recs[i].impl, addend,
                                           &want_old, &want_new);
            if (cur == want_new)
                return;
            if (cur != want_old)
                continue;
            if (!write_guest_u64(p->w, slot, want_new)) {
                *p->status = WEFT_ERR_IO;
                return;
            }
            return;
        }
    }
}

static void free_linkmap_snaps(loader_map_snap *maps, size_t count)
{
    size_t i;
    if (!maps)
        return;
    for (i = 0; i < count; i++)
        free(maps[i].path);
    free(maps);
}

static int snapshot_linkmaps(weft_engine *e, void *handle,
                             const loader_engine_fns *fns,
                             loader_map_snap **out_maps, size_t *out_count)
{
    loader_map_snap *maps = NULL;
    size_t nmaps = 0;
    size_t cap = 0;
    struct link_map *lm = NULL;

    *out_maps = NULL;
    *out_count = 0;
    if (fns->dlinfo(e, handle, RTLD_DI_LINKMAP, &lm) != WEFT_OK)
        return WEFT_ERR_NOT_INIT;
    if (!lm)
        return WEFT_OK;
    while (lm) {
        if (lm->l_name && lm->l_name[0] && lm->l_addr) {
            if (nmaps >= LOADER_MAX_LINKMAPS) {
                free_linkmap_snaps(maps, nmaps);
                return WEFT_ERR_UNSUPPORTED;
            }
            if (nmaps == cap) {
                size_t ncap = cap ? cap * 2u : 16u;
                loader_map_snap *n;
                if (ncap > LOADER_MAX_LINKMAPS)
                    ncap = LOADER_MAX_LINKMAPS;
                n = (loader_map_snap *)realloc(maps, ncap * sizeof(*n));
                if (!n) {
                    free_linkmap_snaps(maps, nmaps);
                    return WEFT_ERR_NOMEM;
                }
                maps = n;
                cap = ncap;
            }
            maps[nmaps].path = strdup(lm->l_name);
            if (!maps[nmaps].path) {
                free_linkmap_snaps(maps, nmaps);
                return WEFT_ERR_NOMEM;
            }
            maps[nmaps].base = (uintptr_t)lm->l_addr;
            nmaps++;
        }
        lm = lm->l_next;
    }
    *out_maps = maps;
    *out_count = nmaps;
    return WEFT_OK;
}

static int linkmap_snap_matches(const loader_map_snap *old_maps,
                                size_t old_count,
                                const loader_map_snap *new_maps,
                                size_t new_count)
{
    size_t i;
    for (i = 0; i < old_count; i++) {
        size_t j;
        int found = 0;
        for (j = 0; j < new_count; j++) {
            if (new_maps[j].base == old_maps[i].base &&
                strcmp(new_maps[j].path, old_maps[i].path) == 0) {
                found = 1;
                break;
            }
        }
        if (!found)
            return 0;
    }
    return 1;
}

static int fixup_ifunc_slots(weft_ctx *w, weft_engine *e, void *handle,
                             int flags, const loader_engine_fns *fns)
{
    loader_map_snap *maps = NULL;
    size_t nmaps = 0;
    loader_ifunc_rec *recs = NULL;
    size_t nrecs = 0;
    size_t rec_cap = 0;
    size_t i;
    int status = WEFT_OK;
    int eager = (flags & RTLD_NOW) != 0;
    uint64_t gen = w ? w->generation : 0;

    if (!e || !handle || !fns || !fns->dlinfo || !fns->call)
        return WEFT_ERR_INVALID;
    status = snapshot_linkmaps(e, handle, fns, &maps, &nmaps);
    if (status != WEFT_OK)
        return status;
    if (nmaps == 0)
        goto done;

    for (i = 0; i < nmaps; i++) {
        if (!eager) {
            int bn = weft_loader_elf_has_bind_now(maps[i].path);
            if (bn < 0) {
                status = WEFT_ERR_INVALID;
                goto done;
            }
            if (bn > 0)
                eager = 1;
        }
    }
    if (!eager)
        goto done;

    for (i = 0; i < nmaps; i++) {
        loader_ifunc_collect c;
        int vrc;
        c.recs = recs;
        c.count = &nrecs;
        c.cap = &rec_cap;
        c.base = maps[i].base;
        c.path = maps[i].path;
        c.status = &status;
        vrc = weft_loader_elf_visit_ifuncs(maps[i].path, ifunc_collect_cb,
                                           &c);
        recs = c.recs;
        if (vrc < 0 || status != WEFT_OK) {
            status = status != WEFT_OK ? status : WEFT_ERR_INVALID;
            goto done;
        }
        if (vrc == 0)
            continue; /* non-guest wrapped/host ELF */
        c.recs = recs;
        vrc = weft_loader_elf_visit_reloc_slots(
            maps[i].path, ifunc_collect_irelative_cb, &c);
        recs = c.recs;
        if (vrc < 0 || status != WEFT_OK) {
            status = status != WEFT_OK ? status : WEFT_ERR_INVALID;
            goto done;
        }
    }
    if (nrecs == 0)
        goto done;

    for (i = 0; i < nrecs; i++) {
        weft_guest_regs regs;
        int rc;
        if (w && (!weft_ctx_is_live(w) ||
                  weft_runtime_ctx_is_closing(w) ||
                  w->generation != gen)) {
            status = WEFT_ERR_NOT_INIT;
            goto done;
        }
        memset(&regs, 0, sizeof(regs));
        regs.rflags = 0x202;
        if (w && weft_runtime_call_enter(w) != WEFT_OK) {
            status = WEFT_ERR_BUSY;
            goto done;
        }
        if (fns->dlinfo) {
            loader_engine_fixup_call fcall;
            memset(&fcall, 0, sizeof(fcall));
            fcall.entry = (void *)(uintptr_t)recs[i].resolver;
            fcall.regs = &regs;
            weft_runtime_lock_order_require_none("engine ifunc fixup call");
            rc = fns->dlinfo(e, handle, WEFT_LOADER_ENGINE_DI_CALL_FIXUP,
                             &fcall);
            if (rc == WEFT_ERR_UNSUPPORTED || !fcall.supported) {
                weft_runtime_lock_order_require_none("engine ifunc call");
                rc = fns->call(e, fcall.entry, &regs);
            }
        } else {
            weft_runtime_lock_order_require_none("engine ifunc call");
            rc = fns->call(e, (void *)(uintptr_t)recs[i].resolver, &regs);
        }
        if (w)
            weft_runtime_call_leave(w);
        if (w && (!weft_ctx_is_live(w) ||
                  weft_runtime_ctx_is_closing(w) ||
                  w->generation != gen)) {
            status = WEFT_ERR_NOT_INIT;
            goto done;
        }
        if (rc != WEFT_OK || regs.rax == 0) {
            status = WEFT_ERR_INVALID;
            goto done;
        }
        recs[i].impl = regs.rax;
    }

    {
        loader_map_snap *fresh = NULL;
        size_t nfresh = 0;
        status = snapshot_linkmaps(e, handle, fns, &fresh, &nfresh);
        if (status != WEFT_OK)
            goto done;
        if (!linkmap_snap_matches(maps, nmaps, fresh, nfresh)) {
            free_linkmap_snaps(fresh, nfresh);
            status = WEFT_ERR_NOT_INIT;
            goto done;
        }
        for (i = 0; i < nfresh; i++) {
            loader_ifunc_patch p;
            int vrc;
            p.w = w;
            p.recs = recs;
            p.count = nrecs;
            p.base = fresh[i].base;
            p.path = fresh[i].path;
            p.status = &status;
            vrc = weft_loader_elf_visit_reloc_slots(fresh[i].path,
                                                    ifunc_patch_cb, &p);
            if (vrc < 0) {
                status = WEFT_ERR_INVALID;
                break;
            }
            if (status != WEFT_OK)
                break;
        }
        free_linkmap_snaps(fresh, nfresh);
        if (status != WEFT_OK)
            goto done;
    }

done:
    free_linkmap_snaps(maps, nmaps);
    if (recs) {
        for (i = 0; i < nrecs; i++)
            free(recs[i].name);
        free(recs);
    }
    return status;
}

/* Controlled rollback of a reference added by a successful engine dlopen
 * whose public fixup/registration subsequently failed. Must not be ignored:
 * callers surface rollback failure in the returned error and never silently
 * leak a dllib reference. */
static int loader_rollback_dlopen(weft_ctx *w, weft_engine *e,
                                  const loader_engine_fns *fns, void *handle)
{
    int rc;

    (void)w;
    int prepared = 0;
    if (!fns || !e || !handle)
        return WEFT_ERR_INVALID;
    if (fns->dlinfo) {
        weft_runtime_lock_order_require_none("engine rollback prepare");
        rc = fns->dlinfo(e, handle, WEFT_LOADER_ENGINE_DI_ROLLBACK_PREPARE,
                         NULL);
        if (rc == WEFT_OK)
            prepared = 1;
        else if (rc != WEFT_ERR_UNSUPPORTED)
            return rc;
    }
    /* Invalidate global/RTLD_DEFAULT stubs for the exact final unload set
     * before the rollback actually releases/unmaps anything. The engine keeps
     * the rollback reservation stable between prepare and commit; query
     * failures conservatively tombstone all global stubs. */
    loader_invalidate_unload_targets(w, e, fns, handle);
    if (fns->dlinfo) {
        weft_runtime_lock_order_require_none("engine rollback dlopen");
        rc = fns->dlinfo(e, handle, WEFT_LOADER_ENGINE_DI_ROLLBACK_DLOPEN,
                         NULL);
        if (rc != WEFT_ERR_UNSUPPORTED)
            return rc;
        if (prepared)
            return rc;
    }
    if (fns->dlclose) {
        weft_runtime_lock_order_require_none("engine dlclose rollback");
        return fns->dlclose(e, handle);
    }
    return WEFT_ERR_NOT_INIT;
}

/* ------------------------------------------------------------------------- */
/* Public API                                                                */
/* ------------------------------------------------------------------------- */

void *weft_dlopen(weft_ctx *w, const char *path, int flags)
{
    loader_ctx_state *st = NULL;
    loader_engine_fns fns;
    weft_engine *e;
    void *handle = NULL;
    int rc;
    int pin_rc;
    loader_path_aliases path_aliases;

    memset(&path_aliases, 0, sizeof(path_aliases));
    pin_rc = loader_ctx_pin(w, "weft_dlopen");
    if (pin_rc != WEFT_OK)
        return NULL;

    loader_lock();
    rc = prepare_ctx_locked(w, "weft_dlopen", &st);
    if (rc != WEFT_OK) {
        loader_unlock();
        weft_runtime_ctx_unpin(w);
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
            weft_runtime_ctx_unpin(w);
            return NULL;
        }
        if (st->pseudo_refs == 0) {
            rc = weft_dlapi_register_handle(w, &g_global_pseudo_storage);
            if (rc != WEFT_OK) {
                weft_dlapi_error_set(
                    w, "weft_dlopen: out of memory registering global handle");
                loader_unlock();
                weft_runtime_ctx_unpin(w);
                return NULL;
            }
        }
        st->pseudo_refs++;
        weft_dlapi_error_clear(w);
        loader_unlock();
        weft_runtime_ctx_unpin(w);
        return (void *)&g_global_pseudo_storage;
    }

    engine_get_fns(&fns);
    if (!fns.dlopen) {
        weft_dlapi_error_set(w,
                             "weft_dlopen: engine dlopen API unavailable");
        loader_unlock();
        weft_runtime_ctx_unpin(w);
        return NULL;
    }
    rc = loader_make_path_aliases(w, path, &path_aliases);
    if (rc != WEFT_OK) {
        weft_dlapi_error_set(
            w,
            rc == WEFT_ERR_NOMEM
                ? "weft_dlopen: out of memory copying path"
                : "weft_dlopen: invalid library path '%s'", path);
        loader_unlock();
        weft_runtime_ctx_unpin(w);
        return NULL;
    }
    if (handle_closing_for_path_locked(st, &path_aliases)) {
        weft_dlapi_error_set(
            w, "weft_dlopen: library '%s' handle is closing/busy", path);
        loader_aliases_free(&path_aliases);
        loader_unlock();
        weft_runtime_ctx_unpin(w);
        return NULL;
    }
    rc = pending_open_add_locked(st, &path_aliases);
    if (rc != WEFT_OK) {
        weft_dlapi_error_set(w, "weft_dlopen: out of memory tracking open");
        loader_aliases_free(&path_aliases);
        loader_unlock();
        weft_runtime_ctx_unpin(w);
        return NULL;
    }
    loader_unlock();

    /* Engine hook/guest execution with no module lock held (only the
     * lock-free active pin protects lifecycle). */
    weft_runtime_lock_order_require_none("engine dlopen");
    handle = fns.dlopen(e, path, flags);
    if (!handle) {
        const char *detail = fns.dlerror ? fns.dlerror(e) : NULL;
        char versions[512];
        if (weft_loader_elf_required_versions(path, versions,
                                              sizeof(versions)) > 0) {
            weft_dlapi_error_set(
                w,
                "weft_dlopen: failed to load library '%s': %s "
                "(required symbol versions: %s)",
                path, detail_or_default(detail), versions);
        } else {
            weft_dlapi_set_dlopen_error(w, path, detail_or_default(detail));
        }
        loader_lock();
        pending_open_remove_locked(st, &path_aliases);
        loader_unlock();
        loader_aliases_free(&path_aliases);
        weft_runtime_ctx_unpin(w);
        return NULL;
    }
    rc = fixup_ifunc_slots(w, e, handle, flags, &fns);
    if (rc != WEFT_OK) {
        const char *detail = fns.dlerror ? fns.dlerror(e) : NULL;
        int rb = loader_rollback_dlopen(w, e, &fns, handle);
        loader_lock();
        pending_open_remove_locked(st, &path_aliases);
        loader_unlock();
        loader_aliases_free(&path_aliases);
        if (rb == WEFT_OK) {
            weft_dlapi_error_set(
                w,
                "weft_dlopen: IFUNC eager fixup failed for '%s' (rc=%d): %s",
                path, rc, detail_or_default(detail));
        } else {
            weft_dlapi_error_set(
                w,
                "weft_dlopen: IFUNC eager fixup failed for '%s' (rc=%d): %s; "
                "rollback failed (rc=%d)", path, rc,
                detail_or_default(detail), rb);
        }
        weft_runtime_ctx_unpin(w);
        return NULL;
    }

    loader_lock();
    rc = state_handle_add_locked(st, handle, &path_aliases);
    if (rc == WEFT_OK) {
        /* Ensure the handle is present in the dl_api registry (idempotent for
         * repeated dlopen of the same handle). */
        rc = weft_dlapi_register_handle(w, handle);
        if (rc != WEFT_OK)
            (void)state_handle_release_locked(st, handle);
    }
    pending_open_remove_locked(st, &path_aliases);
    loader_unlock();
    if (rc != WEFT_OK) {
        int rb = loader_rollback_dlopen(w, e, &fns, handle);
        loader_aliases_free(&path_aliases);
        if (rc == WEFT_ERR_BUSY)
            weft_dlapi_error_set(w,
                                 "weft_dlopen: handle %p is closing/busy%s",
                                 handle,
                                 rb == WEFT_OK ? "" : " (rollback failed)");
        else if (rb == WEFT_OK)
            weft_dlapi_error_set(
                w, "weft_dlopen: out of memory registering handle %p",
                handle);
        else
            weft_dlapi_error_set(
                w,
                "weft_dlopen: out of memory registering handle %p; rollback "
                "failed (rc=%d)", handle, rb);
        weft_runtime_ctx_unpin(w);
        return NULL;
    }
    loader_aliases_free(&path_aliases);
    weft_dlapi_error_clear(w);
    weft_runtime_ctx_unpin(w);
    return handle;
}

int weft_dlclose(weft_ctx *w, void *handle)
{
    loader_ctx_state *st = NULL;
    loader_engine_fns fns;
    loader_handle_rec *rec;
    weft_engine *e;
    uint64_t claim_gen = 0;
    int rc;
    int pin_rc;
    int last_ref = 0;

    pin_rc = loader_ctx_pin(w, "weft_dlclose");
    if (pin_rc != WEFT_OK)
        return pin_rc;

    loader_lock();
    rc = prepare_ctx_locked(w, "weft_dlclose", &st);
    if (rc != WEFT_OK) {
        loader_unlock();
        weft_runtime_ctx_unpin(w);
        return rc;
    }
    weft_dlapi_error_clear(w);

    if (!handle) {
        weft_dlapi_error_set(w, "weft_dlclose: handle is NULL");
        loader_unlock();
        weft_runtime_ctx_unpin(w);
        return WEFT_ERR_INVALID;
    }
    if (handle_is_pseudo(handle)) {
        if (st->pseudo_refs == 0) {
            weft_dlapi_error_set(
                w, "weft_dlclose: unknown or already closed global handle %p",
                handle);
            loader_unlock();
            weft_runtime_ctx_unpin(w);
            return WEFT_ERR_NOT_FOUND;
        }
        if (st->pseudo_active != 0) {
            weft_dlapi_error_set(
                w, "weft_dlclose: global handle %p is busy", handle);
            loader_unlock();
            weft_runtime_ctx_unpin(w);
            return WEFT_ERR_BUSY;
        }
        st->pseudo_refs--;
        if (st->pseudo_refs == 0) {
            weft_dlapi_unregister_handle(w, &g_global_pseudo_storage);
            last_ref = 1;
        }
        weft_dlapi_error_clear(w);
        if (last_ref)
            weft_api_signature_invalidate_handle(
                w, (void *)&g_global_pseudo_storage);
        loader_unlock();
        weft_runtime_ctx_unpin(w);
        return WEFT_OK;
    }

    rc = weft_dlapi_validate_handle(w, handle, NULL, 0);
    if (rc != WEFT_OK) {
        weft_dlapi_error_set(w,
                             "weft_dlclose: unknown or already closed handle %p",
                             handle);
        loader_unlock();
        weft_runtime_ctx_unpin(w);
        return rc;
    }
    rec = state_handle_find_locked(st, handle);
    if (!rec || rec->closing) {
        weft_dlapi_error_set(w,
                             "weft_dlclose: unknown or already closed handle %p",
                             handle);
        loader_unlock();
        weft_runtime_ctx_unpin(w);
        return WEFT_ERR_NOT_FOUND;
    }
    if (rec->active != 0) {
        weft_dlapi_error_set(w, "weft_dlclose: handle %p is busy", handle);
        loader_unlock();
        weft_runtime_ctx_unpin(w);
        return WEFT_ERR_BUSY;
    }
    if (pending_open_blocks_close_locked(st, rec)) {
        weft_dlapi_error_set(
            w, "weft_dlclose: library for handle %p is being opened", handle);
        loader_unlock();
        weft_runtime_ctx_unpin(w);
        return WEFT_ERR_BUSY;
    }
    rec->closing = 1;
    claim_gen = st->generation;
    /* Last reference: tombstone this handle's stubs before guest fini/library
     * unload runs so no call can enter code about to be unmapped. */
    if (rec->refs <= 1)
        last_ref = 1;

    e = w->engine;
    engine_get_fns(&fns);
    if (!fns.dlclose) {
        rec->closing = 0;
        weft_dlapi_error_set(w,
                             "weft_dlclose: engine dlclose API unavailable");
        loader_unlock();
        weft_runtime_ctx_unpin(w);
        return WEFT_ERR_NOT_INIT;
    }
    loader_unlock();

    /* Preflight outside loader_lock before invalidating this handle's stubs
     * or mutating any loader state. Any non-OK result is fail-closed and
     * leaves the handle fully usable and retryable. */
    if (fns.dlinfo) {
        int timeout_ms = WEFT_LOADER_PREFLIGHT_TIMEOUT_MS;
        weft_runtime_lock_order_require_none("engine dlclose preflight");
        int pf_rc = fns.dlinfo(e, handle,
                               WEFT_LOADER_ENGINE_DI_PREFLIGHT_DLCLOSE,
                               &timeout_ms);
        if (pf_rc != WEFT_OK) {
            const char *detail = fns.dlerror ? fns.dlerror(e) : NULL;
            loader_lock();
            rec = state_handle_find_locked(st, handle);
            if (rec)
                rec->closing = 0;
            loader_unlock();
            if (pf_rc == WEFT_ERR_BUSY)
                weft_dlapi_error_set(
                    w,
                    "weft_dlclose: handle %p is busy (active guest calls/guest "
                    "threads/TLS cleanup still active): %s", handle,
                    detail_or_default(detail));
            else
                weft_dlapi_error_set(
                    w, "weft_dlclose: preflight failed for handle %p: %s",
                    handle, detail_or_default(detail));
            weft_runtime_ctx_unpin(w);
            return pf_rc;
        }
    }
    /* Global/RTLD_DEFAULT stubs are invalidated by the actually unloaded ELF
     * ranges (not by whichever handle first resolved the symbol), so shared
     * dependencies stay usable until their final unload. Query outside
     * loader_lock before the commit starts. */
    loader_invalidate_unload_targets(w, e, &fns, handle);
    loader_lock();
    if (state_find_locked(w) != st || st->generation != claim_gen) {
        loader_unlock();
        if (fns.dlinfo) {
            int timeout_ms = WEFT_LOADER_PREFLIGHT_TIMEOUT_MS;
            (void)fns.dlinfo(e, handle,
                             WEFT_LOADER_ENGINE_DI_CANCEL_DLCLOSE,
                             &timeout_ms);
        }
        weft_runtime_ctx_unpin(w);
        weft_dlapi_error_set(
            w, "weft_dlclose: context changed while closing handle %p",
            handle);
        return WEFT_ERR_NOT_INIT;
    }
    rec = state_handle_find_locked(st, handle);
    if (!rec || !rec->closing) {
        loader_unlock();
        if (fns.dlinfo) {
            int timeout_ms = WEFT_LOADER_PREFLIGHT_TIMEOUT_MS;
            (void)fns.dlinfo(e, handle,
                             WEFT_LOADER_ENGINE_DI_CANCEL_DLCLOSE,
                             &timeout_ms);
        }
        weft_runtime_ctx_unpin(w);
        weft_dlapi_error_set(w,
                             "weft_dlclose: unknown or already closed handle %p",
                             handle);
        return WEFT_ERR_NOT_FOUND;
    }
    /* Last reference: tombstone this handle's stubs before guest fini/library
     * unload runs so no call can enter code about to be unmapped. Preflight
     * above already returned any BUSY before this irreversible step, and a
     * non-final close race (nelfs==0) commits without a second BUSY. */
    if (last_ref)
        weft_api_signature_invalidate_handle(w, handle);
    loader_unlock();

    /* Engine dlclose/guest fini runs outside loader_lock. */
    weft_runtime_lock_order_require_none("engine dlclose");
    rc = fns.dlclose(e, handle);

    loader_lock();
    if (state_find_locked(w) != st || st->generation != claim_gen) {
        loader_unlock();
        weft_runtime_ctx_unpin(w);
        weft_dlapi_error_set(
            w, "weft_dlclose: context changed while closing handle %p",
            handle);
        return WEFT_ERR_NOT_INIT;
    }
    rec = state_handle_find_locked(st, handle);
    if (rc != WEFT_OK) {
        if (rec)
            rec->closing = 0;
        loader_unlock();
        {
            const char *detail = fns.dlerror ? fns.dlerror(e) : NULL;
            weft_dlapi_error_set(
                w, "weft_dlclose: failed to close handle %p: %s", handle,
                detail_or_default(detail));
        }
        weft_runtime_ctx_unpin(w);
        return rc;
    }
    if (rec) {
        if (rec->refs > 1) {
            rec->refs--;
            rec->closing = 0;
        } else {
            (void)state_handle_release_locked(st, handle);
            weft_dlapi_unregister_handle(w, handle);
        }
    }
    loader_unlock();

    weft_dlapi_error_clear(w);
    weft_runtime_ctx_unpin(w);
    return WEFT_OK;
}

void *weft_dlsym(weft_ctx *w, void *handle, const char *name)
{
    loader_ctx_state *st = NULL;
    void *result = NULL;
    int rc;
    int pin_rc;
    int claimed = 0;
    int claimed_pseudo = 0;
    uint64_t claim_gen = 0;
    void *normalized = handle;

    pin_rc = loader_ctx_pin(w, "weft_dlsym");
    if (pin_rc != WEFT_OK)
        return NULL;

    loader_lock();
    rc = prepare_ctx_locked(w, "weft_dlsym", &st);
    if (rc != WEFT_OK) {
        loader_unlock();
        weft_runtime_ctx_unpin(w);
        return NULL;
    }
    if (!name || !name[0]) {
        weft_dlapi_error_clear(w);
        weft_dlapi_error_set(w, "weft_dlsym: symbol name is NULL or empty");
        loader_unlock();
        weft_runtime_ctx_unpin(w);
        return NULL;
    }
    if (handle_is_pseudo(handle)) {
        if (st->pseudo_refs == 0) {
            weft_dlapi_error_set(w, "weft_dlsym: global handle is closed");
            loader_unlock();
            weft_runtime_ctx_unpin(w);
            return NULL;
        }
        st->pseudo_active++;
        claimed_pseudo = 1;
        claim_gen = st->generation;
        normalized = NULL;
    } else if (handle == NULL || handle == RTLD_DEFAULT) {
        normalized = NULL;
    } else if (handle == RTLD_NEXT) {
        normalized = RTLD_NEXT;
    } else {
        rc = weft_dlapi_validate_handle(w, handle, NULL, 0);
        if (rc != WEFT_OK) {
            weft_dlapi_error_clear(w);
            weft_dlapi_error_set(w, "weft_dlsym: unknown or closed handle %p",
                                 handle);
            loader_unlock();
            weft_runtime_ctx_unpin(w);
            return NULL;
        }
        rc = state_handle_claim_locked(st, handle, &claim_gen);
        if (rc != WEFT_OK) {
            weft_dlapi_error_clear(w);
            weft_dlapi_error_set(w,
                                 rc == WEFT_ERR_BUSY
                                     ? "weft_dlsym: handle %p is busy"
                                     : "weft_dlsym: unknown or closed handle %p",
                                 handle);
            loader_unlock();
            weft_runtime_ctx_unpin(w);
            return NULL;
        }
        claimed = 1;
        normalized = handle;
    }
    loader_unlock();

    rc = resolve_symbol_for_ctx(w, normalized, name, &result);

    if (claimed || claimed_pseudo) {
        loader_lock();
        if (state_find_locked(w) == st && st->generation == claim_gen) {
            if (claimed)
                state_handle_unclaim_locked(st, handle);
            if (claimed_pseudo && st->pseudo_active > 0)
                st->pseudo_active--;
        }
        loader_unlock();
    }
    if (rc == WEFT_OK)
        weft_dlapi_error_clear(w);
    weft_runtime_ctx_unpin(w);
    return rc == WEFT_OK ? result : NULL;
}

int weft_dlinfo(weft_ctx *w, void *handle, int request, void *arg)
{
    loader_ctx_state *st = NULL;
    uint64_t claim_gen = 0;
    int claimed = 0;
    int rc;
    int pin_rc;

    pin_rc = loader_ctx_pin(w, "weft_dlinfo");
    if (pin_rc != WEFT_OK)
        return pin_rc;

    loader_lock();
    rc = prepare_ctx_locked(w, "weft_dlinfo", &st);
    if (rc != WEFT_OK) {
        loader_unlock();
        weft_runtime_ctx_unpin(w);
        return rc;
    }
    if (handle_is_pseudo(handle)) {
        if (st->pseudo_refs == 0) {
            weft_dlapi_error_set(w, "weft_dlinfo: global handle is closed");
            loader_unlock();
            weft_runtime_ctx_unpin(w);
            return WEFT_ERR_NOT_FOUND;
        }
        weft_dlapi_error_clear(w);
        weft_dlapi_error_set(
            w, "weft_dlinfo: global pseudo-handle %p has no link map", handle);
        loader_unlock();
        weft_runtime_ctx_unpin(w);
        return WEFT_ERR_UNSUPPORTED;
    }
    if (handle != NULL) {
        rc = weft_dlapi_validate_handle(w, handle, NULL, 0);
        if (rc == WEFT_OK)
            rc = state_handle_claim_locked(st, handle, &claim_gen);
        if (rc != WEFT_OK) {
            weft_dlapi_error_set(w,
                                 "weft_dlinfo: unknown or closed handle %p",
                                 handle);
            loader_unlock();
            weft_runtime_ctx_unpin(w);
            return rc;
        }
        claimed = 1;
    }
    loader_unlock();

    rc = weft_dlapi_dlinfo(w, handle, request, arg);

    if (claimed) {
        loader_lock();
        if (state_find_locked(w) == st && st->generation == claim_gen)
            state_handle_unclaim_locked(st, handle);
        loader_unlock();
    }
    weft_runtime_ctx_unpin(w);
    return rc;
}

/* Per-context teardown hook called from weft_runtime_ctx_teardown() during
 * weft_unload. Closes any libraries still referenced by this context, removes
 * handles and hooks from dl_api, and releases the per-context loader state.
 * Engine dlclose/guest fini is executed outside loader_lock. */
void weft_loader_ctx_destroy(weft_ctx *w)
{
    loader_ctx_state **link;
    loader_ctx_state *st = NULL;
    loader_engine_fns fns;
    loader_handle_rec *handles = NULL;
    size_t handle_count = 0;
    unsigned pseudo_refs = 0;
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
        handles = st->handles;
        handle_count = st->handle_count;
        pseudo_refs = st->pseudo_refs;
        st->handles = NULL;
        st->handle_count = 0;
        st->handle_cap = 0;
        for (i = 0; i < st->pending_count; i++)
            loader_aliases_free(&st->pending_opens[i].aliases);
        free(st->pending_opens);
        st->pending_opens = NULL;
        st->pending_count = 0;
        st->pending_cap = 0;
    }
    memset(&fns, 0, sizeof(fns));
    e = w->engine;
    if (e)
        engine_get_fns(&fns);
    loader_unlock();

    /* Quiesce dl_api ops before releasing ops.user (loader_ctx_state). */
    weft_dlapi_clear_ops(w);
    free(st);
    weft_runtime_lock_order_require_none("loader teardown dlclose");
    for (i = 0; i < handle_count; i++) {
        void *h = handles[i].handle;
        unsigned refs = handles[i].refs;
        loader_aliases_free(&handles[i].aliases);
        weft_dlapi_unregister_handle(w, h);
        if (e && fns.dlclose) {
            while (refs > 0) {
                if (fns.dlclose(e, h) != WEFT_OK)
                    break;
                refs--;
            }
        }
    }
    free(handles);
    if (pseudo_refs > 0)
        weft_dlapi_unregister_handle(w, &g_global_pseudo_storage);
}

void weft_loader_after_fork(void)
{
    pthread_mutexattr_t attr;
    loader_ctx_state *st;

    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&g_loader_lock, &attr);
    pthread_mutexattr_destroy(&attr);
    /* Fork child is single-threaded: clear in-flight handle claims inherited
     * from vanished threads so dlclose is not blocked forever with BUSY. */
    for (st = g_ctx_states; st != NULL; st = st->next) {
        size_t i;
        st->pseudo_active = 0;
        for (i = 0; i < st->pending_count; i++)
            loader_aliases_free(&st->pending_opens[i].aliases);
        st->pending_count = 0;
        for (i = 0; i < st->handle_count; i++) {
            st->handles[i].active = 0;
            st->handles[i].closing = 0;
        }
    }
}
