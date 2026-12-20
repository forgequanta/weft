/* Hostfunc/hostdata registry for Weft (task 4.1).
 *
 * Thread-safe via a per-registry pthread_rwlock. Entries are immutable-by-
 * identity objects owned by the registry until destroy; unregister only
 * clears the atomic `valid` flag (tombstone) and never frees the entry or
 * its bridge/token fields, so callers holding previously returned pointers
 * never observe a use-after-free.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "registry/weft_registry.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

typedef struct weft_token_reservation {
    uint32_t token;
    struct weft_token_reservation *next;
} weft_token_reservation;

struct weft_registry {
    pthread_rwlock_t lock;
    weft_reg_entry *head;
    weft_reg_entry *tail;
    uint32_t next_token;
    int token_exhausted;
    weft_token_reservation *reserved_tokens;
};

#define WEFT_REG_FORK_SLOTS 256u
static struct weft_registry *g_reg_slots[WEFT_REG_FORK_SLOTS];

static void reg_slot_add(struct weft_registry *reg)
{
    size_t i;
    for (i = 0; i < WEFT_REG_FORK_SLOTS; i++) {
        struct weft_registry *expected = NULL;
        if (__atomic_compare_exchange_n(&g_reg_slots[i], &expected, reg, 1,
                                        __ATOMIC_RELEASE, __ATOMIC_ACQUIRE))
            return;
    }
}

static void reg_slot_remove(struct weft_registry *reg)
{
    size_t i;
    for (i = 0; i < WEFT_REG_FORK_SLOTS; i++) {
        if (__atomic_load_n(&g_reg_slots[i], __ATOMIC_ACQUIRE) == reg) {
            struct weft_registry *expected = reg;
            __atomic_compare_exchange_n(&g_reg_slots[i], &expected, NULL, 1,
                                        __ATOMIC_RELEASE, __ATOMIC_ACQUIRE);
            return;
        }
    }
}

void weft_registry_after_fork(void)
{
    size_t i;
    for (i = 0; i < WEFT_REG_FORK_SLOTS; i++) {
        struct weft_registry *reg =
            __atomic_load_n(&g_reg_slots[i], __ATOMIC_ACQUIRE);
        if (reg != NULL)
            pthread_rwlock_init(&reg->lock, NULL);
    }
}

typedef struct {
    weft_reg_kind kind;
    const void *entry;
    const char *name;
    const char *signature;
    weft_sig_parsed *parsed;
    weft_reg_callback_mode callback_mode;
    const void *c_entry;
    const char *c_signature;
    weft_sig_parsed *c_parsed;
    int callback_arg_index;
    weft_vaargs_policy vaargs_policy;
    char vaargs_type;
    int include_terminator;
} reg_request;

static char *dup_str(const char *s)
{
    size_t n;
    char *p;

    if (s == NULL)
        return NULL;
    n = strlen(s) + 1u;
    p = (char *)malloc(n);
    if (p != NULL)
        memcpy(p, s, n);
    return p;
}

static void entry_free(weft_reg_entry *e)
{
    if (e == NULL)
        return;
    free(e->name);
    free(e->signature);
    weft_sig_free(e->parsed);
    free(e->c_signature);
    weft_sig_free(e->c_parsed);
    free(e);
}

/* Reference-count helpers. refs starts at 1 for the registry link; readers
 * that need the entry after releasing the registry lock add a reference and
 * release it when done. Unlinking (prune/destroy) drops the registry's
 * reference, so the last release frees the immutable entry object. */
static void entry_acquire_internal(weft_reg_entry *e)
{
    if (e != NULL)
        atomic_fetch_add_explicit(&e->refs, 1, memory_order_relaxed);
}

static void entry_release(weft_reg_entry *e)
{
    uint32_t prev;

    if (e == NULL)
        return;
    prev = atomic_fetch_sub_explicit(&e->refs, 1, memory_order_acq_rel);
    if (prev == 1)
        entry_free(e);
}

void weft_registry_entry_acquire(const weft_reg_entry *entry)
{
    if (entry != NULL)
        entry_acquire_internal((weft_reg_entry *)(uintptr_t)entry);
}

void weft_registry_entry_release(const weft_reg_entry *entry)
{
    if (entry != NULL)
        entry_release((weft_reg_entry *)(uintptr_t)entry);
}

static void req_release_new(reg_request *req)
{
    weft_sig_free(req->parsed);
    req->parsed = NULL;
    weft_sig_free(req->c_parsed);
    req->c_parsed = NULL;
}

static int valid_nonempty(const char *s)
{
    return s != NULL && s[0] != '\0';
}

static int valid_vaargs_type(char c)
{
    if (c == 0)
        return 1;
    switch (c) {
    case 'B': case 'b': case 'S': case 's': case 'I': case 'i':
    case 'L': case 'l': case 'p': case 'f': case 'd': case 'D':
    case 'A':
        return 1;
    default:
        return 0;
    }
}

static int entry_is_active(const weft_reg_entry *e)
{
    return atomic_load_explicit(&((weft_reg_entry *)e)->valid,
                                memory_order_acquire) != 0;
}

/* A va-capable fixed signature ends with the "V" variadic marker or has a
 * trailing "A" (va_list) argument, e.g. "iFiiV" or "iFppppA". */
