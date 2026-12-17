#ifndef WEFT_DL_LIFECYCLE_H
#define WEFT_DL_LIFECYCLE_H

/*
 * Weft loader lifecycle helper (task 5.3, internal).
 *
 * A small thread-safe reference table keyed by opaque dlopen handle. It
 * tracks per-handle reference counts, RTLD_NODELETE retention, optional
 * unload callbacks and the supported dlinfo request whitelist. It does not
 * define public weft_* symbols; task 5.7 (loader_api.c) can replace its
 * ad-hoc handle counters with this object, while box64's my_dlopen/dlclose
 * remains the underlying loader implementation.
 */

#include <stddef.h>

#include "weft_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct weft_dl_lifecycle weft_dl_lifecycle;
typedef void (*weft_dl_lifecycle_unload_fn)(void *user, void *handle);

/* RTLD flag helpers (glibc-compatible bit values: NOLOAD=0x4, NODELETE=0x1000). */
int weft_dl_lifecycle_flag_noload(int flags);
int weft_dl_lifecycle_flag_nodelete(int flags);

/* Supported dlinfo request whitelist: only RTLD_DI_LINKMAP (2) is allowed. */
int weft_dl_lifecycle_dlinfo_allowed(int request);

/* Create/destroy a lifecycle table. destroy() frees internal entries without
 * invoking unload callbacks; callers that need cleanup should close handles
 * before destroy. */
int weft_dl_lifecycle_create(weft_dl_lifecycle **out);
void weft_dl_lifecycle_destroy(weft_dl_lifecycle *lc);

/* Install/clear an optional callback invoked once when a handle's reference
 * count reaches zero and the handle is not retained by RTLD_NODELETE. The
 * callback runs outside the table lock. */
int weft_dl_lifecycle_set_unload_callback(weft_dl_lifecycle *lc,
                                          weft_dl_lifecycle_unload_fn fn,
                                          void *user);

/* Retain handle (one reference). If the handle is untracked, a new entry is
 * created and *out_created (optional) is set to 1; if it is already tracked
 * (including a retained RTLD_NODELETE entry with count 0), its count is
 * incremented and *out_created is 0. RTLD_NODELETE marks the entry permanent. */
int weft_dl_lifecycle_retain(weft_dl_lifecycle *lc, void *handle, int flags,
                             int *out_created);

/* Release one reference. Unknown handle or a release when count is already 0
 * returns WEFT_ERR_NOT_FOUND. When count reaches zero:
 *  - normal entry: entry is removed, *out_should_unload=1 (if non-NULL) and
 *    the unload callback (if configured) is invoked after unlocking;
 *  - RTLD_NODELETE entry: entry stays tracked with count 0 and
 *    *out_should_unload=0; no unload callback is invoked. */
int weft_dl_lifecycle_release(weft_dl_lifecycle *lc, void *handle,
                              int *out_should_unload);

/* Mark an existing active entry RTLD_NODELETE permanently. */
int weft_dl_lifecycle_mark_nodelete(weft_dl_lifecycle *lc, void *handle);

/* Query state. refcount returns -1 for an unknown handle. */
int weft_dl_lifecycle_is_nodelete(weft_dl_lifecycle *lc, const void *handle);
int weft_dl_lifecycle_refcount(weft_dl_lifecycle *lc, const void *handle);
size_t weft_dl_lifecycle_entry_count(weft_dl_lifecycle *lc);
size_t weft_dl_lifecycle_live_count(weft_dl_lifecycle *lc);
int weft_dl_lifecycle_has_leaks(weft_dl_lifecycle *lc);

/* Validate a dlinfo call: handle must be active (refcount > 0), arg non-NULL,
 * and request must be whitelisted (RTLD_DI_LINKMAP). Returns WEFT_OK,
 * WEFT_ERR_INVALID, WEFT_ERR_NOT_FOUND or WEFT_ERR_UNSUPPORTED. */
int weft_dl_lifecycle_validate_dlinfo(weft_dl_lifecycle *lc, void *handle,
                                      int request, void *arg);

#ifdef __cplusplus
}
#endif

#endif /* WEFT_DL_LIFECYCLE_H */
