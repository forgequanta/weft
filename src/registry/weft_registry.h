#ifndef WEFT_REGISTRY_H
#define WEFT_REGISTRY_H

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

#include "weft_types.h"
#include "sig/weft_sig.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Host symbol registry (task 4.1, lifetime hardening task 3.3).
 *
 * An explicit registry handle isolates state between engine instances/tests.
 * All mutation and lookup functions are thread-safe (pthread_rwlock).
 * Entry identity fields (kind/entry/name/signature/parsed and callback/vaargs
 * metadata) are immutable after publication. Runtime state fields `valid`,
 * `token` and `guest_bridge` are C11 atomics so callers may safely read them
 * after the lock is released; token/guest_bridge are write-once (see
 * set_bridge). Entries are reference counted: the registry owns one reference
 * while an entry is linked, readers that use an entry after dropping the
 * registry lock acquire a reference via the *_acquire find variants or
 * weft_registry_entry_acquire(), and release it with
 * weft_registry_entry_release().
 *
 * Unregistering marks an entry invalid/tombstoned instead of freeing it so
 * bridge/JIT caches can never observe a dangling pointer. prune() and
 * destroy() unlink/retire entries under the lock and drop the registry's
 * owner reference outside the lock; memory is freed only when the last reader
 * reference is released (delayed reclaim), so snapshots/visitors and
 * in-flight readers never observe a use-after-free. All find_* APIs return an
 * owned reference that callers release with weft_registry_entry_release().
 */

typedef struct weft_registry weft_registry;

typedef enum {
    WEFT_REG_KIND_ANY = 0,  /* lookup filter only */
    WEFT_REG_KIND_FUNC = 1, /* callable host function */
    WEFT_REG_KIND_DATA = 2  /* non-callable host data symbol */
} weft_reg_kind;

typedef enum {
    WEFT_REG_CALLBACK_NONE = 0,
    WEFT_REG_CALLBACK_SIGNATURE = 1, /* runtime signature callback */
    WEFT_REG_CALLBACK_ARG = 2        /* callback + fixed arg index */
} weft_reg_callback_mode;

typedef struct weft_reg_entry {
    weft_reg_kind kind;
    const void *entry;       /* host function pointer or data address */
    const void *host_entry;  /* alias of entry for bridge code */
    _Atomic(void *) guest_bridge; /* optional x86 bridge, write-once */
    _Atomic uint32_t token;       /* optional token id (0 = unset), write-once */
    _Atomic int valid;            /* 1 = active, 0 = tombstoned */
    _Atomic uint32_t refs;        /* owner + acquired reader refs */
    _Atomic int retired;          /* 1 after unlinked from registry list */
    char *name;
    char *signature;         /* NULL for data entries */
    weft_sig_parsed *parsed; /* NULL for data entries */

    /* Callback registration metadata (4.2/4.4/4.5). */
    weft_reg_callback_mode callback_mode;
    const void *c_entry;
    char *c_signature;
    weft_sig_parsed *c_parsed;
    int callback_arg_index;  /* -1 unless callback_mode == ARG */

    /* Variadic policy metadata (4.4). */
    weft_vaargs_policy vaargs_policy;
    char vaargs_type;
    int include_terminator;

    struct weft_reg_entry *next;
} weft_reg_entry;

/* Lifecycle. clear() marks every entry invalid (tombstones are retained so
 * concurrent readers holding entry pointers never UAF); prune() unlinks all
 * invalid entries and drops the registry owner reference outside the lock,
 * freeing each entry when its last acquired reader reference is released.
 * Tokens are never reused, so after prune an old token lookup returns
 * WEFT_ERR_NOT_FOUND. destroy() detaches every entry and drops the registry
 * owner references outside the lock; entries still held by readers are freed
 * on their final release. */
int weft_registry_create(weft_registry **out);
void weft_registry_destroy(weft_registry *reg);
int weft_registry_clear(weft_registry *reg);
int weft_registry_prune(weft_registry *reg, size_t *removed_out);

