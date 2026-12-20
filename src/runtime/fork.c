#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "runtime/fork.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/*
 * Weft runtime fork/zygote state module (task 6.5b, simplified in task 4.2).
 *
 * All mutable state is protected by a single global mutex. The mutex is also
 * acquired in the process-wide pthread_atfork prepare callback and released in
 * parent/child, so state/callback registry mutations cannot be in-flight in
 * another thread when fork snapshots the process. A plain mutex is used so the
 * child's unlock after fork remains valid despite the changed TID; callbacks
 * should not recursively register/unregister atfork entries. Fork-child state
 * reset runs before user child callbacks.
 *
 * Atfork callback registry snapshots are immutable and reference counted.
 * Registry mutations allocate/replace snapshots under g_fork_lock; fork
 * prepare/parent/child only acquire/release references and copy nothing, so
 * they never call malloc/free and cannot fail due to heap state across fork.
 */

typedef struct fork_atfork_entry {
    uint64_t id;
    weft_fork_state *state;
    weft_fork_callback_fn prepare;
    weft_fork_callback_fn parent;
    weft_fork_callback_fn child;
    void *user;
    int active;
} fork_atfork_entry;

typedef struct fork_snapshot {
    struct fork_snapshot *next;
    unsigned int refs;
    size_t count;
    fork_atfork_entry entries[];
} fork_snapshot;

static pthread_once_t g_fork_once = PTHREAD_ONCE_INIT;
static pthread_mutex_t g_fork_lock;
static weft_fork_state *g_states = NULL;
static fork_snapshot *g_snapshot = NULL;
static fork_snapshot *g_retired_snapshots = NULL;
static uint64_t g_next_id = 1;

/* Per-fork caller snapshot: acquired in user prepare, consumed by user
 * parent/child without touching the mutable registry. TLS keeps concurrent
 * forks on different threads independent. If a fork fails before postfork
 * callbacks run (or a dispatcher changes active state between prepare and
 * postfork), a stale parent-side reference is retired by the next prepare;
 * in a child it is consumed by the user child callback or released with the
 * process. No atfork phase frees memory directly. */
static _Thread_local fork_snapshot *g_tls_fork_snapshot = NULL;

static pthread_once_t g_user_atfork_once = PTHREAD_ONCE_INIT;
static pthread_once_t g_late_atfork_once = PTHREAD_ONCE_INIT;
static int g_early_atfork_registered = 0;
static int g_late_atfork_registered = 0;

static int entry_active_load(const fork_atfork_entry *e)
{
    return __atomic_load_n(&e->active, __ATOMIC_ACQUIRE) != 0;
}

static void entry_active_store(fork_atfork_entry *e, int active)
{
    __atomic_store_n(&e->active, active, __ATOMIC_RELEASE);
}

static int atfork_flag_load(const int *flag)
{
    return __atomic_load_n(flag, __ATOMIC_ACQUIRE) != 0;
}

static void atfork_flag_store(int *flag)
{
    __atomic_store_n(flag, 1, __ATOMIC_RELEASE);
}

static int state_valid(const weft_fork_state *state)
{
    return state != NULL && state->magic == WEFT_FORK_STATE_MAGIC &&
           state->registered;
}

static void fork_module_lock(void)
{
    pthread_mutex_lock(&g_fork_lock);
}

static void fork_module_unlock(void)
{
    pthread_mutex_unlock(&g_fork_lock);
}

static void fork_state_child_locked(weft_fork_state *state)
{
    state->current_pid = getpid();
    state->is_child = 1;
    state->worker_count = 0;
    state->generation++;
    state->lock_reset_generation++;
    state->child_reset_count++;
}

static fork_snapshot *snapshot_alloc(size_t count)
{
    fork_snapshot *snap;

    if (count > (SIZE_MAX - sizeof(*snap)) / sizeof(snap->entries[0]))
        return NULL;
    snap = (fork_snapshot *)malloc(sizeof(*snap) +
                                   count * sizeof(snap->entries[0]));
    if (snap == NULL)
        return NULL;
    snap->next = NULL;
    snap->refs = 1;
    snap->count = count;
    return snap;
}

/* Release one snapshot reference. Only non-fork registry mutations may free;
 * atfork phases retire the object for deferred freeing on a later mutation. */
static void snapshot_unref_locked(fork_snapshot *snap, int allow_free)
{
    if (snap == NULL)
        return;
    if (--snap->refs == 0) {
        if (allow_free) {
            free(snap);
        } else {
            snap->next = g_retired_snapshots;
            g_retired_snapshots = snap;
        }
    }
}

