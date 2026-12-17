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

struct weft_registry {
    pthread_rwlock_t lock;
    weft_reg_entry *head;
    weft_reg_entry *tail;
    uint32_t next_token;
    int token_exhausted;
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

    if (reg == NULL)
        return;
    reg_slot_remove(reg);
    e = reg->head;
    while (e != NULL) {
        weft_reg_entry *next = e->next;
        entry_free(e);
        e = next;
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
            entry_free(e);
            removed++;
        } else {
            reg->tail = e;
            link = &e->next;
        }
    }
    pthread_rwlock_unlock(&reg->lock);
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
                           weft_reg_entry **out)
{
    weft_reg_entry *e;
    weft_reg_entry *new_entry;

    if (out != NULL)
        *out = NULL;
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

    /* Same function pointer with a different signature conflicts globally. */
    if (req->kind == WEFT_REG_KIND_FUNC) {
        for (e = reg->head; e != NULL; e = e->next) {
            if (!entry_is_active(e) || e->kind != WEFT_REG_KIND_FUNC)
                continue;
            if (e->entry == req->entry &&
                strcmp(e->signature, req->signature) != 0) {
                pthread_rwlock_unlock(&reg->lock);
                return WEFT_ERR_CONFLICT;
            }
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

    if (reg->tail != NULL)
        reg->tail->next = new_entry;
    else
        reg->head = new_entry;
    reg->tail = new_entry;

    pthread_rwlock_unlock(&reg->lock);
    if (out != NULL)
        *out = new_entry;
    return WEFT_OK;
}

int weft_registry_register_func(weft_registry *reg, const void *entry,
                                const char *name, const char *signature,
                                weft_reg_entry **out)
{
    reg_request req;
    char err[1];
    int rc;

    if (out != NULL)
        *out = NULL;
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
    rc = register_common(reg, &req, out);
    req_release_new(&req);
    return rc;
}

int weft_registry_register_func_with_callback(
    weft_registry *reg, const void *entry, const char *name,
    const char *signature, const void *c_entry, const char *c_signature,
    weft_reg_entry **out)
{
    reg_request req;
    char err[1];
    int rc;

    if (out != NULL)
        *out = NULL;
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
    rc = register_common(reg, &req, out);
    req_release_new(&req);
    return rc;
}

int weft_registry_register_func_with_callback_arg(
    weft_registry *reg, const void *entry, const char *name,
    const char *signature, const void *c_entry, const char *c_signature,
    int callback_arg_index, weft_reg_entry **out)
{
    reg_request req;
    char err[1];
    int rc;

    if (out != NULL)
        *out = NULL;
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
    rc = register_common(reg, &req, out);
    req_release_new(&req);
    return rc;
}

int weft_registry_register_func_with_vaargs_policy(
    weft_registry *reg, const void *entry, const char *name,
    const char *signature, weft_vaargs_policy policy, char vaargs_type,
    int include_terminator, weft_reg_entry **out)
{
    reg_request req;
    char err[1];
    int rc;

    if (out != NULL)
        *out = NULL;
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
    rc = register_common(reg, &req, out);
    req_release_new(&req);
    return rc;
}

int weft_registry_register_hostdata(weft_registry *reg, const void *addr,
                                    const char *name, weft_reg_entry **out)
{
    reg_request req;

    if (out != NULL)
        *out = NULL;
    if (reg == NULL || addr == NULL || !valid_nonempty(name))
        return WEFT_ERR_INVALID;
    memset(&req, 0, sizeof(req));
    req.kind = WEFT_REG_KIND_DATA;
    req.entry = addr;
    req.name = name;
    req.callback_arg_index = -1;
    return register_common(reg, &req, out);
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

int weft_registry_find_by_name_ex(weft_registry *reg, const char *name,
                                  weft_reg_kind kind, int include_invalid,
                                  const weft_reg_entry **out)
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
            *out = e;
            pthread_rwlock_unlock(&reg->lock);
            return WEFT_OK;
        }
        if (tombstone == NULL)
            tombstone = e;
    }
    if (include_invalid && tombstone != NULL) {
        *out = tombstone;
        pthread_rwlock_unlock(&reg->lock);
        return WEFT_OK;
    }
    pthread_rwlock_unlock(&reg->lock);
    return kind_seen_mismatch ? WEFT_ERR_CONFLICT : WEFT_ERR_NOT_FOUND;
}

int weft_registry_find_by_name(weft_registry *reg, const char *name,
                               weft_reg_kind kind,
                               const weft_reg_entry **out)
{
    return weft_registry_find_by_name_ex(reg, name, kind, 0, out);
}

int weft_registry_find_by_entry_ex(weft_registry *reg, const void *entry,
                                   const char *signature, int include_invalid,
                                   const weft_reg_entry **out)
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
            *out = e;
            pthread_rwlock_unlock(&reg->lock);
            return WEFT_OK;
        }
        if (tombstone == NULL)
            tombstone = e;
    }
    if (include_invalid && tombstone != NULL) {
        *out = tombstone;
        pthread_rwlock_unlock(&reg->lock);
        return WEFT_OK;
    }
    pthread_rwlock_unlock(&reg->lock);
    return WEFT_ERR_NOT_FOUND;
}

int weft_registry_find_by_entry(weft_registry *reg, const void *entry,
                                const char *signature,
                                const weft_reg_entry **out)
{
    return weft_registry_find_by_entry_ex(reg, entry, signature, 0, out);
}

int weft_registry_find_by_token(weft_registry *reg, uint32_t token,
                                const weft_reg_entry **out)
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
            *out = e;
            pthread_rwlock_unlock(&reg->lock);
            return WEFT_OK;
        }
    }
    pthread_rwlock_unlock(&reg->lock);
    return WEFT_ERR_NOT_FOUND;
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
            pthread_rwlock_unlock(&reg->lock);
            return WEFT_OK;
        }
        pthread_rwlock_unlock(&reg->lock);
        return WEFT_ERR_CONFLICT;
    }

    if (token == 0) {
        int collision;
        if (reg->token_exhausted) {
            pthread_rwlock_unlock(&reg->lock);
            return WEFT_ERR_CONFLICT;
        }
        assigned = reg->next_token;
        do {
            collision = 0;
            if (assigned == 0)
                assigned = 1;
            for (e = reg->head; e != NULL; e = e->next) {
                if (e != target &&
                    atomic_load_explicit(&e->token, memory_order_acquire) ==
                        assigned) {
                    collision = 1;
                    break;
                }
            }
            if (collision) {
                if (assigned == UINT32_MAX) {
                    pthread_rwlock_unlock(&reg->lock);
                    return WEFT_ERR_CONFLICT;
                }
                assigned++;
            }
        } while (collision || assigned == 0);
        if (assigned == UINT32_MAX)
            reg->token_exhausted = 1;
        else
            reg->next_token = assigned + 1;
    } else {
        /* Explicit tokens must be fresh and monotonic; tokens are never
         * reused, including tokens belonging to pruned tombstones. */
        if (reg->token_exhausted || token < reg->next_token) {
            pthread_rwlock_unlock(&reg->lock);
            return WEFT_ERR_CONFLICT;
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
        if (assigned == UINT32_MAX)
            reg->token_exhausted = 1;
        else
            reg->next_token = assigned + 1;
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
    pthread_rwlock_unlock(&reg->lock);

    for (i = 0; i < count; i++) {
        rc = fn(snapshot[i], user);
        if (rc != 0)
            break;
    }
    free(snapshot);
    return rc;
}
