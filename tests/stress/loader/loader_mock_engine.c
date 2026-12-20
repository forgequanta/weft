/*
 * Thread-safe mock libweft-engine.so for the pure-Weft loader lifecycle
 * stress fixture (stress_mock_lifecycle.c).
 *
 * Compiled at test runtime with the host cc (not the sanitized core) and
 * placed beside a copied test binary so deterministic $ORIGIN engine loading
 * works under ASan+UBSan, TSan and plain builds. Tracks per-handle reference
 * counts, close-failure injection and entry ownership so the production
 * loader close-failure/stub-retention and reload paths are exercised without
 * the unsanitized box64 engine.
 */
#define _GNU_SOURCE 1
#include "weft_engine.h"
#include "weft_engine_protocol.h"

#include <dlfcn.h>
#include <limits.h>
#include <link.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define MOCK_HANDLE_COUNT 8
#define MOCK_ID_A 0
#define MOCK_ID_B 1
#define MOCK_ID_C 2
#define MOCK_ID_U 3
#define MOCK_ID_T0 4

static int g_tokens[MOCK_HANDLE_COUNT];
static _Atomic int g_refs[MOCK_HANDLE_COUNT];
static _Atomic int g_nodelete[MOCK_HANDLE_COUNT];
static _Atomic int g_gnuunique[MOCK_HANDLE_COUNT];
static _Atomic int g_fail[MOCK_HANDLE_COUNT];
static _Atomic int g_fail_linkmap;
static _Atomic int g_fail_call;
static _Atomic int g_ifunc_linkmap_enabled;
static char g_ifunc_guest_path[PATH_MAX];
static struct link_map g_ifunc_linkmap;
static _Atomic int g_call_calls;
static _Atomic int g_cleanup_calls;
static _Atomic int g_init_calls;
static _Atomic int g_dlopen_calls;
static _Atomic int g_dlclose_calls;
static _Atomic int g_find_owner_calls;

static int g_engine_tok;
static int g_bridge_tok;

static int token_index(void *h)
{
    for (int i = 0; i < MOCK_HANDLE_COUNT; i++) {
        if (h == (void *)&g_tokens[i])
            return i;
    }
    return -1;
}

static void *token_handle(int i)
{
    return (i >= 0 && i < MOCK_HANDLE_COUNT)
               ? (void *)&g_tokens[i]
               : NULL;
}

static int path_index(const char *p)
{
    if (p == NULL)
        return -1;
    if (strstr(p, "A.so") != NULL)
        return MOCK_ID_A;
    if (strstr(p, "B.so") != NULL)
        return MOCK_ID_B;
    if (strstr(p, "C.so") != NULL)
        return MOCK_ID_C;
    if (strstr(p, "U.so") != NULL)
        return MOCK_ID_U;
    for (int i = 0; i < 4; i++) {
        char needle[16];
        needle[0] = 'T';
        needle[1] = (char)('0' + i);
        needle[2] = '.';
        needle[3] = 's';
        needle[4] = 'o';
        needle[5] = '\0';
        if (strstr(p, needle) != NULL)
            return MOCK_ID_T0 + i;
    }
    return -1;
}

static int id_mapped(int id)
{
    if (id < 0 || id >= MOCK_HANDLE_COUNT)
        return 0;
    if (atomic_load_explicit(&g_refs[id], memory_order_acquire) > 0)
        return 1;
    if (atomic_load_explicit(&g_nodelete[id], memory_order_acquire) ||
        atomic_load_explicit(&g_gnuunique[id], memory_order_acquire))
        return 1;
    return 0;
}

static void *entry_for(int id, const char *n)
{
    unsigned char c = (unsigned char)(n != NULL && n[0] ? n[0] : '?');
    return (void *)(uintptr_t)(0x100000u + (unsigned)id * 0x10000u + c);
}

static int entry_owner_id(const void *e)
{
    uintptr_t v = (uintptr_t)e;
    if (v < 0x100000u)
        return -1;
    int id = (int)((v - 0x100000u) / 0x10000u);
    return (id >= 0 && id < MOCK_HANDLE_COUNT) ? id : -1;
}

static int symbol_default_id(const char *n)
{
    if (n == NULL)
        return -1;
    if (strstr(n, "alpha") != NULL)
        return MOCK_ID_A;
    if (strstr(n, "beta") != NULL)
        return MOCK_ID_B;
    if (strstr(n, "gamma") != NULL)
        return MOCK_ID_C;
    if (strstr(n, "unique") != NULL)
        return MOCK_ID_U;
    return -1;
}