static void snapshot_flush_retired_locked(void)
{
    while (g_retired_snapshots != NULL) {
        fork_snapshot *snap = g_retired_snapshots;
        g_retired_snapshots = snap->next;
        free(snap);
    }
}

static void snapshot_publish_locked(fork_snapshot *replacement)
{
    fork_snapshot *old = g_snapshot;

    g_snapshot = replacement;
    snapshot_unref_locked(old, 1);
    snapshot_flush_retired_locked();
}

static fork_snapshot *snapshot_acquire_locked(void)
{
    if (g_snapshot != NULL)
        g_snapshot->refs++;
    return g_snapshot;
}

static void fork_proxy_prepare(void)
{
    /* User prepare callbacks are handled by the separately registered user
     * dispatcher (runs before this in reverse prepare order). Quiesce the
     * fork registry across fork() and record the fork attempt. No allocation
     * or snapshot copy happens here. */
    fork_module_lock();
    for (weft_fork_state *s = g_states; s; s = s->next)
        s->fork_count++;
    /* g_fork_lock remains held until fork_proxy_parent/child runs. */
}

static void fork_proxy_parent(void)
{
    pid_t pid = getpid();

    /* g_fork_lock is held from prepare. */
    for (weft_fork_state *s = g_states; s; s = s->next)
        s->current_pid = pid;
    fork_module_unlock();
}

static void fork_proxy_child(void)
{
    /* The child is single-threaded and inherited prepare's locked mutex;
     * reset it before user child callbacks can enter fork APIs. */
    pthread_mutex_init(&g_fork_lock, NULL);
    for (weft_fork_state *s = g_states; s; s = s->next)
        fork_state_child_locked(s);
}

static int fork_user_dispatch_active(int is_late)
{
    if (is_late)
        return atfork_flag_load(&g_late_atfork_registered);
    /* Early dispatcher becomes inert once the late, post-engine dispatcher
     * exists so user callbacks always run after internal lock resets. */
    return atfork_flag_load(&g_early_atfork_registered) &&
           !atfork_flag_load(&g_late_atfork_registered);
}

static void fork_user_prepare_common(int is_late)
{
    fork_snapshot *snap;
    size_t n;
    size_t i;

    if (!fork_user_dispatch_active(is_late))
        return;
    fork_module_lock();
    /* Recover from a previous failed fork that never ran parent callbacks. */
    if (g_tls_fork_snapshot != NULL) {
        snapshot_unref_locked(g_tls_fork_snapshot, 0);
        g_tls_fork_snapshot = NULL;
    }
    snap = snapshot_acquire_locked();
    fork_module_unlock();
    g_tls_fork_snapshot = snap;
    if (snap == NULL)
        return;
    n = snap->count;
    for (i = n; i > 0; i--) {
        fork_atfork_entry *e = &snap->entries[i - 1];
        if (entry_active_load(e) && e->prepare)
            e->prepare(e->user);
    }
}

static void fork_user_parent_common(int is_late)
{
    fork_snapshot *snap;
    size_t n;
    size_t i;

    if (!fork_user_dispatch_active(is_late))
        return;
    snap = g_tls_fork_snapshot;
    g_tls_fork_snapshot = NULL;
    if (snap == NULL)
        return;
    n = snap->count;
    for (i = 0; i < n; i++) {
        fork_atfork_entry *e = &snap->entries[i];
        if (entry_active_load(e) && e->parent)
            e->parent(e->user);
    }
    fork_module_lock();
    snapshot_unref_locked(snap, 0);
    fork_module_unlock();
}

static void fork_user_child_common(int is_late)
{
    fork_snapshot *snap;
    size_t n;
    size_t i;

    if (!fork_user_dispatch_active(is_late))
        return;
    /* Proxy child already reset g_fork_lock and states before this runs. */
    fork_module_lock();
    snap = g_tls_fork_snapshot;
    g_tls_fork_snapshot = NULL;
    fork_module_unlock();
    if (snap == NULL)
        return;
    n = snap->count;
    for (i = 0; i < n; i++) {
        fork_atfork_entry *e = &snap->entries[i];
        if (entry_active_load(e) && e->child)
            e->child(e->user);
    }
    fork_module_lock();
    snapshot_unref_locked(snap, 0);
    fork_module_unlock();
}

static void fork_user_prepare_early(void) { fork_user_prepare_common(0); }
static void fork_user_parent_early(void) { fork_user_parent_common(0); }
static void fork_user_child_early(void) { fork_user_child_common(0); }
static void fork_user_prepare_late(void) { fork_user_prepare_common(1); }
static void fork_user_parent_late(void) { fork_user_parent_common(1); }
static void fork_user_child_late(void) { fork_user_child_common(1); }

