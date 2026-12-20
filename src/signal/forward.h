#ifndef WEFT_SIGNAL_FORWARD_H
#define WEFT_SIGNAL_FORWARD_H

/*
 * Internal signal-forwarding helpers (task 6.3b). Not a public header.
 *
 * forward.c implements the public weft_handle_signal() entry point and keeps
 * the engine symbol resolution separate from the runtime context module.
 * Other Weft modules (task 6.6 integration) may reuse the validation helper
 * without exporting any additional public symbol.
 */

#include <signal.h>
#include <ucontext.h>

#include "weft_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Validate arguments for a signal-forwarding call without touching engine
 * state. Returns WEFT_OK when ctx is live and sig/info/uc look usable, or a
 * negative weft_status after recording a per-context error through the
 * lock-free/fixed-string TLS error path. */
int weft_signal_forward_validate(const weft_ctx *w, int sig,
                                 const siginfo_t *info, const ucontext_t *uc);

/* Resolve/cache the engine weft_engine_handle_signal hook state (weak symbol
 * or $ORIGIN/libweft-engine.so). Called by weft_load() for pre-resolution;
 * repeated calls after a failure do not retry dlopen, while a later resolved
 * engine bridge (new load/retry) refreshes the cache. Returns 1 when available.
 * This function is NOT async-signal-safe; weft_handle_signal() only reads the
 * cached state and never calls it. */
int weft_signal_forward_resolve(void);

#ifdef __cplusplus
}
#endif

#endif /* WEFT_SIGNAL_FORWARD_H */
