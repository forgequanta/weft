/* Signature-aware method stub generation and per-context cache (task 3.7).
 *
 * Host-callable stubs are ordinary per-stub libffi closures (3.4). Each
 * closure callback packs host arguments into an x86_64 SysV guest frame (3.3),
 * invokes the injected engine call hook, and unpacks the guest return value
 * back into host ABI return form. Cache keys are (ctx, entry, signature,
 * owning handle). Invalidation/dlclose/unload unlinks matching records and
 * frees their closures, parsed signatures and records; stale pointers are
 * caller UB and are not kept alive or tombstoned.
 */
#include "api/signature_api.h"

#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "abi/classify.h"
#include "abi/weft_abi.h"
#include "loader/dl_api.h"
#include "runtime/weft_runtime.h"
#include "sig/weft_sig.h"
#include "stub/weft_stub.h"

#define WEFT_API_RET_TLS_SIZE 4096u
/* Small on-stack preparation buffer for exact stack-argument payloads; larger
 * signatures allocate only their exact stack_cap+alignment bytes and the
 * engine places them on the guarded per-thread guest stack. */
#define WEFT_API_STACK_LOCAL_SIZE (2048u + 32u)

typedef struct api_ctx api_ctx;
typedef struct api_stub_rec api_stub_rec;

struct api_stub_rec {
    api_ctx *state;
    weft_ctx *w;
    void *entry;
    void *owner_handle;      /* owning dlopen handle for dlsym_with_signature */
    int global_owner;        /* created via RTLD_DEFAULT/global lookup */
    char *sig_str;
    weft_sig_parsed *sig;
    weft_stub_closure *closure; /* per-stub libffi closure */
    void *code;                 /* closure entry */
    _Atomic int alive;
    unsigned long generation;
    struct api_stub_rec *next_in_cache;
    struct api_stub_rec *next_retired;
};

struct api_ctx {
    weft_ctx *w;
    weft_api_signature_ops ops;
    unsigned long generation;
    uint64_t serial;         /* monotonic state-instance token (ABA guard) */
    api_stub_rec *stubs;
    unsigned active_ops;     /* copied ops hooks currently executing */
    int clearing_ops;        /* quiesce gate for set/clear ops */
    int initialized;
};

static pthread_mutex_t g_api_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_api_cond = PTHREAD_COND_INITIALIZER;

static void api_lock(void)
{
    weft_runtime_lock_order_enter(WEFT_LOCK_LEVEL_MODULE);
    pthread_mutex_lock(&g_api_lock);
}

static void api_unlock(void)
{
    pthread_mutex_unlock(&g_api_lock);
    weft_runtime_lock_order_leave();
}

static api_ctx g_api_state;
static uint64_t g_api_state_serial = 0;

static void free_record_partial(api_stub_rec *rec);
static int stub_closure_body(void *userdata, const weft_abi_value *args,
                             size_t arg_count, weft_abi_value *ret,
                             char *errbuf, size_t errlen);

/* Per-thread transfer buffer for >16B aggregate closure returns: libffi
 * expects the callback's return pointer to stay valid until its closure
 * wrapper copies it immediately after our callback returns. */
static _Thread_local unsigned char g_ret_tls[WEFT_API_RET_TLS_SIZE];

static void api_error(weft_ctx *w, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    (void)weft_dlapi_error_set_v(w, fmt, ap);
    va_end(ap);
}

static void set_errbuf(char *errbuf, size_t errlen, const char *fmt, ...)
{
    if (errbuf != NULL && errlen > 0) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(errbuf, errlen, fmt, ap);
        va_end(ap);
    }
}

static char *dup_string(const char *s)
{
    size_t n = strlen(s) + 1;
    char *p = (char *)malloc(n);
    if (p != NULL)
        memcpy(p, s, n);
    return p;
}

static api_stub_rec *retire_stubs_locked(api_ctx *st);

static void reap_records(api_stub_rec *rec)
{
    while (rec != NULL) {
        api_stub_rec *next = rec->next_retired;
        rec->next_retired = NULL;
        free_record_partial(rec);
        rec = next;
    }
}

static api_ctx *find_state_locked(weft_ctx *w)
{
    if (!g_api_state.initialized || g_api_state.w != w)
        return NULL;
    return &g_api_state;
}

static void api_ops_release_locked(api_ctx *st)
{
    if (st == NULL)
        return;
    if (st->active_ops > 0)
        st->active_ops--;
    pthread_cond_broadcast(&g_api_cond);
}

/* Append a detached reclaim list to *head without losing records. */
static void reclaim_append(api_stub_rec **head, api_stub_rec *list)
{
    api_stub_rec *tail;
    if (head == NULL || list == NULL)
        return;
    tail = list;
    while (tail->next_retired != NULL)
        tail = tail->next_retired;
    tail->next_retired = *head;
    *head = list;
}

/* Caller holds g_api_lock. Unlink matching stubs from the cache, mark them
 * dead, and return their records ready to free (including closures) outside
 * the lock. */