/* Registration. On conflict/reuse rules:
 *  - same name + same signature + same entry + identical metadata reuses the
 *    existing entry; metadata (callback/vaargs) is part of registration
 *    identity: adding metadata later, changing it, or omitting it on a repeat
 *    registration of a metadata-bearing entry returns WEFT_ERR_CONFLICT;
 *  - same name with a different kind/signature/entry returns WEFT_ERR_CONFLICT;
 *  - same pointer with a different signature returns WEFT_ERR_CONFLICT;
 *  - same pointer/signature under a different name creates an alias entry
 *    (matches the public callback registration contract; aliases share the
 *    same engine bridge for the host function pointer);
 *  - a tombstoned entry is invisible to reuse checks: registering the same
 *    name/pointer/signature after unregister/clear creates a fresh active
 *    entry (reported as *created = 1 by *_ex variants) while the old tombstone
 *    remains findable by token until prune()/destroy();
 *  - *_ex registration variants atomically report *created (1 = new entry,
 *    0 = reused existing active entry);
 *  - hostfunc and hostdata share one name namespace.
 *
 * Signature validation rules:
 *  - callback/with_callback_arg requires a variadic-or-va_list signature and
 *    callback_arg_index in [0, named_arg_count) where named_arg_count excludes
 *    a trailing 'A' argument; callback c_signature must parse and for 4.4
 *    dispatch should be vFpp-style;
 *  - vaargs policy NULL_TERMINATED requires a V-tail variadic signature and a
 *    non-zero valid vaargs_type; policy NONE requires vaargs_type == 0 and
 *    include_terminator == 0;
 *  - c_signature is validated with weft_sig_parse (no stricter shape check).
 */
int weft_registry_register_func(weft_registry *reg, const void *entry,
                                const char *name, const char *signature,
                                weft_reg_entry **out);
int weft_registry_register_func_ex(weft_registry *reg, const void *entry,
                                   const char *name, const char *signature,
                                   weft_reg_entry **out, int *created);
int weft_registry_register_func_with_callback(
    weft_registry *reg, const void *entry, const char *name,
    const char *signature, const void *c_entry, const char *c_signature,
    weft_reg_entry **out);
int weft_registry_register_func_with_callback_ex(
    weft_registry *reg, const void *entry, const char *name,
    const char *signature, const void *c_entry, const char *c_signature,
    weft_reg_entry **out, int *created);
int weft_registry_register_func_with_callback_arg(
    weft_registry *reg, const void *entry, const char *name,
    const char *signature, const void *c_entry, const char *c_signature,
    int callback_arg_index, weft_reg_entry **out);
int weft_registry_register_func_with_callback_arg_ex(
    weft_registry *reg, const void *entry, const char *name,
    const char *signature, const void *c_entry, const char *c_signature,
    int callback_arg_index, weft_reg_entry **out, int *created);
int weft_registry_register_func_with_vaargs_policy(
    weft_registry *reg, const void *entry, const char *name,
    const char *signature, weft_vaargs_policy policy, char vaargs_type,
    int include_terminator, weft_reg_entry **out);
int weft_registry_register_func_with_vaargs_policy_ex(
    weft_registry *reg, const void *entry, const char *name,
    const char *signature, weft_vaargs_policy policy, char vaargs_type,
    int include_terminator, weft_reg_entry **out, int *created);
int weft_registry_register_hostdata(weft_registry *reg, const void *addr,
                                    const char *name, weft_reg_entry **out);
int weft_registry_register_hostdata_ex(weft_registry *reg, const void *addr,
                                       const char *name, weft_reg_entry **out,
                                       int *created);

/* Unregister by entry + name; marks entry invalid (tombstone). */
int weft_registry_unregister(weft_registry *reg, const void *entry,
                             const char *name);

/* Roll back a registration created by the caller only if the entry is still
 * active and has not been published by a concurrent thread (guest_bridge and
 * token both unset). Returns WEFT_OK on rollback, WEFT_ERR_CONFLICT if another
 * thread already bound the entry, or WEFT_ERR_NOT_FOUND. */
int weft_registry_unregister_if_unbound(weft_registry *reg, const void *entry,
                                        const char *name);

/* Task 3.3 unified lifetime contract: ALL find_* APIs below (including the
 * historically-named non-_acquire variants and weft_hostfunc_find_*) return
 * an entry with one acquired reference owned by the caller. Callers MUST pair
 * every successful lookup with weft_registry_entry_release(entry), including
 * error/early-return paths. prune()/destroy() only unlink and mark entries
 * retired; the entry memory (and its signature strings/parsed IR) is freed
 * only when the last acquired reference is released, so a pointer returned by
 * any find_* remains valid across concurrent unregister/prune/destroy until
 * released. The *_acquire names are retained as aliases with identical
 * ownership semantics. */