int weft_engine_init(const weft_engine_config *cfg, weft_engine **out)
{
    (void)cfg;
    if (out == NULL)
        return WEFT_ERR_INVALID;
    atomic_fetch_add_explicit(&g_init_calls, 1, memory_order_relaxed);
    atomic_store_explicit(&g_gnuunique[MOCK_ID_U], 1,
                          memory_order_release);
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
    int id = path_index(path);
    (void)e;
    if (id < 0)
        return NULL;
    atomic_fetch_add_explicit(&g_dlopen_calls, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_refs[id], 1, memory_order_release);
    if (mode & RTLD_NODELETE)
        atomic_store_explicit(&g_nodelete[id], 1, memory_order_release);
    return token_handle(id);
}

void *weft_engine_dlsym(weft_engine *e, void *handle, const char *name)
{
    int id;
    (void)e;
    if (handle == NULL)
        id = symbol_default_id(name);
    else
        id = token_index(handle);
    if (id < 0 || !id_mapped(id))
        return NULL;
    return entry_for(id, name);
}

int weft_engine_dlclose(weft_engine *e, void *handle)
{
    int id = token_index(handle);
    int refs;
    (void)e;
    if (id < 0)
        return WEFT_ERR_NOT_FOUND;
    atomic_fetch_add_explicit(&g_dlclose_calls, 1, memory_order_relaxed);
    if (atomic_load_explicit(&g_fail[id], memory_order_acquire))
        return WEFT_ERR_IO;
    refs = atomic_load_explicit(&g_refs[id], memory_order_acquire);
    if (refs <= 0)
        return WEFT_ERR_NOT_FOUND;
    atomic_fetch_sub_explicit(&g_refs[id], 1, memory_order_release);
    return WEFT_OK;
}

int weft_engine_dlinfo(weft_engine *e, void *handle, int req, void *arg)
{
    (void)e;
    if ((unsigned)req == (unsigned)WEFT_ENGINE_PROTOCOL_FIND_OWNER) {
        weft_engine_find_owner_request *r =
            (weft_engine_find_owner_request *)arg;
        int id;
        atomic_fetch_add_explicit(&g_find_owner_calls, 1,
                                  memory_order_relaxed);
        if (r == NULL ||
            !weft_engine_protocol_header_valid(&r->header, sizeof(*r)))
            return WEFT_ERR_INVALID;
        r->owner = NULL;
        r->result_flags = 0;
        id = entry_owner_id(r->entry);
        if (id < 0)
            return WEFT_ERR_NOT_FOUND;
        if (atomic_load_explicit(&g_refs[id], memory_order_acquire) > 0) {
            r->owner = token_handle(id);
            return WEFT_OK;
        }
        if (atomic_load_explicit(&g_nodelete[id], memory_order_acquire) ||
            atomic_load_explicit(&g_gnuunique[id], memory_order_acquire)) {
            r->result_flags = WEFT_ENGINE_FIND_OWNER_RESULT_RETAINED;
            return WEFT_OK;
        }
        return WEFT_ERR_NOT_FOUND;
    }
    if (req == RTLD_DI_LINKMAP) {
        struct link_map **out = (struct link_map **)arg;
        (void)handle;
        if (atomic_load_explicit(&g_fail_linkmap, memory_order_acquire))
            return WEFT_ERR_IO;
        if (out == NULL)
            return WEFT_OK;
        if (atomic_load_explicit(&g_ifunc_linkmap_enabled,
                                 memory_order_acquire)) {
            memset(&g_ifunc_linkmap, 0, sizeof(g_ifunc_linkmap));
            g_ifunc_linkmap.l_addr = 0x2000000u;
            g_ifunc_linkmap.l_name = g_ifunc_guest_path;
            *out = &g_ifunc_linkmap;
        } else {
            *out = NULL;
        }
        return WEFT_OK;
    }
    (void)handle;
    return WEFT_ERR_UNSUPPORTED;
}

const char *weft_engine_dlerror(weft_engine *e)
{
    (void)e;
    return "mock loader engine error";
}