static api_stub_rec *retire_stubs_filtered_locked(api_ctx *st, void *handle,
                                                  int match_handle)
{
    api_stub_rec **link = &st->stubs;
    api_stub_rec *reclaim = NULL;

    while (*link != NULL) {
        api_stub_rec *rec = *link;
        /* Explicit handle stubs are tied to the handle lifetime; global
         * RTLD_DEFAULT stubs are invalidated by actual ELF unload ranges. */
        if (match_handle &&
            (rec->global_owner == 1 || rec->owner_handle != handle)) {
            link = &rec->next_in_cache;
            continue;
        }
        *link = rec->next_in_cache;
        rec->next_in_cache = NULL;
        __atomic_store_n(&rec->alive, 0, __ATOMIC_RELEASE);
        rec->next_retired = reclaim;
        reclaim = rec;
    }
    return reclaim;
}

static api_stub_rec *retire_stubs_locked(api_ctx *st)
{
    return retire_stubs_filtered_locked(st, NULL, 0);
}

static api_stub_rec *retire_global_stubs_ranges_locked(
    api_ctx *st, const void *const *starts, const size_t *sizes, size_t count,
    int match_ranges)
{
    api_stub_rec **link = &st->stubs;
    api_stub_rec *reclaim = NULL;

    while (*link != NULL) {
        api_stub_rec *rec = *link;
        int retire = 0;
        if (rec->global_owner) {
            if (!match_ranges) {
                retire = 1;
            } else {
                uintptr_t entry = (uintptr_t)rec->entry;
                for (size_t i = 0; i < count; i++) {
                    uintptr_t base = (uintptr_t)starts[i];
                    size_t size = sizes[i];
                    if (size == 0 || base > UINTPTR_MAX - size)
                        continue;
                    if (entry >= base && entry < base + size) {
                        retire = 1;
                        break;
                    }
                }
            }
        }
        if (!retire) {
            link = &rec->next_in_cache;
            continue;
        }
        *link = rec->next_in_cache;
        rec->next_in_cache = NULL;
        __atomic_store_n(&rec->alive, 0, __ATOMIC_RELEASE);
        rec->next_retired = reclaim;
        reclaim = rec;
    }
    return reclaim;
}

/* Caller holds g_api_lock. The singleton API state is tied to the active
 * live context; no per-context heap node/list is maintained. */
static api_ctx *find_or_create_state_locked(weft_ctx *w, int *rc,
                                            api_stub_rec **reclaim_out)
{
    if (g_api_state.initialized && g_api_state.w != w) {
        api_stub_rec *rec = retire_stubs_locked(&g_api_state);
        if (reclaim_out != NULL)
            reclaim_append(reclaim_out, rec);
        memset(&g_api_state, 0, sizeof(g_api_state));
    }
    if (!g_api_state.initialized) {
        memset(&g_api_state, 0, sizeof(g_api_state));
        g_api_state.w = w;
        g_api_state.generation = 1;
        g_api_state.serial = ++g_api_state_serial;
        g_api_state.initialized = 1;
    }
    *rc = WEFT_OK;
    return &g_api_state;
}

void weft_api_signature_invalidate_stubs(weft_ctx *w)
{
    api_stub_rec *reclaim = NULL;
    if (w == NULL)
        return;
    api_lock();
    if (find_state_locked(w) != NULL) {
        reclaim = retire_stubs_locked(&g_api_state);
        g_api_state.generation++;
    }
    api_unlock();
    reap_records(reclaim);
}

/* Precise per-handle invalidation used by weft_dlclose when the last handle
 * reference is dropped: only stubs owned by that handle are released. */
void weft_api_signature_invalidate_handle(weft_ctx *w, void *handle)
{
    api_stub_rec *reclaim = NULL;
    if (w == NULL || handle == NULL)
        return;
    api_lock();
    if (find_state_locked(w) != NULL)
        reclaim = retire_stubs_filtered_locked(&g_api_state, handle, 1);
    api_unlock();
    reap_records(reclaim);
}

void weft_api_signature_invalidate_entries(weft_ctx *w,
                                           const void *const *starts,
                                           const size_t *sizes, size_t count)
{
    api_stub_rec *reclaim = NULL;
    if (w == NULL || starts == NULL || sizes == NULL || count == 0)
        return;
    api_lock();
    if (find_state_locked(w) != NULL)
        reclaim = retire_global_stubs_ranges_locked(&g_api_state, starts,
                                                    sizes, count, 1);
    api_unlock();
    reap_records(reclaim);
}

void weft_api_signature_invalidate_global_stubs(weft_ctx *w)
{
    api_stub_rec *reclaim = NULL;
    if (w == NULL)
        return;
    api_lock();
    if (find_state_locked(w) != NULL)
        reclaim = retire_global_stubs_ranges_locked(&g_api_state, NULL, NULL,
                                                    0, 0);
    api_unlock();
    reap_records(reclaim);
}