static int signature_va_capable(const weft_sig_parsed *parsed)
{
    if (parsed == NULL)
        return 0;
    if (parsed->is_variadic)
        return 1;
    if (parsed->arg_count > 0 &&
        parsed->args[parsed->arg_count - 1].kind == WEFT_SIG_VA_LIST)
        return 1;
    return 0;
}

int weft_registry_create(weft_registry **out)
{
    weft_registry *reg;

    if (out == NULL)
        return WEFT_ERR_INVALID;
    *out = NULL;
    reg = (weft_registry *)calloc(1, sizeof(*reg));
    if (reg == NULL)
        return WEFT_ERR_NOMEM;
    if (pthread_rwlock_init(&reg->lock, NULL) != 0) {
        free(reg);
        return WEFT_ERR_INVALID;
    }
    reg->next_token = 1;
    reg->token_exhausted = 0;
    reg_slot_add(reg);
    *out = reg;
    return WEFT_OK;
}

void weft_registry_destroy(weft_registry *reg)
{
    weft_reg_entry *e;
    weft_token_reservation *res;

    if (reg == NULL)
        return;
    reg_slot_remove(reg);
    pthread_rwlock_wrlock(&reg->lock);
    e = reg->head;
    reg->head = NULL;
    reg->tail = NULL;
    res = reg->reserved_tokens;
    reg->reserved_tokens = NULL;
    pthread_rwlock_unlock(&reg->lock);
    /* Detach all entries and drop the registry's owner reference outside the
     * lock. Entries still referenced by readers survive until their release. */
    while (e != NULL) {
        weft_reg_entry *next = e->next;
        atomic_store_explicit(&e->valid, 0, memory_order_release);
        atomic_store_explicit(&e->retired, 1, memory_order_release);
        entry_release(e);
        e = next;
    }
    while (res != NULL) {
        weft_token_reservation *next = res->next;
        free(res);
        res = next;
    }
    pthread_rwlock_destroy(&reg->lock);
    free(reg);
}

int weft_registry_clear(weft_registry *reg)
{
    weft_reg_entry *e;

    if (reg == NULL)
        return WEFT_ERR_INVALID;
    pthread_rwlock_wrlock(&reg->lock);
    for (e = reg->head; e != NULL; e = e->next)
        atomic_store_explicit(&e->valid, 0, memory_order_release);
    pthread_rwlock_unlock(&reg->lock);
    return WEFT_OK;
}

int weft_registry_prune(weft_registry *reg, size_t *removed_out)
{
    weft_reg_entry **link;
    weft_reg_entry *detached = NULL;
    size_t removed = 0;

    if (removed_out != NULL)
        *removed_out = 0;
    if (reg == NULL)
        return WEFT_ERR_INVALID;
    pthread_rwlock_wrlock(&reg->lock);
    link = &reg->head;
    reg->tail = NULL;
    while (*link != NULL) {
        weft_reg_entry *e = *link;
        if (!entry_is_active(e)) {
            *link = e->next;
            atomic_store_explicit(&e->retired, 1, memory_order_release);
            e->next = detached;
            detached = e;
            removed++;
        } else {
            reg->tail = e;
            link = &e->next;
        }
    }
    pthread_rwlock_unlock(&reg->lock);
    /* Drop owner references/free outside the registry lock; entries with
     * active reader references remain valid until their last release. */
    while (detached != NULL) {
        weft_reg_entry *next = detached->next;
        entry_release(detached);
        detached = next;
    }
    if (removed_out != NULL)
        *removed_out = removed;
    return WEFT_OK;
}

/* Metadata is immutable after publication and part of registration identity.
 * Every field must match exactly for a reuse to succeed. */
static int metadata_equal(const weft_reg_entry *e, const reg_request *req)
{
    if (e->callback_mode != req->callback_mode)
        return 0;
    if (req->callback_mode != WEFT_REG_CALLBACK_NONE) {
        if (e->c_entry != req->c_entry ||
            e->callback_arg_index != req->callback_arg_index)
            return 0;
        if ((e->c_signature == NULL) != (req->c_signature == NULL))
            return 0;
        if (e->c_signature != NULL &&
            strcmp(e->c_signature, req->c_signature) != 0)
            return 0;
    }
    if (e->vaargs_policy != req->vaargs_policy)
        return 0;
    if (req->vaargs_policy != WEFT_VAARGS_NONE) {
        if (e->vaargs_type != req->vaargs_type ||
            e->include_terminator != req->include_terminator)
            return 0;
    }
    return 1;
}

