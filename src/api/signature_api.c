/* Signature-aware method stub generation and per-context cache (task 3.7).
 *
 * Host-callable stubs are libffi closures (3.4). Each closure callback packs
 * host arguments into an x86_64 SysV guest frame (3.3), invokes the injected
 * engine call hook, and unpacks the guest return value back into host ABI
 * return form. Cache keys are (ctx, entry, signature, owning handle); stale
 * stubs after invalidation/dlclose/unload are tombstoned by clearing the
 * permanent per-stub thunk's slot record, so old function pointers safe-fail
 * permanently without touching freed state or the engine.
 */
#include "api/signature_api.h"

#include <dlfcn.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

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

/* Fixed-size permanent trampoline slot pool. Each stub receives a unique slot
 * and executable thunk for the lifetime of the process; slots are never
 * reused, so old stub function pointers can never alias a newer entry. Old
 * thunks tail-jump to a shared per-signature libffi closure (leaving $sp and
 * all argument registers untouched so libffi reconstructs stack arguments
 * correctly) with the slot pointer in the ELF psABI-reserved $r21 scratch
 * register. The closure callback body looks up slot->rec atomically: after
 * invalidation slot->rec is NULL and the call permanently returns the safe
 * zero value without touching freed state. */
typedef struct stub_slot {
    _Atomic(api_stub_rec *) rec;
} stub_slot;