int weft_api_signature_set_ops(weft_ctx *w, const weft_api_signature_ops *ops)
{
    api_ctx *st;
    api_stub_rec *reclaim = NULL;
    int rc = WEFT_OK;

    if (w == NULL) {
        api_error(NULL, "weft_api_signature_set_ops: context is NULL");
        return WEFT_ERR_INVALID;
    }
    if (!weft_ctx_is_live(w)) {
        api_error(w,
                  "weft_api_signature_set_ops: context %p is unloaded or "
                  "invalid", (const void *)w);
        return WEFT_ERR_INVALID;
    }
    {
        int pin_rc = weft_runtime_ctx_pin(w);
        if (pin_rc != WEFT_OK) {
            api_error(w, "weft_api_signature_set_ops: context is closing/busy");
            return pin_rc;
        }
    }
    api_lock();
    st = find_or_create_state_locked(w, &rc, &reclaim);
    if (st == NULL) {
        api_unlock();
        weft_runtime_ctx_unpin(w);
        api_error(w, "weft_api_signature_set_ops: out of memory");
        return rc;
    }
    /* Quiesce contract: block new hook copies, wait for in-flight copied ops
     * hooks to finish, then swap/clear ops and bump generation before
     * returning so callers may free ops.user. */
    st->clearing_ops = 1;
    while (st->active_ops > 0)
        pthread_cond_wait(&g_api_cond, &g_api_lock);
    reclaim_append(&reclaim, retire_stubs_locked(st));
    if (ops != NULL)
        st->ops = *ops;
    else
        memset(&st->ops, 0, sizeof(st->ops));
    st->generation++;
    st->clearing_ops = 0;
    pthread_cond_broadcast(&g_api_cond);
    api_unlock();
    reap_records(reclaim);
    weft_runtime_ctx_unpin(w);
    return WEFT_OK;
}

int weft_api_signature_clear_ops(weft_ctx *w)
{
    return weft_api_signature_set_ops(w, NULL);
}

void weft_api_signature_ctx_destroy(weft_ctx *w)
{
    api_stub_rec *reclaim = NULL;
    if (w == NULL)
        return;
    api_lock();
    if (g_api_state.initialized && g_api_state.w == w) {
        g_api_state.clearing_ops = 1;
        while (g_api_state.active_ops > 0)
            pthread_cond_wait(&g_api_cond, &g_api_lock);
        reclaim = retire_stubs_locked(&g_api_state);
        g_api_state.generation++;
        memset(&g_api_state, 0, sizeof(g_api_state));
        pthread_cond_broadcast(&g_api_cond);
    }
    api_unlock();
    reap_records(reclaim);
    weft_stub_cif_cache_clear();
}

static int compute_stack_capacity(const weft_sig_parsed *sig, size_t *out_cap,
                                  char *errbuf, size_t errlen)
{
    size_t cap = 64;
    size_t i;

    for (i = 0; i < sig->arg_count; i++) {
        weft_abi_type_info info;
        size_t rounded, add;
        int rc = weft_abi_layout_type(&sig->args[i], &info, errbuf, errlen);
        if (rc != WEFT_OK)
            return rc;
        if (info.size > SIZE_MAX - 15) {
            set_errbuf(errbuf, errlen, "stub: stack size overflow");
            return WEFT_ERR_INVALID;
        }
        rounded = (info.size + 15u) & ~(size_t)15u;
        if (rounded > SIZE_MAX - 16) {
            set_errbuf(errbuf, errlen, "stub: stack size overflow");
            return WEFT_ERR_INVALID;
        }
        add = rounded + 16u;
        if (cap > SIZE_MAX - add) {
            set_errbuf(errbuf, errlen, "stub: stack size overflow");
            return WEFT_ERR_INVALID;
        }
        cap += add;
    }
    /* Keep a reasonable minimum so test/mock inspection of a small stack
     * area is always in-bounds; also satisfies 16-byte alignment slack. */
    if (cap < 512)
        cap = 512;
    *out_cap = cap;
    return WEFT_OK;
}

typedef struct stub_boundary_s {
    api_ctx *ops_state;
    weft_ctx *w;
    int ops_pinned;
    int ctx_pinned;
    int errno_swapped;
} stub_boundary_t;

static void stub_boundary_cleanup(void *arg)
{
    stub_boundary_t *cs = (stub_boundary_t *)arg;
    if (!cs)
        return;
    if (cs->ops_pinned && cs->ops_state != NULL) {
        cs->ops_pinned = 0;
        api_lock();
        api_ops_release_locked(cs->ops_state);
        api_unlock();
    }
    if (cs->ctx_pinned && cs->w != NULL) {
        cs->ctx_pinned = 0;
        weft_runtime_ctx_unpin(cs->w);
    }
    if (cs->errno_swapped) {
        int swapped = cs->errno_swapped;
        cs->errno_swapped = 0;
        weft_errno_host_leave(swapped);
    }
}

