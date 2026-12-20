#ifndef WEFT_ENGINE_BRIDGE_H
#define WEFT_ENGINE_BRIDGE_H

/*
 * Centralized libweft-engine.so loader and function table (task 2.2 / D2).
 *
 * The bridge resolves all 13 engine entry points as one unit. The engine is
 * loaded deterministically from $ORIGIN/libweft-engine.so (the directory of
 * this library, via the anchor below); there is no weak-symbol fallback and no
 * generic dlopen() search path, so host LD_LIBRARY_PATH cannot redirect it.
 * The table is published as resolved only after every symbol has been found;
 * failed resolutions are never permanently cached and can be retried by a
 * later call. Once resolved, the cached table is reused by
 * context/loader/callback/signal without performing any additional dlopen().
 */

#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <ucontext.h>

#include "weft_engine.h"
#include "weft_engine_protocol.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct weft_engine_fns {
    int (*init)(const weft_engine_config *cfg, weft_engine **out);
    void (*cleanup)(weft_engine *e);
    void *(*dlopen)(weft_engine *e, const char *path, int mode);
    void *(*dlsym)(weft_engine *e, void *handle, const char *name);
    int (*dlclose)(weft_engine *e, void *handle);
    int (*dlinfo)(weft_engine *e, void *handle, int req, void *arg);
    const char *(*dlerror)(weft_engine *e);
    int (*call)(weft_engine *e, void *entry, weft_guest_regs *regs);
    void *(*make_bridge)(weft_engine *e, const void *host_entry,
                         const char *signature, uint32_t token);
    int (*set_resolver)(weft_engine *e, void *fn, void *user);
    int (*handle_signal)(weft_engine *e, int sig, siginfo_t *info,
                         ucontext_t *uc);
    int (*set_dispatcher)(weft_engine *e,
                          weft_engine_callback_dispatch_fn fn, void *user);
    int (*invalidate_bridge)(weft_engine *e, const void *host_entry,
                             const char *signature);
} weft_engine_fns;

/* Resolve/cache the full 13-symbol engine table. On failure returns a
 * negative weft_status, leaves *out zeroed, writes a readable message to
 * errbuf (when errbuf != NULL) and does not publish any partial table. */
int weft_engine_bridge_resolve(weft_engine_fns *out, char *errbuf,
                               size_t errlen);

/* Fast lock-free lookup for already-resolved callers (safe in signal paths).
 * Returns 1 and copies the table if resolved, otherwise returns 0 without
 * attempting dlopen. */
int weft_engine_bridge_try_get(weft_engine_fns *out);

/* Typed private-protocol operations layered over the resolved engine table.
 * These validate/initialize the versioned request structs from
 * weft_engine_protocol.h and must be used instead of direct dlinfo requests
 * with ad-hoc integer codes.
 *
 * find_owner_ex returns the owning handle in *owner_out and the
 * WEFT_ENGINE_FIND_OWNER_RESULT_* bits in *flags_out (zero when no special
 * retention indication is reported); on failure both outputs are cleared.
 * find_owner is the convenience wrapper that ignores result flags. */
int weft_engine_bridge_find_owner_ex(const weft_engine_fns *fns,
                                     weft_engine *e, const void *entry,
                                     void **owner_out, uint32_t *flags_out);
int weft_engine_bridge_find_owner(const weft_engine_fns *fns,
                                  weft_engine *e, const void *entry,
                                  void **owner_out);

/* Last resolution error text for the current thread (never NULL). */
const char *weft_engine_bridge_last_error(void);

/* Reset bridge synchronization state in a fork child. The resolved function
 * table remains valid because the engine mapping is inherited. */
void weft_engine_bridge_after_fork(void);

#ifdef __cplusplus
}
#endif

#endif /* WEFT_ENGINE_BRIDGE_H */