static void fork_user_atfork_init(void)
{
    atfork_flag_store(&g_early_atfork_registered);
    (void)pthread_atfork(fork_user_prepare_early, fork_user_parent_early,
                         fork_user_child_early);
}

static void fork_user_atfork_late_init(void)
{
    atfork_flag_store(&g_late_atfork_registered);
    (void)pthread_atfork(fork_user_prepare_late, fork_user_parent_late,
                         fork_user_child_late);
}

void weft_fork_register_late_atfork(void)
{
    (void)pthread_once(&g_late_atfork_once, fork_user_atfork_late_init);
}

static void fork_proxy_init(void)
{
    pthread_mutex_init(&g_fork_lock, NULL);
    (void)pthread_atfork(fork_proxy_prepare, fork_proxy_parent,
                         fork_proxy_child);
}

static void ensure_proxy(void)
{
    (void)pthread_once(&g_fork_once, fork_proxy_init);
}

static void remove_state_from_list_locked(weft_fork_state *state)
{
    weft_fork_state **pp = &g_states;
    while (*pp) {
        if (*pp == state) {
            *pp = state->next;
            state->next = NULL;
            return;
        }
        pp = &(*pp)->next;
    }
}

static int remove_entries_for_state_locked(weft_fork_state *state)
{
    fork_snapshot *snap = g_snapshot;
    size_t old_count = snap != NULL ? snap->count : 0;
    size_t kept = 0;
    size_t out = 0;

    if (snap == NULL)
        return WEFT_OK;
    for (size_t i = 0; i < old_count; i++) {
        fork_atfork_entry *e = &snap->entries[i];
        if (!entry_active_load(e) || e->state == state)
            continue;
        kept++;
    }
    if (kept == old_count)
        return WEFT_OK;

    /* If no in-flight fork holds a reference, compact the exclusive snapshot
     * in place without allocation or mutating shared state. */
    if (snap->refs == 1) {
        for (size_t i = 0; i < old_count; i++) {
            fork_atfork_entry *e = &snap->entries[i];
            if (!entry_active_load(e) || e->state == state)
                continue;
            if (out != i)
                snap->entries[out] = snap->entries[i];
            out++;
        }
        snap->count = out;
        if (out == 0)
            snapshot_publish_locked(NULL);
        return WEFT_OK;
    }

    {
        fork_snapshot *replacement = NULL;
        if (kept > 0) {
            replacement = snapshot_alloc(kept);
            if (replacement == NULL) {
                /* Shared snapshot cannot be modified at all. Defer removal by
                 * atomically marking matching entries inactive; readers skip
                 * them and the next successful registry mutation compacts
                 * inactive residue away. */
                for (size_t i = 0; i < old_count; i++) {
                    fork_atfork_entry *e = &snap->entries[i];
                    if (e->state == state)
                        entry_active_store(e, 0);
                }
                return WEFT_ERR_NOMEM;
            }
        }
        for (size_t i = 0; i < old_count; i++) {
            fork_atfork_entry *e = &snap->entries[i];
            if (!entry_active_load(e) || e->state == state)
                continue;
            replacement->entries[out++] = *e;
        }
        snapshot_publish_locked(replacement);
    }
    return WEFT_OK;
}

int weft_fork_state_init(weft_fork_state *state)
{
    pid_t pid;
    if (!state)
        return WEFT_ERR_INVALID;
    ensure_proxy();
    fork_module_lock();
    if (state->magic == WEFT_FORK_STATE_MAGIC && state->registered) {
        /* Re-init in place without duplicating the registry entry. */
        remove_entries_for_state_locked(state);
        remove_state_from_list_locked(state);
    }
    memset(state, 0, sizeof(*state));
    pid = getpid();
    state->magic = WEFT_FORK_STATE_MAGIC;
    state->creator_pid = pid;
    state->current_pid = pid;
    state->generation = 1;
    state->lock_reset_generation = 0;
    state->worker_count = 0;
    state->fork_count = 0;
    state->child_reset_count = 0;
    state->is_child = 0;
    state->registered = 1;
    state->next = g_states;
    g_states = state;
    fork_module_unlock();
    return WEFT_OK;
}

void weft_fork_state_destroy(weft_fork_state *state)
{
    if (!state)
        return;
    ensure_proxy();
    fork_module_lock();
    if (state->magic == WEFT_FORK_STATE_MAGIC) {
        remove_entries_for_state_locked(state);
        remove_state_from_list_locked(state);
        state->magic = 0;
        state->registered = 0;
        state->next = NULL;
    }
    fork_module_unlock();
}