static int stub_closure_body_impl(void *userdata, const weft_abi_value *args,
                                  size_t arg_count, weft_abi_value *ret,
                                  char *errbuf, size_t errlen,
                                  stub_boundary_t *cs)
{
    api_stub_rec *rec = (api_stub_rec *)userdata;
    weft_api_signature_ops ops;
    int have_ops = 0;
    weft_x64_type_class ret_class;
    void *sret_buf = NULL;
    size_t sret_size = 0;
    int sret_via_ops = 0;
    unsigned char stack_local[WEFT_API_STACK_LOCAL_SIZE]
        __attribute__((aligned(16)));
    unsigned char *stack_alloc = NULL;
    unsigned char *caller_base;
    weft_x64_call_frame frame;
    weft_guest_regs regs;
    unsigned char x87_ret[16];
    size_t stack_cap = 0;
    int rc = WEFT_OK;
    int i;
    api_ctx *ops_state = NULL;
    int ops_pinned = 0;
    int ctx_pinned = 0;

    if (ret != NULL) {
        memset(ret, 0, sizeof(*ret));
        ret->kind = WEFT_ABI_VALUE_VOID;
    }
    if (errbuf != NULL && errlen > 0)
        errbuf[0] = '\0';

    if (rec == NULL) {
        set_errbuf(errbuf, errlen, "stub: invalid closure record");
        return WEFT_ERR_NOT_INIT;
    }
    if (cs != NULL)
        cs->w = rec->w;
    if (__atomic_load_n(&rec->alive, __ATOMIC_ACQUIRE) == 0) {
        set_errbuf(errbuf, errlen, "stub: invalidated or unloaded");
        rc = WEFT_ERR_NOT_INIT;
        goto done;
    }

    if (weft_runtime_ctx_pin(rec->w) != WEFT_OK) {
        set_errbuf(errbuf, errlen, "stub: context is closing or unloaded");
        rc = WEFT_ERR_NOT_INIT;
        goto done;
    }
    ctx_pinned = 1;
    if (cs != NULL)
        cs->ctx_pinned = 1;

    api_lock();
    if (__atomic_load_n(&rec->alive, __ATOMIC_ACQUIRE) != 0 &&
        rec->state != NULL && rec->state->generation == rec->generation &&
        !rec->state->clearing_ops) {
        ops = rec->state->ops;
        ops_state = rec->state;
        ops_state->active_ops++;
        ops_pinned = 1;
        if (cs != NULL) {
            cs->ops_state = ops_state;
            cs->ops_pinned = 1;
        }
        have_ops = 1;
    }
    api_unlock();
    if (!have_ops) {
        set_errbuf(errbuf, errlen, "stub: invalidated or unloaded");
        rc = WEFT_ERR_NOT_INIT;
        goto done;
    }
    if (ops.engine_call == NULL) {
        set_errbuf(errbuf, errlen, "stub: engine call hook not configured");
        api_error(rec->w, "weft_method_stub: engine call hook not configured");
        rc = WEFT_ERR_NOT_INIT;
        goto done;
    }
    if (arg_count != rec->sig->arg_count) {
        set_errbuf(errbuf, errlen,
                   "stub: argument count mismatch (got %zu, want %zu)",
                   arg_count, rec->sig->arg_count);
        api_error(rec->w, "%s", errbuf);
        rc = WEFT_ERR_INVALID;
        goto done;
    }

    memset(&ret_class, 0, sizeof(ret_class));
    rc = weft_x64_classify_type(&rec->sig->ret, &ret_class, errbuf, errlen);
    if (rc != WEFT_OK) {
        api_error(rec->w, "%s", errbuf[0] ? errbuf : "stub: return classify failed");
        goto done;
    }
    if (ret_class.is_memory) {
        sret_size = ret_class.size;
        if (ops.alloc_sret != NULL && ops.free_sret != NULL) {
            sret_buf = ops.alloc_sret(rec->w, sret_size, ops.user);
            sret_via_ops = 1;
        } else {
            sret_buf = calloc(1, sret_size > 0 ? sret_size : 1);
        }
        if (sret_buf == NULL) {
            set_errbuf(errbuf, errlen,
                       "stub: out of memory allocating sret buffer");
            api_error(rec->w, "%s", errbuf);
            rc = WEFT_ERR_NOMEM;
            goto done;
        }
    }

    rc = compute_stack_capacity(rec->sig, &stack_cap, errbuf, errlen);
    if (rc != WEFT_OK) {
        api_error(rec->w, "%s", errbuf[0] ? errbuf : "stub: stack size error");
        goto done;
    }
    if (stack_cap > SIZE_MAX - 32u) {
        set_errbuf(errbuf, errlen, "stub: stack size overflow");
        api_error(rec->w, "%s", errbuf);
        rc = WEFT_ERR_INVALID;
        goto done;
    }
    {
        unsigned char *stack_base;
        uintptr_t aligned;

        if (stack_cap + 32u <= sizeof(stack_local)) {
            stack_base = stack_local;
        } else {
            stack_alloc = (unsigned char *)malloc(stack_cap + 32u);
            if (stack_alloc == NULL) {
                set_errbuf(errbuf, errlen,
                           "stub: out of memory preparing stack arguments");
                api_error(rec->w, "%s", errbuf);
                rc = WEFT_ERR_NOMEM;
                goto done;
            }
            stack_base = stack_alloc;
        }
        /* caller_base is 16-byte aligned and points at stack-argument offset 0
         * (callee [rsp+8]); the 8 bytes before entry RSP hold the placeholder
         * return address observed by mock engines. The guest callee's frame is
         * allocated by the engine on its guarded per-thread guest stack. */
        aligned = ((uintptr_t)stack_base + 15u) & ~(uintptr_t)15u;
        caller_base = (unsigned char *)(aligned + 16u);
        *(uint64_t *)(caller_base - 8) = 0;
    }

    memset(&frame, 0, sizeof(frame));
    frame.stack = caller_base;
    frame.stack_size = stack_cap;
    rc = weft_x64_pack_call(rec->sig, args, sret_buf, sret_size, &frame,
                            errbuf, errlen);
    if (rc != WEFT_OK) {
        api_error(rec->w, "%s", errbuf[0] ? errbuf : "stub: argument packing failed");
        goto done;
    }

    memset(&regs, 0, sizeof(regs));
    regs.rdi = frame.iregs[0];
    regs.rsi = frame.iregs[1];
    regs.rdx = frame.iregs[2];
    regs.rcx = frame.iregs[3];
    regs.r8 = frame.iregs[4];
    regs.r9 = frame.iregs[5];
    for (i = 0; i < 8; i++) {
        regs.xmm[i][0] = frame.xmm[i][0];
        regs.xmm[i][1] = frame.xmm[i][1];
    }
    regs.rax = frame.rax; /* AL = SSE register count used by args */
    regs.rsp = (uint64_t)(uintptr_t)(caller_base - 8);
    /* Exact stack-argument payload for the engine to copy onto its guarded
     * per-thread guest stack (non-NULL even when length is 0 marks the new
     * placement path). */
    regs.stack_args = caller_base;
    regs.stack_args_len = frame.stack_used;

    memset(x87_ret, 0, sizeof(x87_ret));
    regs.x87_ret = x87_ret;
    weft_runtime_lock_order_require_none("engine call stub");
    rc = ops.engine_call(rec->w, rec->entry, &regs, x87_ret, ops.user);
    if (rc != WEFT_OK) {
        set_errbuf(errbuf, errlen, "stub: engine call failed (%d)", rc);
        if (!weft_dlapi_error_is_set(rec->w))
            api_error(rec->w, "%s", errbuf);
        goto done;
    }

    frame.rax = regs.rax;
    frame.rdx = regs.rdx;
    frame.xmm_ret[0][0] = regs.xmm[0][0];
    frame.xmm_ret[0][1] = regs.xmm[0][1];
    frame.xmm_ret[1][0] = regs.xmm[1][0];
    frame.xmm_ret[1][1] = regs.xmm[1][1];
    memcpy(frame.x87_ret, x87_ret, sizeof(frame.x87_ret));

    rc = weft_x64_unpack_return(&rec->sig->ret, &frame, ret, errbuf, errlen);
    if (rc != WEFT_OK) {
        api_error(rec->w, "%s", errbuf[0] ? errbuf : "stub: return unpack failed");
        goto done;
    }
    if (ret->kind == WEFT_ABI_VALUE_MEMORY && ret->size > 16) {
        if (ret->ptr == NULL || ret->size > sizeof(g_ret_tls)) {
            set_errbuf(errbuf, errlen,
                       "stub: aggregate return of %zu bytes exceeds transfer "
                       "buffer",
                       ret->size);
            api_error(rec->w, "%s", errbuf);
            rc = WEFT_ERR_UNSUPPORTED;
            goto done;
        }
        memcpy(g_ret_tls, ret->ptr, ret->size);
        ret->ptr = g_ret_tls;
    }

done:
    free(stack_alloc);
    if (sret_buf != NULL) {
        if (sret_via_ops && ops.free_sret != NULL)
            ops.free_sret(rec->w, sret_buf, ops.user);
        else
            free(sret_buf);
    }
    if (ops_pinned) {
        if (cs != NULL)
            cs->ops_pinned = 0;
        api_lock();
        api_ops_release_locked(ops_state);
        api_unlock();
    }
    if (ctx_pinned) {
        if (cs != NULL)
            cs->ctx_pinned = 0;
        weft_runtime_ctx_unpin(rec->w);
    }
    return rc;
}