static int register_common(weft_registry *reg, reg_request *req,
                           weft_reg_entry **out, int *created_out)
{
    weft_reg_entry *e;
    weft_reg_entry *new_entry;

    if (out != NULL)
        *out = NULL;
    if (created_out != NULL)
        *created_out = 0;
    if (reg == NULL || req->entry == NULL || !valid_nonempty(req->name))
        return WEFT_ERR_INVALID;
    if (req->kind == WEFT_REG_KIND_FUNC && !valid_nonempty(req->signature))
        return WEFT_ERR_INVALID;

    pthread_rwlock_wrlock(&reg->lock);

    /* Existing active entry with same name: reuse or conflict. */
    for (e = reg->head; e != NULL; e = e->next) {
        if (!entry_is_active(e) || strcmp(e->name, req->name) != 0)
            continue;
        if (e->kind != req->kind) {
            pthread_rwlock_unlock(&reg->lock);
            return WEFT_ERR_CONFLICT;
        }
        if (req->kind == WEFT_REG_KIND_FUNC) {
            if (strcmp(e->signature, req->signature) != 0 ||
                e->entry != req->entry) {
                pthread_rwlock_unlock(&reg->lock);
                return WEFT_ERR_CONFLICT;
            }
            if (!metadata_equal(e, req)) {
                pthread_rwlock_unlock(&reg->lock);
                return WEFT_ERR_CONFLICT;
            }
        } else {
            if (e->entry != req->entry) {
                pthread_rwlock_unlock(&reg->lock);
                return WEFT_ERR_CONFLICT;
            }
        }
        pthread_rwlock_unlock(&reg->lock);
        if (out != NULL)
            *out = e;
        return WEFT_OK;
    }

    /* Same function/data pointer with a different signature/kind conflicts
     * globally; same pointer+signature under a different name is an alias
     * entry (shared name/alias contract with public callback registration). */
    for (e = reg->head; e != NULL; e = e->next) {
        if (!entry_is_active(e) || e->entry != req->entry)
            continue;
        if (e->kind != req->kind) {
            pthread_rwlock_unlock(&reg->lock);
            return WEFT_ERR_CONFLICT;
        }
        if (req->kind == WEFT_REG_KIND_FUNC &&
            strcmp(e->signature, req->signature) != 0) {
            pthread_rwlock_unlock(&reg->lock);
            return WEFT_ERR_CONFLICT;
        }
    }

    new_entry = (weft_reg_entry *)calloc(1, sizeof(*new_entry));
    if (new_entry == NULL) {
        pthread_rwlock_unlock(&reg->lock);
        return WEFT_ERR_NOMEM;
    }
    new_entry->name = dup_str(req->name);
    if (new_entry->name == NULL) {
        entry_free(new_entry);
        pthread_rwlock_unlock(&reg->lock);
        return WEFT_ERR_NOMEM;
    }
    if (req->kind == WEFT_REG_KIND_FUNC) {
        new_entry->signature = dup_str(req->signature);
        new_entry->c_signature =
            (req->callback_mode != WEFT_REG_CALLBACK_NONE &&
             req->c_signature != NULL) ? dup_str(req->c_signature) : NULL;
        if (new_entry->signature == NULL ||
            (req->callback_mode != WEFT_REG_CALLBACK_NONE &&
             req->c_signature != NULL && new_entry->c_signature == NULL)) {
            entry_free(new_entry);
            pthread_rwlock_unlock(&reg->lock);
            return WEFT_ERR_NOMEM;
        }
        new_entry->parsed = req->parsed;
        req->parsed = NULL;
        new_entry->c_parsed = req->c_parsed;
        req->c_parsed = NULL;
    }
    new_entry->kind = req->kind;
    new_entry->entry = req->entry;
    new_entry->host_entry = req->entry;
    new_entry->callback_mode = req->callback_mode;
    new_entry->c_entry = req->c_entry;
    new_entry->callback_arg_index = req->callback_arg_index;
    new_entry->vaargs_policy = req->vaargs_policy;
    new_entry->vaargs_type = req->vaargs_type;
    new_entry->include_terminator = req->include_terminator;
    atomic_init(&new_entry->guest_bridge, NULL);
    atomic_init(&new_entry->token, 0u);
    atomic_init(&new_entry->valid, 1);
    atomic_init(&new_entry->refs, 1u);
    atomic_init(&new_entry->retired, 0);

    if (reg->tail != NULL)
        reg->tail->next = new_entry;
    else
        reg->head = new_entry;
    reg->tail = new_entry;

    pthread_rwlock_unlock(&reg->lock);
    if (out != NULL)
        *out = new_entry;
    if (created_out != NULL)
        *created_out = 1;
    return WEFT_OK;
}

int weft_registry_register_func_ex(weft_registry *reg, const void *entry,
                                   const char *name, const char *signature,
                                   weft_reg_entry **out, int *created)
{
    reg_request req;
    char err[1];
    int rc;

    if (out != NULL)
        *out = NULL;
    if (created != NULL)
        *created = 0;
    if (reg == NULL || entry == NULL || !valid_nonempty(name))
        return WEFT_ERR_INVALID;
    if (!valid_nonempty(signature))
        return WEFT_ERR_INVALID;

    memset(&req, 0, sizeof(req));
    req.kind = WEFT_REG_KIND_FUNC;
    req.entry = entry;
    req.name = name;
    req.signature = signature;
    req.callback_arg_index = -1;
    rc = weft_sig_parse(signature, &req.parsed, err, 0);
    if (rc != WEFT_OK)
        return rc;
    rc = register_common(reg, &req, out, created);
    req_release_new(&req);
    return rc;
}

int weft_registry_register_func(weft_registry *reg, const void *entry,
                                const char *name, const char *signature,
                                weft_reg_entry **out)
{
    return weft_registry_register_func_ex(reg, entry, name, signature, out,
                                          NULL);
}

