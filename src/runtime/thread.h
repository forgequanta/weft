#ifndef WEFT_RUNTIME_THREAD_H
#define WEFT_RUNTIME_THREAD_H

/*
 * Weft runtime thread/stack policy helpers (task 6.2b, internal).
 *
 * This module contains pure, thread-safe policy logic shared with the box64
 * embedded engine's guest_stack_size handling and the thread-local nested
 * call guard. It defines no public weft_* symbols; task 6.6 can wire these
 * helpers into the public runtime API.
 */

#include <stddef.h>
#include <stdint.h>

#include "weft_types.h"

#ifdef __cplusplus
extern "C" {
#endif

#define WEFT_THREAD_STACK_DEFAULT_SIZE (32u * 1024u * 1024u)
#define WEFT_THREAD_STACK_MIN_SIZE     (64u * 1024u)
#define WEFT_THREAD_STACK_MAX_SIZE     ((size_t)1024u * 1024u * 1024u)
#define WEFT_THREAD_MAX_NESTING_DEPTH  64u

typedef struct weft_thread_policy {
    size_t guest_stack_size;   /* effective usable stack bytes */
    size_t page_size;
    size_t guard_size;         /* one guard page below the usable stack */
    size_t map_size;           /* guard_size + guest_stack_size */
    size_t max_nesting_depth;
    int initialized;
} weft_thread_policy;

/* Validate requested guest_stack_size (0 = default). Returns WEFT_OK or
 * WEFT_ERR_INVALID with a readable message in errbuf. */
int weft_thread_validate_stack_size(size_t requested, char *errbuf,
                                    size_t errlen);

/* Resolve requested stack size (0=default 32MiB) and align up to page_size.
 * Returns WEFT_OK / WEFT_ERR_INVALID / WEFT_ERR_NOMEM (overflow). */
int weft_thread_effective_stack_size(size_t requested, size_t page_size,
                                     size_t *out_effective);

/* Guard policy layout: one guard page below usable stack. total = effective
 * + guard; returns WEFT_ERR_INVALID on bad args/overflow. */
int weft_thread_stack_map_layout(size_t effective_stack, size_t page_size,
                                 size_t *out_guard, size_t *out_total);

/* Initialize/reset a policy object. page_size must be nonzero power-of-two;
 * max_nesting_depth must be 1..WEFT_THREAD_MAX_NESTING_DEPTH. */
int weft_thread_policy_init(weft_thread_policy *policy,
                            size_t requested_stack_size, size_t page_size,
                            size_t max_nesting_depth, char *errbuf,
                            size_t errlen);
int weft_thread_policy_stack_layout(const weft_thread_policy *policy,
                                    size_t *out_guard, size_t *out_total);
int weft_thread_policy_stack_address_usable(const weft_thread_policy *policy,
                                            uintptr_t map_base,
                                            uintptr_t addr);
void weft_thread_policy_reset(weft_thread_policy *policy);

/* Thread-local nested guest-call depth guard. Each thread starts at depth 0
 * with limit WEFT_THREAD_MAX_NESTING_DEPTH and independent error storage. */
void weft_thread_nesting_reset(void);
int weft_thread_nesting_set_limit(size_t limit);
size_t weft_thread_nesting_limit(void);
int weft_thread_nesting_enter(void);
int weft_thread_nesting_leave(void);
size_t weft_thread_nesting_depth(void);
const char *weft_thread_nesting_error(void);
void weft_thread_nesting_clear_error(void);

#ifdef __cplusplus
}
#endif

#endif /* WEFT_RUNTIME_THREAD_H */