static int stub_closure_body(void *userdata, const weft_abi_value *args,
                             size_t arg_count, weft_abi_value *ret,
                             char *errbuf, size_t errlen)
{
    stub_boundary_t cs;
    memset(&cs, 0, sizeof(cs));
    int rc;
    cs.errno_swapped = weft_errno_host_enter();
    pthread_cleanup_push(stub_boundary_cleanup, &cs);
    rc = stub_closure_body_impl(userdata, args, arg_count, ret, errbuf,
                                errlen, &cs);
    pthread_cleanup_pop(0);
    if (cs.errno_swapped) {
        int swapped = cs.errno_swapped;
        cs.errno_swapped = 0;
        weft_errno_host_leave(swapped);
    }
    return rc;
}

static int stub_type_contains_long_double(const weft_sig_type *t,
                                          unsigned depth)
{
    size_t i;
    if (t == NULL || depth > 32)
        return 0;
    if (t->kind == WEFT_SIG_LONG_DOUBLE)
        return 1;
    if (t->kind == WEFT_SIG_STRUCT || t->kind == WEFT_SIG_UNION) {
        for (i = 0; i < t->field_count; i++) {
            if (stub_type_contains_long_double(&t->fields[i].type, depth + 1))
                return 1;
        }
    }
    return 0;
}