struct api_stub_rec {
    api_ctx *state;
    weft_ctx *w;
    void *entry;
    void *owner_handle;      /* owning dlopen handle for dlsym_with_signature */
    int global_owner;        /* created via RTLD_DEFAULT/global lookup */
    stub_slot *slot;
    char *sig_str;
    weft_sig_parsed *sig;
    weft_stub_closure *closure; /* unused (shared per-signature closure) */
    void *code;                 /* permanent per-slot executable thunk */
    _Atomic int alive;
    _Atomic uint32_t refs;      /* slot owner + in-flight callbacks */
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
#define WEFT_API_STUB_SLOT_COUNT 16384u
#define WEFT_API_SIG_CLOSURE_LIMIT 1024u
#define WEFT_API_THUNK_SIZE 32u

typedef struct sig_closure_entry {
    char *sig_str;
    weft_sig_parsed *sig; /* keeps nested field pointers alive for cif */
    weft_stub_closure *closure;
    void *code;
    struct sig_closure_entry *next;
} sig_closure_entry;

static stub_slot g_stub_slots[WEFT_API_STUB_SLOT_COUNT];
static uint32_t g_next_stub_slot = 0;
static unsigned char *g_thunk_pool = NULL;
static sig_closure_entry *g_sig_closures = NULL;
static unsigned g_sig_closure_count = 0;
static _Atomic uint64_t g_sig_closure_builds = 0;
static _Atomic uint64_t g_sig_closure_losers = 0;
static _Atomic uint64_t g_sig_closure_published = 0;
static _Atomic uint64_t g_sig_closure_invalidated = 0;

static void free_record_partial(api_stub_rec *rec);

extern int weft_stub_slot_body(void *slot, const weft_abi_value *args,
                               size_t arg_count, weft_abi_value *ret,
                               char *errbuf, size_t errlen);
#if defined(__loongarch__)
/* LoongArch64 closure callback wrapper: puts the per-call slot pointer
 * (placed in the psABI-reserved $r21 scratch register by the per-stub thunk)
 * into the first argument register and tail-calls the C body, preserving all
 * actual argument registers and the return address. */
extern int weft_stub_slot_wrapper(void *slot, const weft_abi_value *args,
                                  size_t arg_count, weft_abi_value *ret,
                                  char *errbuf, size_t errlen);
__asm__(".text\n"
        ".globl weft_stub_slot_wrapper\n"
        ".type weft_stub_slot_wrapper, @function\n"
        "weft_stub_slot_wrapper:\n"
        "  move $a0, $r21\n"
        "  b weft_stub_slot_body\n"
        ".size weft_stub_slot_wrapper, .-weft_stub_slot_wrapper\n");
#else
#error "weft method-stub trampoline requires LoongArch64"
#endif

/* Per-thread transfer buffer for >16B aggregate closure returns: libffi
 * expects the callback's return pointer to stay valid until the closure
 * trampoline copies it immediately after our callback returns. */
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

/* Caller holds g_api_lock. Tombstone matching stubs permanently by clearing
 * slot->rec (old thunks now safe-fail), unlink from cache, drop the slot
 * owner reference, and return records ready to free outside the lock. */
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
        if (rec->slot != NULL)
            atomic_store_explicit(&rec->slot->rec, NULL,
                                  memory_order_release);
        if (atomic_fetch_sub_explicit(&rec->refs, 1, memory_order_acq_rel) ==
            1u) {
            rec->next_retired = reclaim;
            reclaim = rec;
        }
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
        if (rec->slot != NULL)
            atomic_store_explicit(&rec->slot->rec, NULL,
                                  memory_order_release);
        if (atomic_fetch_sub_explicit(&rec->refs, 1, memory_order_acq_rel) ==
            1u) {
            rec->next_retired = reclaim;
            reclaim = rec;
        }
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

/* Caller holds g_api_lock. Finds the shared per-signature libffi closure code
 * used by every stub thunk of that signature (including tombstoned old stubs,
 * which invoke it with slot->rec == NULL to safe-fail). */
static void *find_sig_closure_locked(const char *signature)
{
    sig_closure_entry *ce;

    for (ce = g_sig_closures; ce != NULL; ce = ce->next) {
        if (strcmp(ce->sig_str, signature) == 0)
            return ce->code;
    }
    return NULL;
}

static void free_unpublished_sig_closure(sig_closure_entry *ce)
{
    if (ce == NULL)
        return;
    if (ce->closure != NULL)
        weft_stub_closure_destroy(ce->closure);
    if (ce->sig != NULL)
        weft_sig_free(ce->sig);
    free(ce->sig_str);
    free(ce);
}

/* Caller holds g_api_lock. Validate that the caller's captured API state is
 * still the published live state before returning/publishing shared closure
 * entries. */
static int sig_state_valid_locked(weft_ctx *w, unsigned long generation,
                                  uint64_t serial, int *closing)
{
    if (!g_api_state.initialized || g_api_state.w != w ||
        g_api_state.generation != generation || g_api_state.serial != serial)
        return 0;
    if (g_api_state.clearing_ops) {
        if (closing != NULL)
            *closing = 1;
        return 0;
    }
    return g_api_state.ops.engine_call != NULL;
}

/* Get or create the shared per-signature libffi closure without holding
 * g_api_lock across signature parsing or closure creation. Publication is
 * rechecked under the lock (including the caller's state generation/serial
 * and clearing_ops/ops liveness) so concurrent misses build independently and
 * only one closure entry is published; losers and invalidated closures are
 * destroyed outside the lock. */
static int get_sig_closure(weft_ctx *w, const char *signature,
                           unsigned long state_generation,
                           uint64_t state_serial, void **out_code,
                           char *errbuf, size_t errlen)
{
    sig_closure_entry *ce;
    char *sig_copy;
    weft_sig_parsed *kept_sig = NULL;
    weft_stub_closure *closure = NULL;
    void *code;
    int closing = 0;
    int rc;

    *out_code = NULL;
    api_lock();
    code = find_sig_closure_locked(signature);
    if (code != NULL) {
        if (!sig_state_valid_locked(w, state_generation, state_serial,
                                    &closing)) {
            api_unlock();
            set_errbuf(errbuf, errlen,
                       closing ? "stub: context is closing/busy"
                               : "stub: state invalidated during stub creation");
            return closing ? WEFT_ERR_BUSY : WEFT_ERR_NOT_INIT;
        }
        api_unlock();
        *out_code = code;
        return WEFT_OK;
    }
    if (g_sig_closure_count >= WEFT_API_SIG_CLOSURE_LIMIT) {
        api_unlock();
        set_errbuf(errbuf, errlen,
                   "stub: signature closure cache limit reached");
        return WEFT_ERR_UNSUPPORTED;
    }
    api_unlock();

    rc = weft_sig_parse(signature, &kept_sig, errbuf, errlen);
    if (rc != WEFT_OK)
        return rc;
    rc = weft_stub_closure_create(kept_sig, weft_stub_slot_wrapper, NULL,
                                  &closure, errbuf, errlen);
    if (rc != WEFT_OK) {
        weft_sig_free(kept_sig);
        return rc;
    }
    (void)atomic_fetch_add_explicit(&g_sig_closure_builds, 1u,
                                    memory_order_relaxed);
    ce = (sig_closure_entry *)calloc(1, sizeof(*ce));
    if (ce == NULL) {
        weft_stub_closure_destroy(closure);
        weft_sig_free(kept_sig);
        set_errbuf(errbuf, errlen, "stub: out of memory");
        return WEFT_ERR_NOMEM;
    }
    sig_copy = (char *)malloc(strlen(signature) + 1);
    if (sig_copy == NULL) {
        free(ce);
        weft_stub_closure_destroy(closure);
        weft_sig_free(kept_sig);
        set_errbuf(errbuf, errlen, "stub: out of memory");
        return WEFT_ERR_NOMEM;
    }
    strcpy(sig_copy, signature);
    ce->sig_str = sig_copy;
    ce->sig = kept_sig;
    ce->closure = closure;
    ce->code = weft_stub_closure_entry(closure);

    api_lock();
    code = find_sig_closure_locked(signature);
    if (code != NULL) {
        if (!sig_state_valid_locked(w, state_generation, state_serial,
                                    &closing)) {
            (void)atomic_fetch_add_explicit(&g_sig_closure_invalidated, 1u,
                                            memory_order_relaxed);
            api_unlock();
            free_unpublished_sig_closure(ce);
            set_errbuf(errbuf, errlen,
                       closing ? "stub: context is closing/busy"
                               : "stub: state invalidated during closure "
                                 "creation");
            return closing ? WEFT_ERR_BUSY : WEFT_ERR_NOT_INIT;
        }
        (void)atomic_fetch_add_explicit(&g_sig_closure_losers, 1u,
                                        memory_order_relaxed);
        api_unlock();
        free_unpublished_sig_closure(ce);
        *out_code = code;
        return WEFT_OK;
    }
    if (!sig_state_valid_locked(w, state_generation, state_serial, &closing)) {
        (void)atomic_fetch_add_explicit(&g_sig_closure_invalidated, 1u,
                                        memory_order_relaxed);
        api_unlock();
        free_unpublished_sig_closure(ce);
        set_errbuf(errbuf, errlen,
                   closing ? "stub: context is closing/busy"
                           : "stub: state invalidated during closure "
                             "creation");
        return closing ? WEFT_ERR_BUSY : WEFT_ERR_NOT_INIT;
    }
    if (g_sig_closure_count >= WEFT_API_SIG_CLOSURE_LIMIT) {
        api_unlock();
        free_unpublished_sig_closure(ce);
        set_errbuf(errbuf, errlen,
                   "stub: signature closure cache limit reached");
        return WEFT_ERR_UNSUPPORTED;
    }
    ce->next = g_sig_closures;
    g_sig_closures = ce;
    g_sig_closure_count++;
    (void)atomic_fetch_add_explicit(&g_sig_closure_published, 1u,
                                    memory_order_relaxed);
    *out_code = ce->code;
    api_unlock();
    return WEFT_OK;
}

/* Test-visible hidden diagnostics for signature-closure cache reuse/loser and
 * generation-invalidation tests; never exported in the dynamic symbol table. */
__attribute__((visibility("hidden"), used))
void weft_api_signature_test_stats(unsigned long long *builds,
                                   unsigned long long *losers,
                                   unsigned long long *published,
                                   unsigned long long *invalidated,
                                   size_t *entries)
{
    size_t count;

    api_lock();
    count = g_sig_closure_count;
    api_unlock();
    if (builds != NULL)
        *builds = (unsigned long long)atomic_load_explicit(
            &g_sig_closure_builds, memory_order_relaxed);
    if (losers != NULL)
        *losers = (unsigned long long)atomic_load_explicit(
            &g_sig_closure_losers, memory_order_relaxed);
    if (published != NULL)
        *published = (unsigned long long)atomic_load_explicit(
            &g_sig_closure_published, memory_order_relaxed);
    if (invalidated != NULL)
        *invalidated = (unsigned long long)atomic_load_explicit(
            &g_sig_closure_invalidated, memory_order_relaxed);
    if (entries != NULL)
        *entries = count;
}

/* Caller holds g_api_lock. Allocates a monotonic slot + permanent executable
 * thunk from fixed-size storage; slots are never reused so stale pointers can
 * never alias a newer stub. */
static void *alloc_stub_thunk_locked(stub_slot **out_slot, void *target_code,
                                     char *errbuf, size_t errlen)
{
    stub_slot *slot;
    uint32_t idx;
    unsigned char *t;
    uintptr_t slot_addr = 0;
    uintptr_t target = (uintptr_t)target_code;

    if (g_next_stub_slot >= WEFT_API_STUB_SLOT_COUNT) {
        set_errbuf(errbuf, errlen,
                   "stub: permanent trampoline pool exhausted");
        return NULL;
    }
    if (g_thunk_pool == NULL) {
        size_t bytes = (size_t)WEFT_API_STUB_SLOT_COUNT * WEFT_API_THUNK_SIZE;
        void *p = mmap(NULL, bytes, PROT_READ | PROT_WRITE | PROT_EXEC,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) {
            set_errbuf(errbuf, errlen, "stub: cannot allocate thunk pool");
            return NULL;
        }
        g_thunk_pool = (unsigned char *)p;
    }
    idx = g_next_stub_slot++;
    slot = &g_stub_slots[idx];
    atomic_store_explicit(&slot->rec, NULL, memory_order_relaxed);
    t = g_thunk_pool + (size_t)idx * WEFT_API_THUNK_SIZE;
    /* LoongArch64 permanent tail-jump thunk (32-byte stride, never reused):
     *   pcaddi $t0, 4           ; t0 = t + 16 (literal block)
     *   ld.d   $r21, $t0, 0     ; r21 = &slot (hidden slot pointer)
     *   ld.d   $t0, $t0, 8      ; t0 = shared closure code
     *   jr     $t0              ; tail-jump preserving $sp and arg regs
     * literals: [16]=slot address, [24]=closure code address.
     * $r21 is reserved (non-allocatable) in the LoongArch ELF psABI, so using
     * it as the hidden slot register does not disturb caller state. */
    static const uint32_t code[] = {
        0x1800008cU, /* pcaddi $t0, 4 */
        0x28c00195U, /* ld.d $r21, $t0, 0 */
        0x28c0218cU, /* ld.d $t0, $t0, 8 */
        0x4c000180U, /* jr $t0 */
    };
    memset(t, 0, WEFT_API_THUNK_SIZE);
    memcpy(t, code, sizeof(code));
    slot_addr = (uintptr_t)slot;
    memcpy(t + 16, &slot_addr, sizeof(slot_addr));
    memcpy(t + 24, &target, sizeof(target));
    __builtin___clear_cache((char *)t, (char *)t + WEFT_API_THUNK_SIZE);
    *out_slot = slot;
    return t;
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
 * reference is dropped: only stubs owned by that handle are tombstoned. */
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

int weft_stub_slot_body(void *slot_ptr, const weft_abi_value *args,
                        size_t arg_count, weft_abi_value *ret, char *errbuf,
                        size_t errlen)
{
    api_stub_rec *rec = NULL;
    stub_slot *slot = (stub_slot *)slot_ptr;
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

    /* Pin the current record under the lifecycle lock; once retired, slot->rec
     * is cleared atomically so every old thunk permanently safe-fails. */
    api_lock();
    if (slot != NULL)
        rec = atomic_load_explicit(&slot->rec, memory_order_acquire);
    if (rec != NULL)
        atomic_fetch_add_explicit(&rec->refs, 1, memory_order_acq_rel);
    api_unlock();
    if (rec == NULL) {
        set_errbuf(errbuf, errlen, "stub: invalidated or unloaded");
        return WEFT_ERR_NOT_INIT;
    }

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

    api_lock();
    if (__atomic_load_n(&rec->alive, __ATOMIC_ACQUIRE) != 0 &&
        rec->state != NULL && rec->state->generation == rec->generation &&
        !rec->state->clearing_ops) {
        ops = rec->state->ops;
        ops_state = rec->state;
        ops_state->active_ops++;
        ops_pinned = 1;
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
        api_lock();
        api_ops_release_locked(ops_state);
        api_unlock();
    }
    if (ctx_pinned)
        weft_runtime_ctx_unpin(rec->w);
    if (rec != NULL &&
        atomic_fetch_sub_explicit(&rec->refs, 1, memory_order_acq_rel) == 1u)
        free_record_partial(rec);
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
    void *sig_code = NULL;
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

    /* Parse, validate and create/obtain the shared closure outside g_api_lock.
     * The publication step below rechecks state generation and repeats cache
     * lookup so concurrent creators converge on one stub/record. */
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

    err[0] = '\0';
    rc = get_sig_closure(w, signature, state_generation, state_serial,
                         &sig_code, err, sizeof(err));
    if (rc != WEFT_OK || sig_code == NULL) {
        weft_sig_free(sig);
        api_error(w, "weft_method_stub: cannot create host stub: %s",
                  err[0] ? err : "out of memory");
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
    atomic_init(&rec->refs, 1u);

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
    rec->code = alloc_stub_thunk_locked(&rec->slot, sig_code, err,
                                        sizeof(err));
    if (rec->code == NULL) {
        api_unlock();
        api_error(w, "weft_method_stub: %s",
                  err[0] ? err : "trampoline pool exhausted");
        free_record_partial(rec);
        return NULL;
    }
    atomic_store_explicit(&rec->slot->rec, rec, memory_order_release);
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
     * concurrent final dlclose cannot tombstone between publish and return. */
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
     * The shared signature-closure/trampoline tables are append-only and
     * remain valid in the child. */
    if (g_api_state.initialized) {
        g_api_state.active_ops = 0;
        g_api_state.clearing_ops = 0;
    }
}