int weft_fork_state_reset(weft_fork_state *state)
{
    pid_t pid;
    if (!state)
        return WEFT_ERR_INVALID;
    ensure_proxy();
    fork_module_lock();
    if (!state_valid(state)) {
        fork_module_unlock();
        return WEFT_ERR_INVALID;
    }
    pid = getpid();
    state->creator_pid = pid;
    state->current_pid = pid;
    state->is_child = 0;
    state->worker_count = 0;
    state->generation++;
    state->lock_reset_generation++;
    fork_module_unlock();
    return WEFT_OK;
}

int weft_fork_state_is_creator(const weft_fork_state *state)
{
    int creator;
    if (!state)
        return 0;
    ensure_proxy();
    fork_module_lock();
    creator = state_valid(state) && !state->is_child &&
              getpid() == state->creator_pid;
    fork_module_unlock();
    return creator;
}

int weft_fork_state_is_child(const weft_fork_state *state)
{
    int child;
    if (!state)
        return 0;
    ensure_proxy();
    fork_module_lock();
    child = state_valid(state) &&
            (state->is_child || getpid() != state->creator_pid);
    fork_module_unlock();
    return child;
}

int weft_fork_state_is_zygote_safe(const weft_fork_state *state)
{
    int safe;
    if (!state)
        return 0;
    ensure_proxy();
    fork_module_lock();
    safe = state_valid(state) && !state->is_child &&
           getpid() == state->creator_pid && state->worker_count == 0;
    fork_module_unlock();
    return safe;
}

int weft_fork_state_prepare(weft_fork_state *state)
{
    if (!state)
        return WEFT_ERR_INVALID;
    ensure_proxy();
    fork_module_lock();
    if (!state_valid(state)) {
        fork_module_unlock();
        return WEFT_ERR_INVALID;
    }
    state->fork_count++;
    fork_module_unlock();
    return WEFT_OK;
}

int weft_fork_state_parent(weft_fork_state *state)
{
    if (!state)
        return WEFT_ERR_INVALID;
    ensure_proxy();
    fork_module_lock();
    if (!state_valid(state)) {
        fork_module_unlock();
        return WEFT_ERR_INVALID;
    }
    state->current_pid = getpid();
    fork_module_unlock();
    return WEFT_OK;
}

int weft_fork_state_child(weft_fork_state *state)
{
    if (!state)
        return WEFT_ERR_INVALID;
    ensure_proxy();
    fork_module_lock();
    if (!state_valid(state)) {
        fork_module_unlock();
        return WEFT_ERR_INVALID;
    }
    fork_state_child_locked(state);
    fork_module_unlock();
    return WEFT_OK;
}

int weft_fork_state_set_worker_count(weft_fork_state *state,
                                     unsigned int count)
{
    if (!state)
        return WEFT_ERR_INVALID;
    ensure_proxy();
    fork_module_lock();
    if (!state_valid(state)) {
        fork_module_unlock();
        return WEFT_ERR_INVALID;
    }
    state->worker_count = count;
    fork_module_unlock();
    return WEFT_OK;
}

int weft_fork_state_get_worker_count(const weft_fork_state *state,
                                     unsigned int *out_count)
{
    if (!state || !out_count)
        return WEFT_ERR_INVALID;
    ensure_proxy();
    fork_module_lock();
    if (!state_valid(state)) {
        fork_module_unlock();
        return WEFT_ERR_INVALID;
    }
    *out_count = state->worker_count;
    fork_module_unlock();
    return WEFT_OK;
}

int weft_fork_state_note_worker_enter(weft_fork_state *state)
{
    if (!state)
        return WEFT_ERR_INVALID;
    ensure_proxy();
    fork_module_lock();
    if (!state_valid(state) || state->worker_count == UINT32_MAX) {
        fork_module_unlock();
        return WEFT_ERR_INVALID;
    }
    state->worker_count++;
    fork_module_unlock();
    return WEFT_OK;
}

int weft_fork_state_note_worker_leave(weft_fork_state *state)
{
    if (!state)
        return WEFT_ERR_INVALID;
    ensure_proxy();
    fork_module_lock();
    if (!state_valid(state) || state->worker_count == 0) {
        fork_module_unlock();
        return WEFT_ERR_INVALID;
    }
    state->worker_count--;
    fork_module_unlock();
    return WEFT_OK;
}

uint64_t weft_fork_state_generation(const weft_fork_state *state)
{
    uint64_t gen = 0;
    if (!state)
        return 0;
    ensure_proxy();
    fork_module_lock();
    if (state_valid(state))
        gen = state->generation;
    fork_module_unlock();
    return gen;
}