static int signature_supported_for_stub(const weft_sig_parsed *sig,
                                        char *errbuf, size_t errlen)
{
    size_t i;

    if (sig->is_variadic) {
        set_errbuf(errbuf, errlen,
                   "host stubs with variadic 'V' are not supported by static "
                   "libffi closures");
        return WEFT_ERR_UNSUPPORTED;
    }
    if (sig->ret.kind == WEFT_SIG_VAARGS || sig->ret.kind == WEFT_SIG_VA_LIST) {
        set_errbuf(errbuf, errlen,
                   "va_list/variadic return type is not supported for stubs");
        return WEFT_ERR_UNSUPPORTED;
    }
    if ((sig->ret.kind == WEFT_SIG_STRUCT || sig->ret.kind == WEFT_SIG_UNION) &&
        stub_type_contains_long_double(&sig->ret, 0)) {
        set_errbuf(errbuf, errlen,
                   "aggregate containing long double is not supported for stubs");
        return WEFT_ERR_UNSUPPORTED;
    }
    for (i = 0; i < sig->arg_count; i++) {
        if (sig->args[i].kind == WEFT_SIG_VAARGS) {
            set_errbuf(errbuf, errlen,
                       "unexpected variadic marker in argument list");
            return WEFT_ERR_UNSUPPORTED;
        }
        if (sig->args[i].kind == WEFT_SIG_VA_LIST) {
            set_errbuf(errbuf, errlen,
                       "host->guest stub with va_list ('A') argument is "
                       "unsupported (no host/guest va_list layout conversion)");
            return WEFT_ERR_UNSUPPORTED;
        }
        if ((sig->args[i].kind == WEFT_SIG_STRUCT ||
             sig->args[i].kind == WEFT_SIG_UNION) &&
            stub_type_contains_long_double(&sig->args[i], 0)) {
            set_errbuf(errbuf, errlen,
                       "aggregate containing long double is not supported for stubs");
            return WEFT_ERR_UNSUPPORTED;
        }
    }
    return WEFT_OK;
}

static void free_record_partial(api_stub_rec *rec)
{
    if (rec == NULL)
        return;
    if (rec->closure != NULL)
        weft_stub_closure_destroy(rec->closure);
    if (rec->sig != NULL)
        weft_sig_free(rec->sig);
    free(rec->sig_str);
    free(rec);
}

static int stub_cache_matches(api_stub_rec *rec, const void *entry,
                              void *owner_handle, int lookup_kind,
                              const char *signature)
{
    if (rec->entry != entry ||
        __atomic_load_n(&rec->alive, __ATOMIC_ACQUIRE) == 0 ||
        strcmp(rec->sig_str, signature) != 0)
        return 0;
    if (rec->global_owner != lookup_kind)
        return 0;
    if (lookup_kind == 1)
        return 1; /* RTLD_DEFAULT: shared by entry/signature across owners */
    return rec->owner_handle == owner_handle;
}

