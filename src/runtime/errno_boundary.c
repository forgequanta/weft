/*
 * Host <-> guest errno boundary isolation.
 *
 * The host libc and wrapped guest libc share the host thread TLS errno slot.
 * We keep a per-thread guest errno value plus explicit host-boundary and
 * guest->host callback frame stacks.  Nested host->guest->host->guest calls
 * therefore preserve each level's errno independently: an inner guest
 * execution or callback can neither clobber an outer guest errno nor lose the
 * host errno updated by a host callback.
 */
#include <errno.h>
#include "runtime/weft_runtime.h"

#define WEFT_ERRNO_STACK_MAX 128

static _Thread_local int tls_guest_errno = 0;

/* Host boundary stack (outer host errno snapshots). */
static _Thread_local int tls_host_errno_stack[WEFT_ERRNO_STACK_MAX];
static _Thread_local int tls_host_errno_depth = 0;

/* Guest->host callback stack (outer guest errno snapshots + entry state). */
static _Thread_local int tls_cb_guest_stack[WEFT_ERRNO_STACK_MAX];
static _Thread_local int tls_cb_prev_in_guest[WEFT_ERRNO_STACK_MAX];
static _Thread_local int tls_cb_depth = 0;

static _Thread_local int tls_in_guest = 0;

int weft_errno_host_enter(void)
{
    if (tls_in_guest)
        return 0;
    if (tls_host_errno_depth >= WEFT_ERRNO_STACK_MAX)
        return 0;
    tls_host_errno_stack[tls_host_errno_depth++] = errno;
    errno = tls_guest_errno;
    tls_in_guest = 1;
    return 1;
}

void weft_errno_host_leave(int swapped)
{
    if (!swapped)
        return;
    tls_guest_errno = errno;
    tls_in_guest = 0;
    if (tls_host_errno_depth > 0) {
        tls_host_errno_depth--;
        errno = tls_host_errno_stack[tls_host_errno_depth];
    }
}

int weft_errno_callback_enter(void)
{
    if (tls_cb_depth >= WEFT_ERRNO_STACK_MAX)
        return 0;
    int guest = errno;
    tls_cb_guest_stack[tls_cb_depth] = guest;
    tls_cb_prev_in_guest[tls_cb_depth] = tls_in_guest;
    ++tls_cb_depth;
    /* Keep the thread-persistent guest errno current so a nested host->guest
     * invocation during the callback starts from the outer guest errno. */
    tls_guest_errno = guest;
    tls_in_guest = 0;
    if (tls_host_errno_depth > 0)
        errno = tls_host_errno_stack[tls_host_errno_depth - 1];
    else
        errno = 0;
    return 1;
}

void weft_errno_callback_leave(void)
{
    if (tls_cb_depth <= 0)
        return;
    --tls_cb_depth;
    /* Host callback errno updates stay local to the callback host frame and
     * must not overwrite the saved outer host sentinel (host errno across a
     * guest call is preserved) or the outer guest errno. */
    int guest = tls_cb_guest_stack[tls_cb_depth];
    tls_in_guest = tls_cb_prev_in_guest[tls_cb_depth];
    tls_guest_errno = guest;
    errno = guest;
}