int weft_registry_register_func_with_callback_ex(
    weft_registry *reg, const void *entry, const char *name,
    const char *signature, const void *c_entry, const char *c_signature,
    weft_reg_entry **out, int *created)
{
    reg_request req;
    char err[1];
    int rc;

    if (out != NULL)
        *out = NULL;
    if (created != NULL)
        *created = 0;
    if (reg == NULL || entry == NULL || !valid_nonempty(name) ||
        !valid_nonempty(signature))
        return WEFT_ERR_INVALID;
    if (c_entry == NULL || !valid_nonempty(c_signature))
        return WEFT_ERR_INVALID;

    memset(&req, 0, sizeof(req));
    req.kind = WEFT_REG_KIND_FUNC;
    req.entry = entry;
    req.name = name;
    req.signature = signature;
    req.callback_mode = WEFT_REG_CALLBACK_SIGNATURE;
    req.c_entry = c_entry;
    req.c_signature = c_signature;
    req.callback_arg_index = -1;
    rc = weft_sig_parse(signature, &req.parsed, err, 0);
    if (rc != WEFT_OK)
        return rc;
    if (!signature_va_capable(req.parsed)) {
        req_release_new(&req);
        return WEFT_ERR_INVALID;
    }
    {
        size_t named = req.parsed->arg_count;
        if (named > 0 &&
            req.parsed->args[named - 1].kind == WEFT_SIG_VA_LIST)
            named--;
        if (named == 0) {
            req_release_new(&req);
            return WEFT_ERR_INVALID;
        }
    }
    rc = weft_sig_parse(c_signature, &req.c_parsed, err, 0);
    if (rc != WEFT_OK) {
        req_release_new(&req);
        return rc;
    }
    if (req.c_parsed->is_variadic ||
        req.c_parsed->ret.kind != WEFT_SIG_VOID ||
        req.c_parsed->arg_count != 2 ||
        req.c_parsed->args[0].kind != WEFT_SIG_PTR ||
        req.c_parsed->args[1].kind != WEFT_SIG_PTR) {
        req_release_new(&req);
        return WEFT_ERR_INVALID;
    }
    rc = register_common(reg, &req, out, created);
    req_release_new(&req);
    return rc;
}

int weft_registry_register_func_with_callback(
    weft_registry *reg, const void *entry, const char *name,
    const char *signature, const void *c_entry, const char *c_signature,
    weft_reg_entry **out)
{
    return weft_registry_register_func_with_callback_ex(
        reg, entry, name, signature, c_entry, c_signature, out, NULL);
}

int weft_registry_register_func_with_callback_arg_ex(
    weft_registry *reg, const void *entry, const char *name,
    const char *signature, const void *c_entry, const char *c_signature,
    int callback_arg_index, weft_reg_entry **out, int *created)
{
    reg_request req;
    char err[1];
    int rc;

    if (out != NULL)
        *out = NULL;
    if (created != NULL)
        *created = 0;
    if (reg == NULL || entry == NULL || !valid_nonempty(name) ||
        !valid_nonempty(signature))
        return WEFT_ERR_INVALID;
    if (c_entry == NULL || !valid_nonempty(c_signature) ||
        callback_arg_index < 0)
        return WEFT_ERR_INVALID;

    memset(&req, 0, sizeof(req));
    req.kind = WEFT_REG_KIND_FUNC;
    req.entry = entry;
    req.name = name;
    req.signature = signature;
    req.callback_mode = WEFT_REG_CALLBACK_ARG;
    req.c_entry = c_entry;
    req.c_signature = c_signature;
    req.callback_arg_index = callback_arg_index;
    rc = weft_sig_parse(signature, &req.parsed, err, 0);
    if (rc != WEFT_OK)
        return rc;
    if (!signature_va_capable(req.parsed)) {
        req_release_new(&req);
        return WEFT_ERR_INVALID;
    }
    {
        size_t named = req.parsed->arg_count;
        if (named > 0 &&
            req.parsed->args[named - 1].kind == WEFT_SIG_VA_LIST)
            named--;
        if ((size_t)callback_arg_index >= named) {
            req_release_new(&req);
            return WEFT_ERR_INVALID;
        }
    }
    rc = weft_sig_parse(c_signature, &req.c_parsed, err, 0);
    if (rc != WEFT_OK) {
        req_release_new(&req);
        return rc;
    }
    if (req.c_parsed->is_variadic ||
        req.c_parsed->ret.kind != WEFT_SIG_VOID ||
        req.c_parsed->arg_count != 2 ||
        req.c_parsed->args[0].kind != WEFT_SIG_PTR ||
        req.c_parsed->args[1].kind != WEFT_SIG_PTR) {
        req_release_new(&req);
        return WEFT_ERR_INVALID;
    }
    rc = register_common(reg, &req, out, created);
    req_release_new(&req);
    return rc;
}

int weft_registry_register_func_with_callback_arg(
    weft_registry *reg, const void *entry, const char *name,
    const char *signature, const void *c_entry, const char *c_signature,
    int callback_arg_index, weft_reg_entry **out)
{
    return weft_registry_register_func_with_callback_arg_ex(
        reg, entry, name, signature, c_entry, c_signature, callback_arg_index,
        out, NULL);
}

