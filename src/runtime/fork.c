#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "runtime/fork.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/*
 * Weft runtime fork/zygote state module (task 6.5b).
 *
 * All mutable state is protected by a single global mutex. The mutex is also
 * acquired in the process-wide pthread_atfork prepare callback and released in
 * parent/child, so state/callback registry mutations cannot be in-flight in
 * another thread when fork snapshots the process. A plain mutex is used so the
 * child's unlock after fork remains valid despite the changed TID; callbacks
 * should not recursively register/unregister atfork entries. Fork-child state
 * reset runs before user child callbacks.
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

static pthread_once_t g_fork_once = PTHREAD_ONCE_INIT;
static pthread_mutex_t g_fork_lock;
static weft_fork_state *g_states = NULL;
static fork_atfork_entry *g_entries = NULL;
static size_t g_entry_count = 0;
static size_t g_entry_cap = 0;
static uint64_t g_next_id = 1;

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

static void fork_proxy_prepare(void)
{
    fork_module_lock();
    for (weft_fork_state *s = g_states; s; s = s->next)
        s->fork_count++;
    for (size_t i = g_entry_count; i > 0; i--) {
        fork_atfork_entry *e = &g_entries[i - 1];
        if (e->active && e->prepare)
            e->prepare(e->user);
    }
}

static void fork_proxy_parent(void)
{
    pid_t pid = getpid();
    for (weft_fork_state *s = g_states; s; s = s->next)
        s->current_pid = pid;
    for (size_t i = 0; i < g_entry_count; i++) {
        fork_atfork_entry *e = &g_entries[i];
        if (e->active && e->parent)
            e->parent(e->user);
    }
    fork_module_unlock();
}

static void fork_proxy_child(void)
{
    for (weft_fork_state *s = g_states; s; s = s->next)
        fork_state_child_locked(s);
    for (size_t i = 0; i < g_entry_count; i++) {
        fork_atfork_entry *e = &g_entries[i];
        if (e->active && e->child)
            e->child(e->user);
    }
    fork_module_unlock();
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

static void remove_entries_for_state_locked(weft_fork_state *state)
{
    size_t out = 0;
    for (size_t i = 0; i < g_entry_count; i++) {
        if (g_entries[i].state == state)
            continue;
        if (out != i)
            g_entries[out] = g_entries[i];
        out++;
    }
    g_entry_count = out;
    if (g_entry_count == 0) {
        free(g_entries);
        g_entries = NULL;
        g_entry_cap = 0;
    }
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
    fork_atfork_entry *e;
    if (!state || (!prepare && !parent && !child))
        return WEFT_ERR_INVALID;
    ensure_proxy();
    fork_module_lock();
    if (!state_valid(state)) {
        fork_module_unlock();
        return WEFT_ERR_INVALID;
    }
    if (g_entry_count == g_entry_cap) {
        size_t new_cap = g_entry_cap ? g_entry_cap * 2 : 8;
        fork_atfork_entry *n =
            (fork_atfork_entry *)realloc(g_entries, new_cap * sizeof(*n));
        if (!n) {
            fork_module_unlock();
            return WEFT_ERR_NOMEM;
        }
        g_entries = n;
        g_entry_cap = new_cap;
    }
    e = &g_entries[g_entry_count++];
    memset(e, 0, sizeof(*e));
    e->id = g_next_id++;
    if (g_next_id == 0)
        g_next_id = 1;
    e->state = state;
    e->prepare = prepare;
    e->parent = parent;
    e->child = child;
    e->user = user;
    e->active = 1;
    if (out_id)
        *out_id = e->id;
    fork_module_unlock();
    return WEFT_OK;
}

int weft_fork_atfork_unregister(weft_fork_state *state, uint64_t id)
{
    if (!state || id == 0)
        return WEFT_ERR_INVALID;
    ensure_proxy();
    fork_module_lock();
    if (!state_valid(state)) {
        fork_module_unlock();
        return WEFT_ERR_INVALID;
    }
    for (size_t i = 0; i < g_entry_count; i++) {
        if (g_entries[i].id == id && g_entries[i].state == state &&
            g_entries[i].active) {
            if (i + 1 < g_entry_count)
                memmove(&g_entries[i], &g_entries[i + 1],
                        (g_entry_count - i - 1) * sizeof(g_entries[0]));
            g_entry_count--;
            if (g_entry_count == 0) {
                free(g_entries);
                g_entries = NULL;
                g_entry_cap = 0;
            }
            fork_module_unlock();
            return WEFT_OK;
        }
    }
    fork_module_unlock();
    return WEFT_ERR_NOT_FOUND;
}

size_t weft_fork_atfork_registered_count(const weft_fork_state *state)
{
    size_t n = 0;
    if (!state)
        return 0;
    ensure_proxy();
    fork_module_lock();
    if (state_valid(state)) {
        for (size_t i = 0; i < g_entry_count; i++)
            if (g_entries[i].active && g_entries[i].state == state)
                n++;
    }
    fork_module_unlock();
    return n;
}

void weft_fork_after_fork_child(void)
{
    pthread_mutex_init(&g_fork_lock, NULL);
}
