#ifndef WEFT_RUNTIME_FORK_H
#define WEFT_RUNTIME_FORK_H

/*
 * Weft runtime fork/zygote state helpers (task 6.5b, simplified in 4.2).
 *
 * Pure/manageable fork state for Weft contexts plus a small pthread_atfork
 * proxy implementing POSIX registration ordering (prepare callbacks run in
 * reverse registration order; parent/child callbacks run in registration
 * order). Callback registries are stored as immutable, reference-counted
 * snapshots updated only by register/unregister; prepare/parent/child do not
 * allocate or free heap memory. On a host fork child, registered states are
 * marked non-creator, worker counters and lock-reset flags are reset, and
 * engine generation is advanced before user child callbacks execute.
 *
 * No public weft_* symbols are defined by this module. Task 6.6 can create a
 * per-context state with weft_fork_state_init(), register cleanup/lock reset
 * callbacks with weft_fork_atfork_register(), and use the query helpers for
 * zygote/fork safety checks.
 */

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include "weft_types.h"

#ifdef __cplusplus
extern "C" {
#endif

#define WEFT_FORK_STATE_MAGIC 0x5746544bu /* 'WFTK' */

typedef struct weft_fork_state weft_fork_state;
typedef void (*weft_fork_callback_fn)(void *user);

struct weft_fork_state {
    uint32_t magic;
    pid_t creator_pid;
    pid_t current_pid;
    uint64_t generation;
    uint64_t lock_reset_generation;
    unsigned int worker_count;
    unsigned int fork_count;
    unsigned int child_reset_count;
    int is_child;
    int registered;
    struct weft_fork_state *next;
};

/* Initialize/destroy a state. Init registers a single process-wide atfork
 * proxy (pthread_atfork) and tracks the state for automatic child resets.
 * Destroy unregisters all atfork entries owned by state and is idempotent. */
int weft_fork_state_init(weft_fork_state *state);
void weft_fork_state_destroy(weft_fork_state *state);

/* Reset process identity to the current pid as creator, clearing worker/child
 * flags and advancing generation/lock_reset_generation; registered callbacks
 * are preserved. */
int weft_fork_state_reset(weft_fork_state *state);

/* Queries. is_creator checks both the child mark and getpid(); is_child is true
 * when marked in a fork child or getpid() differs from creator_pid.
 * is_zygote_safe requires a creator process with no active guest workers. */
int weft_fork_state_is_creator(const weft_fork_state *state);
int weft_fork_state_is_child(const weft_fork_state *state);
int weft_fork_state_is_zygote_safe(const weft_fork_state *state);

/* Explicit phase helpers (also invoked by the internal atfork proxy).
 * prepare: increments fork_count (records fork attempt).
 * parent: refreshes current_pid, keeps creator/worker state.
 * child: marks non-creator, resets worker_count, bumps generation and
 *        lock_reset_generation, increments child_reset_count. */
int weft_fork_state_prepare(weft_fork_state *state);
int weft_fork_state_parent(weft_fork_state *state);
int weft_fork_state_child(weft_fork_state *state);

int weft_fork_state_set_worker_count(weft_fork_state *state,
                                     unsigned int count);
int weft_fork_state_get_worker_count(const weft_fork_state *state,
                                     unsigned int *out_count);
int weft_fork_state_note_worker_enter(weft_fork_state *state);
int weft_fork_state_note_worker_leave(weft_fork_state *state);
uint64_t weft_fork_state_generation(const weft_fork_state *state);
uint64_t weft_fork_state_lock_reset_generation(
    const weft_fork_state *state);
unsigned int weft_fork_state_fork_count(const weft_fork_state *state);

/* Register/unregister guest-style atfork callbacks owned by state. Any of the
 * prepare/parent/child callbacks may be NULL, but at least one must be set.
 * Returns a unique non-zero id in *out_id (id 0 is invalid). */
int weft_fork_atfork_register(weft_fork_state *state,
                              weft_fork_callback_fn prepare,
                              weft_fork_callback_fn parent,
                              weft_fork_callback_fn child, void *user,
                              uint64_t *out_id);
int weft_fork_atfork_unregister(weft_fork_state *state, uint64_t id);
size_t weft_fork_atfork_registered_count(const weft_fork_state *state);

#ifdef __cplusplus
}
#endif

#endif /* WEFT_RUNTIME_FORK_H */