int weft_engine_call(weft_engine *e, void *entry, weft_guest_regs *regs)
{
    (void)e;
    (void)entry;
    atomic_fetch_add_explicit(&g_call_calls, 1, memory_order_relaxed);
    if (atomic_load_explicit(&g_fail_call, memory_order_acquire)) {
        if (regs != NULL)
            regs->rax = 0;
        return WEFT_ERR_INVALID;
    }
    if (regs != NULL)
        regs->rax = 123;
    return WEFT_OK;
}

void *weft_engine_make_callback_bridge(weft_engine *e, const void *host_entry,
                                       const char *signature, uint32_t token)
{
    (void)e;
    (void)host_entry;
    (void)signature;
    (void)token;
    return (void *)&g_bridge_tok;
}

int weft_engine_set_symbol_resolver(weft_engine *e, void *fn, void *user)
{
    (void)e;
    (void)fn;
    (void)user;
    return WEFT_OK;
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
void mock_loader_reset(void)
{
    for (int i = 0; i < MOCK_HANDLE_COUNT; i++) {
        atomic_store_explicit(&g_refs[i], 0, memory_order_release);
        atomic_store_explicit(&g_nodelete[i], 0, memory_order_release);
        atomic_store_explicit(&g_fail[i], 0, memory_order_release);
    }
    atomic_store_explicit(&g_gnuunique[MOCK_ID_U], 1, memory_order_release);
    atomic_store_explicit(&g_fail_linkmap, 0, memory_order_release);
    atomic_store_explicit(&g_fail_call, 0, memory_order_release);
    atomic_store_explicit(&g_ifunc_linkmap_enabled, 0,
                          memory_order_release);
    g_ifunc_guest_path[0] = '\0';
    atomic_store_explicit(&g_call_calls, 0, memory_order_relaxed);
    atomic_store_explicit(&g_cleanup_calls, 0, memory_order_relaxed);
    atomic_store_explicit(&g_init_calls, 0, memory_order_relaxed);
    atomic_store_explicit(&g_dlopen_calls, 0, memory_order_relaxed);
    atomic_store_explicit(&g_dlclose_calls, 0, memory_order_relaxed);
    atomic_store_explicit(&g_find_owner_calls, 0, memory_order_relaxed);
}

void *mock_loader_handle_a(void) { return token_handle(MOCK_ID_A); }
void *mock_loader_handle_b(void) { return token_handle(MOCK_ID_B); }
void *mock_loader_handle_c(void) { return token_handle(MOCK_ID_C); }
void *mock_loader_handle_u(void) { return token_handle(MOCK_ID_U); }
void *mock_loader_handle_t(int i)
{
    return token_handle(MOCK_ID_T0 + i);
}

int mock_loader_refs(void *h)
{
    int id = token_index(h);
    return id >= 0 ? atomic_load_explicit(&g_refs[id], memory_order_acquire)
                   : 0;
}

void mock_loader_set_fail(void *h, int fail)
{
    int id = token_index(h);
    if (id >= 0)
        atomic_store_explicit(&g_fail[id], fail ? 1 : 0,
                              memory_order_release);
}

void mock_loader_set_fail_linkmap(int fail)
{
    atomic_store_explicit(&g_fail_linkmap, fail ? 1 : 0,
                          memory_order_release);
}

void mock_loader_set_call_fail(int fail)
{
    atomic_store_explicit(&g_fail_call, fail ? 1 : 0, memory_order_release);
}

void mock_loader_set_ifunc_guest(const char *path)
{
    atomic_store_explicit(&g_ifunc_linkmap_enabled, 0,
                          memory_order_release);
    if (path != NULL && path[0] != '\0') {
        snprintf(g_ifunc_guest_path, sizeof(g_ifunc_guest_path), "%s", path);
        atomic_store_explicit(&g_ifunc_linkmap_enabled, 1,
                              memory_order_release);
    } else {
        g_ifunc_guest_path[0] = '\0';
    }
}

int mock_loader_call_calls(void)
{
    return atomic_load_explicit(&g_call_calls, memory_order_relaxed);
}

int mock_loader_cleanup_calls(void)
{
    return atomic_load_explicit(&g_cleanup_calls, memory_order_relaxed);
}

int mock_loader_init_calls(void)
{
    return atomic_load_explicit(&g_init_calls, memory_order_relaxed);
}

int mock_loader_dlopen_calls(void)
{
    return atomic_load_explicit(&g_dlopen_calls, memory_order_relaxed);
}