int weft_registry_register_func_with_vaargs_policy_ex(
    weft_registry *reg, const void *entry, const char *name,
    const char *signature, weft_vaargs_policy policy, char vaargs_type,
    int include_terminator, weft_reg_entry **out, int *created)
{
    reg_request req;
    char err[1];
    int rc;

    if (out != NULL)
        *out = NULL;
    if (created != NULL)
        *created = 0;
    if (reg == NULL || entry == NULL || !valid_nonempty(name) ||
        !valid_nonempty(signature))
        return WEFT_ERR_INVALID;
    if (policy != WEFT_VAARGS_NONE &&
        policy != WEFT_VAARGS_NULL_TERMINATED)
        return WEFT_ERR_INVALID;
    if (include_terminator != 0 && include_terminator != 1)
        return WEFT_ERR_INVALID;
    if (!valid_vaargs_type(vaargs_type))
        return WEFT_ERR_INVALID;
    if (policy == WEFT_VAARGS_NONE &&
        (vaargs_type != 0 || include_terminator != 0))
        return WEFT_ERR_INVALID;
    if (policy == WEFT_VAARGS_NULL_TERMINATED && vaargs_type == 0)
        return WEFT_ERR_INVALID;
    /* Task 3.3 / LIF-20: registration and runtime planning share the same
     * support rule -- NULL_TERMINATED currently only supports pointer ('p')
     * elements. Reject other types before any entry/bridge is created. */
    if (policy == WEFT_VAARGS_NULL_TERMINATED && vaargs_type != 'p')
        return WEFT_ERR_UNSUPPORTED;

    memset(&req, 0, sizeof(req));
    req.kind = WEFT_REG_KIND_FUNC;
    req.entry = entry;
    req.name = name;
    req.signature = signature;
    req.callback_arg_index = -1;
    req.vaargs_policy = policy;
    req.vaargs_type = vaargs_type;
    req.include_terminator = include_terminator;
    rc = weft_sig_parse(signature, &req.parsed, err, 0);
    if (rc != WEFT_OK)
        return rc;
    if (policy == WEFT_VAARGS_NULL_TERMINATED &&
        !req.parsed->is_variadic) {
        req_release_new(&req);
        return WEFT_ERR_INVALID;
    }
    rc = register_common(reg, &req, out, created);
    req_release_new(&req);
    return rc;
}

int weft_registry_register_func_with_vaargs_policy(
    weft_registry *reg, const void *entry, const char *name,
    const char *signature, weft_vaargs_policy policy, char vaargs_type,
    int include_terminator, weft_reg_entry **out)
{
    return weft_registry_register_func_with_vaargs_policy_ex(
        reg, entry, name, signature, policy, vaargs_type, include_terminator,
        out, NULL);
}

int weft_registry_register_hostdata_ex(weft_registry *reg, const void *addr,
                                       const char *name, weft_reg_entry **out,
                                       int *created)
{
    reg_request req;

    if (out != NULL)
        *out = NULL;
    if (created != NULL)
        *created = 0;
    if (reg == NULL || addr == NULL || !valid_nonempty(name))
        return WEFT_ERR_INVALID;
    memset(&req, 0, sizeof(req));
    req.kind = WEFT_REG_KIND_DATA;
    req.entry = addr;
    req.name = name;
    req.callback_arg_index = -1;
    return register_common(reg, &req, out, created);
}

int weft_registry_register_hostdata(weft_registry *reg, const void *addr,
                                    const char *name, weft_reg_entry **out)
{
    return weft_registry_register_hostdata_ex(reg, addr, name, out, NULL);
}

int weft_registry_unregister(weft_registry *reg, const void *entry,
                             const char *name)
{
    weft_reg_entry *e;

    if (reg == NULL || entry == NULL || !valid_nonempty(name))
        return WEFT_ERR_INVALID;
    pthread_rwlock_wrlock(&reg->lock);
    for (e = reg->head; e != NULL; e = e->next) {
        if (!entry_is_active(e) || strcmp(e->name, name) != 0 ||
            e->entry != entry)
            continue;
        atomic_store_explicit(&e->valid, 0, memory_order_release);
        pthread_rwlock_unlock(&reg->lock);
        return WEFT_OK;
    }
    pthread_rwlock_unlock(&reg->lock);
    return WEFT_ERR_NOT_FOUND;
}

int weft_registry_unregister_if_unbound(weft_registry *reg, const void *entry,
                                        const char *name)
{
    weft_reg_entry *e;

    if (reg == NULL || entry == NULL || !valid_nonempty(name))
        return WEFT_ERR_INVALID;
    pthread_rwlock_wrlock(&reg->lock);
    for (e = reg->head; e != NULL; e = e->next) {
        if (!entry_is_active(e) || strcmp(e->name, name) != 0 ||
            e->entry != entry)
            continue;
        if (atomic_load_explicit(&e->guest_bridge, memory_order_acquire) !=
                NULL ||
            atomic_load_explicit(&e->token, memory_order_acquire) != 0) {
            pthread_rwlock_unlock(&reg->lock);
            return WEFT_ERR_CONFLICT;
        }
        atomic_store_explicit(&e->valid, 0, memory_order_release);
        pthread_rwlock_unlock(&reg->lock);
        return WEFT_OK;
    }
    pthread_rwlock_unlock(&reg->lock);
    return WEFT_ERR_NOT_FOUND;
}

