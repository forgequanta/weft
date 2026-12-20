#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "runtime/weft_runtime.h"

#include "loader/dl_api.h"

/*
 * Runtime error module.
 *
 * Reuses the bounded thread-local error storage from src/loader/dl_api
 * (one global/default slot and one singleton-context slot) so
 * weft_dlerror(w), weft_dlerror(NULL) and the loader API observe the same
 * POSIX-style error semantics (per-thread, consume-on-read, bounded/truncated
 * messages). Non-NULL context pointers select the context slot without being
 * dereferenced or recorded globally.
 */

int weft_error_set_v(const weft_ctx *ctx, const char *fmt, va_list ap)
{
    return weft_dlapi_error_set_v(ctx, fmt, ap);
}

int weft_error_set(const weft_ctx *ctx, const char *fmt, ...)
{
    va_list ap;
    int status;

    if (!fmt)
        return WEFT_ERR_INVALID;
    va_start(ap, fmt);
    status = weft_dlapi_error_set_v(ctx, fmt, ap);
    va_end(ap);
    return status;
}

/* Fixed-string error entry: bounded copy into the thread-local slot only, with
 * no formatting/locks/allocation, usable by async-signal-safe diagnostics.
 * Formatted weft_error_set()/weft_error_set_v() remain for ordinary APIs. */
int weft_error_set_text(const weft_ctx *ctx, const char *text)
{
    return weft_dlapi_error_set_text(ctx, text);
}

void weft_error_clear(const weft_ctx *ctx)
{
    weft_dlapi_error_clear(ctx);
}

const char *weft_error_get(const weft_ctx *ctx)
{
    return weft_dlapi_error_get(ctx);
}

const char *weft_error_peek(const weft_ctx *ctx)
{
    return weft_dlapi_error_peek(ctx);
}

const char *weft_dlerror(weft_ctx *w)
{
    /* Safe for stale handles too: dl_api selects the bounded context slot by
     * NULL/non-NULL without dereferencing the context pointer. */
    return weft_dlapi_error_get((const weft_ctx *)w);
}