static void *method_stub_impl(weft_ctx *w, const char *signature,
                              const void *entry, void *owner_handle,
                              int lookup_kind)
{
    api_ctx *st;
    api_stub_rec *rec = NULL;
    api_stub_rec *cur;
    weft_sig_parsed *sig = NULL;
    char err[256];
    char local_err[256];
    int rc = WEFT_OK;
    void *result = NULL;
    unsigned long state_generation = 0;
    uint64_t state_serial = 0;

    weft_dlapi_error_clear(w);
    if (w == NULL || signature == NULL || entry == NULL) {
        api_error(w, "weft_method_stub: %s is NULL",
                  w == NULL ? "context" : (signature == NULL ? "signature"
                                                             : "entry"));
        return NULL;
    }
    if (!weft_ctx_is_live(w)) {
        api_error(w, "weft_method_stub: context %p is unloaded or invalid",
                  (const void *)w);
        return NULL;
    }

    api_lock();
    st = find_state_locked(w);
    if (st == NULL) {
        api_unlock();
        api_error(w, "weft_method_stub: engine call hook not configured");
        return NULL;
    }
    if (st->clearing_ops) {
        api_unlock();
        api_error(w, "weft_method_stub: context is closing/busy");
        return NULL;
    }
    /* Cache lookup keyed by (ctx state, entry, signature, owning handle/global
     * lookup class). Global stubs match by entry+signature regardless of which
     * still-live owner handle currently resolves the ELF. */
    for (rec = st->stubs; rec != NULL; rec = rec->next_in_cache) {
        if (stub_cache_matches(rec, entry, owner_handle, lookup_kind,
                               signature)) {
            result = rec->code;
            api_unlock();
            return result;
        }
    }
    if (st->ops.engine_call == NULL) {
        api_unlock();
        api_error(w, "weft_method_stub: engine call hook not configured");
        return NULL;
    }
    state_generation = st->generation;
    state_serial = st->serial;
    api_unlock();

    /* Parse, validate and create this stub's own libffi closure outside
     * g_api_lock. The publication step below rechecks state generation and
     * repeats cache lookup so concurrent creators converge on one stub/record
     * and losers free their closure. */
    err[0] = '\0';
    rc = weft_sig_parse(signature, &sig, err, sizeof(err));
    if (rc != WEFT_OK) {
        api_error(w, "weft_method_stub: invalid signature '%s': %s",
                  signature, err);
        return NULL;
    }
    {
        size_t slen = strlen(signature);
        if (slen == 0 || signature[slen - 1] == 'F') {
            weft_sig_free(sig);
            api_error(w,
                      "weft_method_stub: invalid signature '%s': missing "
                      "argument type list (use 'v' for no arguments)",
                      signature);
            return NULL;
        }
    }
    rc = signature_supported_for_stub(sig, local_err, sizeof(local_err));
    if (rc != WEFT_OK) {
        weft_sig_free(sig);
        api_error(w, "weft_method_stub: %s", local_err);
        return NULL;
    }

    rec = (api_stub_rec *)calloc(1, sizeof(*rec));
    if (rec == NULL) {
        weft_sig_free(sig);
        api_error(w, "weft_method_stub: out of memory");
        return NULL;
    }
    rec->sig_str = dup_string(signature);
    if (rec->sig_str == NULL) {
        free(rec);
        weft_sig_free(sig);
        api_error(w, "weft_method_stub: out of memory");
        return NULL;
    }
    rec->sig = sig; /* ownership transfers to record */
    sig = NULL;
    rec->w = w;
    rec->entry = (void *)entry;
    rec->owner_handle = owner_handle;
    rec->global_owner = lookup_kind;
    atomic_init(&rec->alive, 0);

    err[0] = '\0';
    rc = weft_stub_closure_create(rec->sig, stub_closure_body, rec,
                                  &rec->closure, err, sizeof(err));
    if (rc != WEFT_OK || rec->closure == NULL) {
        free_record_partial(rec);
        api_error(w, "weft_method_stub: cannot create host stub: %s",
                  err[0] ? err : "libffi closure unavailable");
        return NULL;
    }
    rec->code = weft_stub_closure_entry(rec->closure);
    if (rec->code == NULL) {
        free_record_partial(rec);
        api_error(w, "weft_method_stub: cannot create host stub: "
                  "closure has no entry");
        return NULL;
    }

    api_lock();
    st = find_state_locked(w);
    if (st == NULL || st->generation != state_generation ||
        st->serial != state_serial || st->clearing_ops ||
        st->ops.engine_call == NULL) {
        int was_clearing = st != NULL && st->clearing_ops;
        api_unlock();
        free_record_partial(rec);
        if (was_clearing)
            api_error(w, "weft_method_stub: context is closing/busy");
        else if (st == NULL)
            api_error(w, "weft_method_stub: engine call hook not configured");
        else
            api_error(w, "weft_method_stub: invalidated during creation");
        return NULL;
    }
    for (cur = st->stubs; cur != NULL; cur = cur->next_in_cache) {
        if (stub_cache_matches(cur, entry, owner_handle, lookup_kind,
                               signature)) {
            result = cur->code;
            api_unlock();
            free_record_partial(rec);
            return result;
        }
    }
    rec->state = st;
    rec->generation = st->generation;
    __atomic_store_n(&rec->alive, 1, __ATOMIC_RELEASE);
    rec->next_in_cache = st->stubs;
    st->stubs = rec;
    result = rec->code;
    api_unlock();
    return result;
}

void *weft_method_stub(weft_ctx *w, const char *signature, const void *entry)
{
    int pin_rc;
    void *result;

    if (w == NULL)
        return method_stub_impl(w, signature, entry, NULL, 0);
    pin_rc = weft_runtime_ctx_pin(w);
    if (pin_rc != WEFT_OK) {
        if (pin_rc == WEFT_ERR_BUSY)
            api_error(w, "weft_method_stub: context is closing/busy");
        else
            api_error(w, "weft_method_stub: context %p is unloaded or invalid",
                      (const void *)w);
        return NULL;
    }
    result = method_stub_impl(w, signature, entry, NULL, 0);
    weft_runtime_ctx_unpin(w);
    return result;
}