static int find_by_name_common(weft_registry *reg, const char *name,
                               weft_reg_kind kind, int include_invalid,
                               int acquire, const weft_reg_entry **out)
{
    weft_reg_entry *e;
    const weft_reg_entry *tombstone = NULL;
    int kind_seen_mismatch = 0;

    if (out == NULL)
        return WEFT_ERR_INVALID;
    *out = NULL;
    if (reg == NULL || !valid_nonempty(name))
        return WEFT_ERR_INVALID;
    pthread_rwlock_rdlock(&reg->lock);
    for (e = reg->head; e != NULL; e = e->next) {
        if (strcmp(e->name, name) != 0)
            continue;
        if (kind != WEFT_REG_KIND_ANY && e->kind != kind) {
            kind_seen_mismatch = 1;
            continue;
        }
        if (entry_is_active(e)) {
            if (acquire)
                entry_acquire_internal(e);
            *out = e;
            pthread_rwlock_unlock(&reg->lock);
            return WEFT_OK;
        }
        if (tombstone == NULL)
            tombstone = e;
    }
    if (include_invalid && tombstone != NULL) {
        if (acquire)
            entry_acquire_internal((weft_reg_entry *)tombstone);
        *out = tombstone;
        pthread_rwlock_unlock(&reg->lock);
        return WEFT_OK;
    }
    pthread_rwlock_unlock(&reg->lock);
    return kind_seen_mismatch ? WEFT_ERR_CONFLICT : WEFT_ERR_NOT_FOUND;
}

int weft_registry_find_by_name_ex(weft_registry *reg, const char *name,
                                  weft_reg_kind kind, int include_invalid,
                                  const weft_reg_entry **out)
{
    return find_by_name_common(reg, name, kind, include_invalid, 1, out);
}

int weft_registry_find_by_name(weft_registry *reg, const char *name,
                               weft_reg_kind kind,
                               const weft_reg_entry **out)
{
    return find_by_name_common(reg, name, kind, 0, 1, out);
}

int weft_registry_find_by_name_acquire(weft_registry *reg, const char *name,
                                       weft_reg_kind kind,
                                       const weft_reg_entry **out)
{
    return find_by_name_common(reg, name, kind, 0, 1, out);
}

int weft_registry_find_by_name_ex_acquire(weft_registry *reg,
                                          const char *name,
                                          weft_reg_kind kind,
                                          int include_invalid,
                                          const weft_reg_entry **out)
{
    return find_by_name_common(reg, name, kind, include_invalid, 1, out);
}

static int find_by_entry_common(weft_registry *reg, const void *entry,
                                const char *signature, int include_invalid,
                                int acquire, const weft_reg_entry **out)
{
    weft_reg_entry *e;
    const weft_reg_entry *tombstone = NULL;

    if (out == NULL)
        return WEFT_ERR_INVALID;
    *out = NULL;
    if (reg == NULL || entry == NULL)
        return WEFT_ERR_INVALID;
    pthread_rwlock_rdlock(&reg->lock);
    for (e = reg->head; e != NULL; e = e->next) {
        if (e->entry != entry)
            continue;
        if (signature != NULL) {
            if (e->kind != WEFT_REG_KIND_FUNC || e->signature == NULL ||
                strcmp(e->signature, signature) != 0)
                continue;
        }
        if (entry_is_active(e)) {
            if (acquire)
                entry_acquire_internal(e);
            *out = e;
            pthread_rwlock_unlock(&reg->lock);
            return WEFT_OK;
        }
        if (tombstone == NULL)
            tombstone = e;
    }
    if (include_invalid && tombstone != NULL) {
        if (acquire)
            entry_acquire_internal((weft_reg_entry *)tombstone);
        *out = tombstone;
        pthread_rwlock_unlock(&reg->lock);
        return WEFT_OK;
    }
    pthread_rwlock_unlock(&reg->lock);
    return WEFT_ERR_NOT_FOUND;
}

int weft_registry_find_by_entry_ex(weft_registry *reg, const void *entry,
                                   const char *signature, int include_invalid,
                                   const weft_reg_entry **out)
{
    return find_by_entry_common(reg, entry, signature, include_invalid, 1,
                                out);
}

int weft_registry_find_by_entry(weft_registry *reg, const void *entry,
                                const char *signature,
                                const weft_reg_entry **out)
{
    return find_by_entry_common(reg, entry, signature, 0, 1, out);
}

int weft_registry_find_by_entry_acquire(weft_registry *reg,
                                        const void *entry,
                                        const char *signature,
                                        const weft_reg_entry **out)
{
    return find_by_entry_common(reg, entry, signature, 0, 1, out);
}

int weft_registry_find_by_entry_ex_acquire(weft_registry *reg,
                                           const void *entry,
                                           const char *signature,
                                           int include_invalid,
                                           const weft_reg_entry **out)
{
    return find_by_entry_common(reg, entry, signature, include_invalid, 1,
                                out);
}