uint64_t weft_fork_state_lock_reset_generation(
    const weft_fork_state *state)
{
    uint64_t gen = 0;
    if (!state)
        return 0;
    ensure_proxy();
    fork_module_lock();
    if (state_valid(state))
        gen = state->lock_reset_generation;
    fork_module_unlock();
    return gen;
}

unsigned int weft_fork_state_fork_count(const weft_fork_state *state)
{
    unsigned int n = 0;
    if (!state)
        return 0;
    ensure_proxy();
    fork_module_lock();
    if (state_valid(state))
        n = state->fork_count;
    fork_module_unlock();
    return n;
}

int weft_fork_atfork_register(weft_fork_state *state,
                              weft_fork_callback_fn prepare,
                              weft_fork_callback_fn parent,
                              weft_fork_callback_fn child, void *user,
                              uint64_t *out_id)
{
    fork_snapshot *next;
    fork_atfork_entry *e;
    size_t old_count;
    size_t active_count = 0;
    size_t out = 0;
    if (!state || (!prepare && !parent && !child))
        return WEFT_ERR_INVALID;
    ensure_proxy();
    (void)pthread_once(&g_user_atfork_once, fork_user_atfork_init);
    fork_module_lock();
    if (!state_valid(state)) {
        fork_module_unlock();
        return WEFT_ERR_INVALID;
    }
    old_count = g_snapshot != NULL ? g_snapshot->count : 0;
    for (size_t i = 0; i < old_count; i++) {
        if (entry_active_load(&g_snapshot->entries[i]))
            active_count++;
    }
    next = snapshot_alloc(active_count + 1);
    if (next == NULL) {
        fork_module_unlock();
        return WEFT_ERR_NOMEM;
    }
    for (size_t i = 0; i < old_count; i++) {
        fork_atfork_entry *old = &g_snapshot->entries[i];
        if (!entry_active_load(old))
            continue;
        next->entries[out++] = *old;
    }
    e = &next->entries[active_count];
    memset(e, 0, sizeof(*e));
    e->id = g_next_id++;
    if (g_next_id == 0)
        g_next_id = 1;
    e->state = state;
    e->prepare = prepare;
    e->parent = parent;
    e->child = child;
    e->user = user;
    entry_active_store(e, 1);
    if (out_id)
        *out_id = e->id;
    snapshot_publish_locked(next);
    fork_module_unlock();
    return WEFT_OK;
}

int weft_fork_atfork_unregister(weft_fork_state *state, uint64_t id)
{
    size_t old_count;
    size_t found = (size_t)-1;
    size_t active_count = 0;
    fork_snapshot *next;
    size_t out = 0;

    if (!state || id == 0)
        return WEFT_ERR_INVALID;
    ensure_proxy();
    fork_module_lock();
    if (!state_valid(state)) {
        fork_module_unlock();
        return WEFT_ERR_INVALID;
    }
    old_count = g_snapshot != NULL ? g_snapshot->count : 0;
    for (size_t i = 0; i < old_count; i++) {
        fork_atfork_entry *e = &g_snapshot->entries[i];
        if (!entry_active_load(e))
            continue;
        active_count++;
        if (e->id == id && e->state == state)
            found = i;
    }
    if (found == (size_t)-1) {
        fork_module_unlock();
        return WEFT_ERR_NOT_FOUND;
    }
    next = active_count > 1 ? snapshot_alloc(active_count - 1) : NULL;
    if (active_count > 1 && next == NULL) {
        /* OOM: leave the registered entry intact and report failure rather
         * than mutating a published snapshot. */
        fork_module_unlock();
        return WEFT_ERR_NOMEM;
    }
    for (size_t i = 0; i < old_count; i++) {
        fork_atfork_entry *e = &g_snapshot->entries[i];
        if (!entry_active_load(e) || i == found)
            continue;
        next->entries[out++] = *e;
    }
    snapshot_publish_locked(next);
    fork_module_unlock();
    return WEFT_OK;
}

size_t weft_fork_atfork_registered_count(const weft_fork_state *state)
{
    size_t n = 0;
    if (!state)
        return 0;
    ensure_proxy();
    fork_module_lock();
    if (state_valid(state)) {
        size_t count = g_snapshot != NULL ? g_snapshot->count : 0;
        for (size_t i = 0; i < count; i++)
            if (entry_active_load(&g_snapshot->entries[i]) &&
                g_snapshot->entries[i].state == state)
                n++;
    }
    fork_module_unlock();
    return n;
}

void weft_fork_after_fork_child(void)
{
    pthread_mutex_init(&g_fork_lock, NULL);
}