static void *dlsym_with_signature_impl(weft_ctx *w, void *handle,
                                       const char *name, const char *signature,
                                       int lookup_kind)
{
    weft_api_signature_ops ops;
    api_ctx *st;
    void *entry = NULL;
    void *owner_handle = handle;
    void *claimed_owner = NULL;
    uint64_t claimed_owner_gen = 0;
    int global_lookup = (lookup_kind != 0);
    int rc = WEFT_OK;
    int have_dlsym = 0;

    weft_dlapi_error_clear(w);
    if (w == NULL || name == NULL || name[0] == '\0' || signature == NULL) {
        api_error(w, "weft_dlsym_with_signature: invalid parameter (%s)",
                  w == NULL ? "context NULL" :
                  (name == NULL || name[0] == '\0') ? "symbol name empty" :
                  "signature NULL");
        return NULL;
    }
    if (!weft_ctx_is_live(w)) {
        api_error(w,
                  "weft_dlsym_with_signature: context %p is unloaded or "
                  "invalid", (const void *)w);
        return NULL;
    }

    memset(&ops, 0, sizeof(ops));
    api_lock();
    st = find_state_locked(w);
    if (st != NULL && !st->clearing_ops && st->ops.dlsym != NULL) {
        ops = st->ops;
        st->active_ops++;
        have_dlsym = 1;
    }
    api_unlock();

    if (have_dlsym) {
        weft_runtime_lock_order_require_none("signature dlsym hook");
        rc = ops.dlsym(w, handle, name, &entry, ops.user);
        api_lock();
        api_ops_release_locked(st);
        api_unlock();
        if (rc != WEFT_OK || entry == NULL) {
            api_error(w,
                      "weft_dlsym_with_signature: failed to resolve '%s' "
                      "(rc=%d)",
                      name, rc);
            return NULL;
        }
    } else {
        /* Fall back to shared loader/dl_api dlsym hook if configured. */
        entry = weft_dlapi_dlsym(w, handle, name);
        if (entry == NULL)
            return NULL;
    }
    /* Bind global/RTLD_DEFAULT resolution to the real owning dlopen handle and
     * claim that handle across owner revalidation + stub publication so a
     * concurrent final dlclose cannot tear down the owner between publish and
     * return. */
    if (global_lookup && w != NULL) {
        void *resolved_owner = NULL;
        int orc = weft_loader_resolve_entry_owner(w, entry, &resolved_owner);
        if (orc == WEFT_OK) {
            if (resolved_owner != NULL) {
                rc = weft_loader_handle_claim_resolved(w, resolved_owner,
                                                       &claimed_owner_gen);
                if (rc != WEFT_OK) {
                    api_error(w,
                              "weft_dlsym_with_signature: owner handle %p "
                              "closed/busy during global resolution",
                              resolved_owner);
                    return NULL;
                }
                claimed_owner = resolved_owner;
                void *owner_again = NULL;
                int orc2 = weft_loader_resolve_entry_owner(w, entry,
                                                           &owner_again);
                if (orc2 != WEFT_OK || owner_again != resolved_owner) {
                    if (!weft_dlapi_error_is_set(w))
                        api_error(w,
                                  "weft_dlsym_with_signature: entry %p for "
                                  "'%s' changed/unloading after owner claim",
                                  entry, name);
                    weft_loader_handle_release(w, claimed_owner,
                                               claimed_owner_gen, 1);
                    return NULL;
                }
                owner_handle = (lookup_kind == 2) ? handle : resolved_owner;
            } else {
                /* Validated main-ELF/host symbol (ownerless but mapped/host). */
                owner_handle = handle;
            }
        } else if (orc != WEFT_ERR_UNSUPPORTED) {
            if (!weft_dlapi_error_is_set(w))
                api_error(w,
                          "weft_dlsym_with_signature: entry %p for '%s' is "
                          "unloading or is not a mapped entry", entry, name);
            return NULL;
        }
    }
    void *stub = method_stub_impl(w, signature, entry, owner_handle,
                                  lookup_kind);
    if (claimed_owner != NULL)
        weft_loader_handle_release(w, claimed_owner, claimed_owner_gen, 1);
    return stub;
}

void *weft_dlsym_with_signature(weft_ctx *w, void *handle, const char *name,
                                const char *signature)
{
    int pin_rc;
    int claim_kind = 0;
    uint64_t claim_gen = 0;
    int rc;
    int lookup_kind;
    void *result;

    if (w == NULL)
        return dlsym_with_signature_impl(w, handle, name, signature,
                                        (handle == NULL ||
                                         handle == RTLD_DEFAULT) ? 1 : 0);
    pin_rc = weft_runtime_ctx_pin(w);
    if (pin_rc != WEFT_OK) {
        if (pin_rc == WEFT_ERR_BUSY)
            api_error(w, "weft_dlsym_with_signature: context is closing/busy");
        else
            api_error(w,
                      "weft_dlsym_with_signature: context %p is unloaded or "
                      "invalid", (const void *)w);
        return NULL;
    }
    /* Hold an active handle claim across symbol resolution AND stub creation
     * so a concurrent dlclose cannot close/unmap the library in between. */
    rc = weft_loader_handle_claim(w, handle, &claim_gen, &claim_kind);
    if (rc != WEFT_OK) {
        api_error(w,
                  "weft_dlsym_with_signature: handle %p is closing/busy",
                  handle);
        weft_runtime_ctx_unpin(w);
        return NULL;
    }
    lookup_kind = (claim_kind == 2)
                      ? 2
                      : ((handle == NULL || handle == RTLD_DEFAULT) ? 1 : 0);
    result = dlsym_with_signature_impl(w, handle, name, signature,
                                       lookup_kind);
    weft_loader_handle_release(w, handle, claim_gen, claim_kind);
    weft_runtime_ctx_unpin(w);
    return result;
}

void weft_signature_after_fork(void)
{
    pthread_mutex_init(&g_api_lock, NULL);
    pthread_cond_init(&g_api_cond, NULL);
    /* Fork child retains only the forking thread: copied-ops/scoped-ops
     * counters belonging to vanished threads must not block child unload.
     * Per-stub closure records and CIF cache entries remain valid in the
     * child's private copy; the CIF cache lock is reset separately. */
    if (g_api_state.initialized) {
        g_api_state.active_ops = 0;
        g_api_state.clearing_ops = 0;
    }
}