static int find_by_token_common(weft_registry *reg, uint32_t token,
                                int acquire, const weft_reg_entry **out)
{
    weft_reg_entry *e;

    if (out == NULL)
        return WEFT_ERR_INVALID;
    *out = NULL;
    if (reg == NULL || token == 0)
        return WEFT_ERR_INVALID;
    pthread_rwlock_rdlock(&reg->lock);
    for (e = reg->head; e != NULL; e = e->next) {
        if (atomic_load_explicit(&e->token, memory_order_acquire) == token) {
            if (acquire)
                entry_acquire_internal(e);
            *out = e;
            pthread_rwlock_unlock(&reg->lock);
            return WEFT_OK;
        }
    }
    pthread_rwlock_unlock(&reg->lock);
    return WEFT_ERR_NOT_FOUND;
}

int weft_registry_find_by_token(weft_registry *reg, uint32_t token,
                                const weft_reg_entry **out)
{
    return find_by_token_common(reg, token, 1, out);
}

int weft_registry_find_by_token_acquire(weft_registry *reg, uint32_t token,
                                        const weft_reg_entry **out)
{
    return find_by_token_common(reg, token, 1, out);
}

static int token_reserved_locked(weft_registry *reg, uint32_t token,
                                 weft_token_reservation ***link_out)
{
    weft_token_reservation **link = &reg->reserved_tokens;

    while (*link != NULL) {
        if ((*link)->token == token) {
            if (link_out != NULL)
                *link_out = link;
            return 1;
        }
        link = &(*link)->next;
    }
    return 0;
}

static int alloc_fresh_token_locked(weft_registry *reg, uint32_t *out)
{
    uint32_t assigned;
    int collision;

    if (reg->token_exhausted)
        return WEFT_ERR_CONFLICT;
    assigned = reg->next_token;
    do {
        collision = 0;
        if (assigned == 0)
            assigned = 1;
        if (token_reserved_locked(reg, assigned, NULL)) {
            collision = 1;
        } else {
            weft_reg_entry *e;
            for (e = reg->head; e != NULL; e = e->next) {
                if (atomic_load_explicit(&e->token, memory_order_acquire) ==
                    assigned) {
                    collision = 1;
                    break;
                }
            }
        }
        if (collision) {
            if (assigned == UINT32_MAX) {
                reg->token_exhausted = 1;
                return WEFT_ERR_CONFLICT;
            }
            assigned++;
        }
    } while (collision || assigned == 0);
    *out = assigned;
    if (assigned == UINT32_MAX)
        reg->token_exhausted = 1;
    else
        reg->next_token = assigned + 1;
    return WEFT_OK;
}

int weft_registry_reserve_token(weft_registry *reg, uint32_t *token_out)
{
    weft_token_reservation *node;
    uint32_t token = 0;
    int rc;

    if (token_out != NULL)
        *token_out = 0;
    if (reg == NULL || token_out == NULL)
        return WEFT_ERR_INVALID;
    node = (weft_token_reservation *)calloc(1, sizeof(*node));
    if (node == NULL)
        return WEFT_ERR_NOMEM;
    pthread_rwlock_wrlock(&reg->lock);
    rc = alloc_fresh_token_locked(reg, &token);
    if (rc == WEFT_OK) {
        node->token = token;
        node->next = reg->reserved_tokens;
        reg->reserved_tokens = node;
        *token_out = token;
    }
    pthread_rwlock_unlock(&reg->lock);
    if (rc != WEFT_OK)
        free(node);
    return rc;
}

void weft_registry_release_token(weft_registry *reg, uint32_t token)
{
    weft_token_reservation **link = NULL;

    if (reg == NULL || token == 0)
        return;
    pthread_rwlock_wrlock(&reg->lock);
    if (token_reserved_locked(reg, token, &link) && link != NULL) {
        weft_token_reservation *node = *link;
        *link = node->next;
        free(node);
    }
    pthread_rwlock_unlock(&reg->lock);
}