void weft_registry_entry_acquire(const weft_reg_entry *entry);
void weft_registry_entry_release(const weft_reg_entry *entry);
int weft_registry_find_by_name_acquire(weft_registry *reg, const char *name,
                                       weft_reg_kind kind,
                                       const weft_reg_entry **out);
int weft_registry_find_by_name_ex_acquire(weft_registry *reg,
                                          const char *name,
                                          weft_reg_kind kind,
                                          int include_invalid,
                                          const weft_reg_entry **out);
int weft_registry_find_by_entry_acquire(weft_registry *reg,
                                        const void *entry,
                                        const char *signature,
                                        const weft_reg_entry **out);
int weft_registry_find_by_entry_ex_acquire(weft_registry *reg,
                                           const void *entry,
                                           const char *signature,
                                           int include_invalid,
                                           const weft_reg_entry **out);
int weft_registry_find_by_token_acquire(weft_registry *reg, uint32_t token,
                                        const weft_reg_entry **out);

/* Lookups.
 *  - find_by_name / find_by_entry return active entries only; the *_ex
 *    variants include tombstones when include_invalid != 0.
 *  - kind == WEFT_REG_KIND_ANY accepts either kind; a kind mismatch returns
 *    WEFT_ERR_CONFLICT.
 *  - signature == NULL in find_by_entry matches any signature/kind.
 *  - find_by_token is reserved for dispatcher/JIT cache safety: it ALWAYS
 *    includes tombstones (caller must check weft_registry_entry_is_valid or
 *    atomic entry->valid). After prune the token returns NOT_FOUND. */
int weft_registry_find_by_name(weft_registry *reg, const char *name,
                               weft_reg_kind kind,
                               const weft_reg_entry **out);
int weft_registry_find_by_name_ex(weft_registry *reg, const char *name,
                                  weft_reg_kind kind, int include_invalid,
                                  const weft_reg_entry **out);
int weft_registry_find_by_entry(weft_registry *reg, const void *entry,
                                const char *signature,
                                const weft_reg_entry **out);
int weft_registry_find_by_entry_ex(weft_registry *reg, const void *entry,
                                   const char *signature, int include_invalid,
                                   const weft_reg_entry **out);
int weft_registry_find_by_token(weft_registry *reg, uint32_t token,
                                const weft_reg_entry **out);

/* Attach an x86 guest bridge address and token to an active entry.
 * token == 0 asks the registry to allocate the next monotonic non-zero token.
 * The binding is write-once: repeated calls are idempotent only when the
 * bridge and token (or token==0) match the existing binding; otherwise
 * WEFT_ERR_CONFLICT is returned. Tokens are never reused (including after
 * unregister/prune); an explicit token below the monotonic high-water mark
 * or equal to any existing tombstone token is rejected with CONFLICT. */
int weft_registry_set_bridge(weft_registry *reg, const void *entry,
                             const char *name, void *guest_bridge,
                             uint32_t token);

/* Reserve a fresh monotonic token before an engine bridge is created. The
 * token is owned by the caller until set_bridge() consumes it (or
 * release_token() abandons it). Reserved tokens may be published out of order
 * relative to later reservations, while never reusing old/tombstone tokens;
 * releasing a reservation permanently spends that token so it is not reused. */
int weft_registry_reserve_token(weft_registry *reg, uint32_t *token_out);
void weft_registry_release_token(weft_registry *reg, uint32_t token);
/* Provided for API compatibility: bridge/token binding is immutable once
 * set, so this succeeds (no-op) only on a still-unbound active entry and
 * returns WEFT_ERR_CONFLICT on an already-bound entry. */
int weft_registry_clear_bridge(weft_registry *reg, const void *entry,
                               const char *name);

int weft_registry_entry_is_valid(const weft_reg_entry *entry);

/* Iterate snapshot of entries outside the lock. Every snapshot entry is
 * pinned with an acquired reference for the whole traversal and released
 * after the visitor returns, so a visitor may safely unregister/prune (or even
 * destroy the registry) without invalidating later snapshot entries. Callback
 * returning non-zero stops iteration and its value is returned; otherwise
 * returns WEFT_OK. */
typedef int (*weft_registry_visit_fn)(const weft_reg_entry *entry, void *user);
int weft_registry_foreach(weft_registry *reg, int include_invalid,
                          weft_registry_visit_fn fn, void *user);

#ifdef __cplusplus
}
#endif

#endif /* WEFT_REGISTRY_H */