int weft_registry_set_bridge(weft_registry *reg, const void *entry,
                             const char *name, void *guest_bridge,
                             uint32_t token)
{
    weft_reg_entry *e;
    weft_reg_entry *target = NULL;
    uint32_t assigned;
    void *existing_bridge;
    uint32_t existing_token;
    int reserved = 0;
    weft_token_reservation **reservation_link = NULL;

    if (reg == NULL || entry == NULL || !valid_nonempty(name) ||
        guest_bridge == NULL)
        return WEFT_ERR_INVALID;
    pthread_rwlock_wrlock(&reg->lock);
    for (e = reg->head; e != NULL; e = e->next) {
        if (entry_is_active(e) && strcmp(e->name, name) == 0 &&
            e->entry == entry) {
            target = e;
            break;
        }
    }
    if (target == NULL) {
        pthread_rwlock_unlock(&reg->lock);
        return WEFT_ERR_NOT_FOUND;
    }

    existing_bridge =
        atomic_load_explicit(&target->guest_bridge, memory_order_acquire);
    existing_token =
        atomic_load_explicit(&target->token, memory_order_acquire);

    /* Write-once binding. Repeats are idempotent only for the same pair. */
    if (existing_bridge != NULL || existing_token != 0) {
        if (existing_bridge == guest_bridge &&
            (token == 0 || token == existing_token)) {
            if (token != 0) {
                weft_token_reservation **idle_link = NULL;
                if (token_reserved_locked(reg, token, &idle_link) &&
                    idle_link != NULL) {
                    weft_token_reservation *node = *idle_link;
                    *idle_link = node->next;
                    free(node);
                }
            }
            pthread_rwlock_unlock(&reg->lock);
            return WEFT_OK;
        }
        pthread_rwlock_unlock(&reg->lock);
        return WEFT_ERR_CONFLICT;
    }

    if (token == 0) {
        int rc = alloc_fresh_token_locked(reg, &assigned);
        if (rc != WEFT_OK) {
            pthread_rwlock_unlock(&reg->lock);
            return rc;
        }
    } else {
        /* Explicit tokens must be fresh and never reused (including pruned
         * tombstone tokens). A token reserved through reserve_token() may be
         * published after a later reservation (out-of-order), which is
         * required for concurrent registrations. */
        reserved = token_reserved_locked(reg, token, &reservation_link);
        if (!reserved) {
            if (reg->token_exhausted || token < reg->next_token) {
                pthread_rwlock_unlock(&reg->lock);
                return WEFT_ERR_CONFLICT;
            }
            if (token_reserved_locked(reg, token, NULL)) {
                pthread_rwlock_unlock(&reg->lock);
                return WEFT_ERR_CONFLICT;
            }
        }
        for (e = reg->head; e != NULL; e = e->next) {
            if (e != target &&
                atomic_load_explicit(&e->token, memory_order_acquire) ==
                    token) {
                pthread_rwlock_unlock(&reg->lock);
                return WEFT_ERR_CONFLICT;
            }
        }
        assigned = token;
        if (reserved && reservation_link != NULL) {
            weft_token_reservation *node = *reservation_link;
            *reservation_link = node->next;
            free(node);
        }
        if (assigned == UINT32_MAX) {
            reg->token_exhausted = 1;
        } else if (!reserved || assigned >= reg->next_token) {
            reg->next_token = assigned + 1;
        }
    }

    /* Both fields are only written once, under the write lock; readers use
     * atomic loads, so publishing them here is race-free. */
    atomic_store_explicit(&target->guest_bridge, guest_bridge,
                          memory_order_release);
    atomic_store_explicit(&target->token, assigned, memory_order_release);
    pthread_rwlock_unlock(&reg->lock);
    return WEFT_OK;
}

int weft_registry_clear_bridge(weft_registry *reg, const void *entry,
                               const char *name)
{
    weft_reg_entry *e;

    if (reg == NULL || entry == NULL || !valid_nonempty(name))
        return WEFT_ERR_INVALID;
    pthread_rwlock_wrlock(&reg->lock);
    for (e = reg->head; e != NULL; e = e->next) {
        if (entry_is_active(e) && strcmp(e->name, name) == 0 &&
            e->entry == entry) {
            if (atomic_load_explicit(&e->guest_bridge,
                                     memory_order_acquire) != NULL ||
                atomic_load_explicit(&e->token, memory_order_acquire) != 0) {
                pthread_rwlock_unlock(&reg->lock);
                return WEFT_ERR_CONFLICT;
            }
            pthread_rwlock_unlock(&reg->lock);
            return WEFT_OK;
        }
    }
    pthread_rwlock_unlock(&reg->lock);
    return WEFT_ERR_NOT_FOUND;
}

int weft_registry_entry_is_valid(const weft_reg_entry *entry)
{
    if (entry == NULL)
        return 0;
    return entry_is_active(entry);
}

int weft_registry_foreach(weft_registry *reg, int include_invalid,
                          weft_registry_visit_fn fn, void *user)
{
    const weft_reg_entry **snapshot = NULL;
    size_t count = 0;
    size_t cap = 0;
    weft_reg_entry *e;
    size_t i;
    int rc = WEFT_OK;

    if (reg == NULL || fn == NULL)
        return WEFT_ERR_INVALID;

    pthread_rwlock_rdlock(&reg->lock);
    for (e = reg->head; e != NULL; e = e->next) {
        if (!include_invalid && !entry_is_active(e))
            continue;
        if (count == cap) {
            size_t new_cap = cap == 0 ? 16 : cap * 2;
            const weft_reg_entry **ns =
                (const weft_reg_entry **)realloc(snapshot,
                                                 new_cap * sizeof(*ns));
            if (ns == NULL) {
                pthread_rwlock_unlock(&reg->lock);
                free(snapshot);
                return WEFT_ERR_NOMEM;
            }
            snapshot = ns;
            cap = new_cap;
        }
        snapshot[count++] = e;
    }
    /* Pin every snapshot entry while still under the read lock so a visitor
     * may unregister/prune (or even destroy the registry) without invalidating
     * the pointers visited later in this snapshot. */
    for (i = 0; i < count; i++)
        entry_acquire_internal((weft_reg_entry *)snapshot[i]);
    pthread_rwlock_unlock(&reg->lock);

    for (i = 0; i < count; i++) {
        rc = fn(snapshot[i], user);
        if (rc != 0)
            break;
    }
    for (i = 0; i < count; i++)
        entry_release((weft_reg_entry *)snapshot[i]);
    free(snapshot);
    return rc;
}
