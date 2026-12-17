#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "runtime/thread.h"

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static void set_error(char *errbuf, size_t errlen, const char *fmt, ...)
{
    va_list ap;
    if (!errbuf || errlen == 0)
        return;
    va_start(ap, fmt);
    vsnprintf(errbuf, errlen, fmt, ap);
    va_end(ap);
    errbuf[errlen - 1] = '\0';
}

static int valid_page_size(size_t page_size)
{
    return page_size != 0 && (page_size & (page_size - 1u)) == 0;
}

int weft_thread_validate_stack_size(size_t requested, char *errbuf,
                                    size_t errlen)
{
    if (errbuf && errlen)
        errbuf[0] = '\0';
    if (requested == 0)
        return WEFT_OK;
    if (requested < WEFT_THREAD_STACK_MIN_SIZE ||
        requested > WEFT_THREAD_STACK_MAX_SIZE) {
        set_error(errbuf, errlen,
                  "guest_stack_size %zu out of range (expected 0 or %zu..%zu)",
                  requested, (size_t)WEFT_THREAD_STACK_MIN_SIZE,
                  (size_t)WEFT_THREAD_STACK_MAX_SIZE);
        return WEFT_ERR_INVALID;
    }
    return WEFT_OK;
}

int weft_thread_effective_stack_size(size_t requested, size_t page_size,
                                     size_t *out_effective)
{
    size_t eff;
    if (!out_effective || !valid_page_size(page_size))
        return WEFT_ERR_INVALID;
    if (weft_thread_validate_stack_size(requested, NULL, 0) != WEFT_OK)
        return WEFT_ERR_INVALID;
    eff = requested ? requested : WEFT_THREAD_STACK_DEFAULT_SIZE;
    if (eff > SIZE_MAX - (page_size - 1u))
        return WEFT_ERR_NOMEM;
    eff = (eff + page_size - 1u) & ~(page_size - 1u);
    if (eff == 0 || eff > SIZE_MAX - page_size)
        return WEFT_ERR_NOMEM;
    *out_effective = eff;
    return WEFT_OK;
}

int weft_thread_stack_map_layout(size_t effective_stack, size_t page_size,
                                 size_t *out_guard, size_t *out_total)
{
    size_t total;
    if (effective_stack == 0 || !valid_page_size(page_size))
        return WEFT_ERR_INVALID;
    if (effective_stack > SIZE_MAX - page_size)
        return WEFT_ERR_INVALID;
    total = effective_stack + page_size;
    if (out_guard)
        *out_guard = page_size;
    if (out_total)
        *out_total = total;
    return WEFT_OK;
}

int weft_thread_policy_init(weft_thread_policy *policy,
                            size_t requested_stack_size, size_t page_size,
                            size_t max_nesting_depth, char *errbuf,
                            size_t errlen)
{
    size_t effective = 0, guard = 0, total = 0;
    int rc;
    if (errbuf && errlen)
        errbuf[0] = '\0';
    if (!policy) {
        set_error(errbuf, errlen, "NULL thread policy");
        return WEFT_ERR_INVALID;
    }
    weft_thread_policy_reset(policy);
    if (!valid_page_size(page_size)) {
        set_error(errbuf, errlen,
                  "invalid page_size %zu (expected power of two)", page_size);
        return WEFT_ERR_INVALID;
    }
    if (max_nesting_depth == 0 ||
        max_nesting_depth > WEFT_THREAD_MAX_NESTING_DEPTH) {
        set_error(errbuf, errlen,
                  "invalid max_nesting_depth %zu (expected 1..%zu)",
                  max_nesting_depth,
                  (size_t)WEFT_THREAD_MAX_NESTING_DEPTH);
        return WEFT_ERR_INVALID;
    }
    rc = weft_thread_validate_stack_size(requested_stack_size, errbuf, errlen);
    if (rc != WEFT_OK)
        return rc;
    rc = weft_thread_effective_stack_size(requested_stack_size, page_size,
                                          &effective);
    if (rc != WEFT_OK) {
        set_error(errbuf, errlen, "cannot compute effective guest stack size");
        return rc;
    }
    rc = weft_thread_stack_map_layout(effective, page_size, &guard, &total);
    if (rc != WEFT_OK) {
        set_error(errbuf, errlen, "guest stack layout overflow");
        return rc;
    }
    policy->guest_stack_size = effective;
    policy->page_size = page_size;
    policy->guard_size = guard;
    policy->map_size = total;
    policy->max_nesting_depth = max_nesting_depth;
    policy->initialized = 1;
    return WEFT_OK;
}

int weft_thread_policy_stack_layout(const weft_thread_policy *policy,
                                    size_t *out_guard, size_t *out_total)
{
    if (!policy || !policy->initialized)
        return WEFT_ERR_INVALID;
    if (out_guard)
        *out_guard = policy->guard_size;
    if (out_total)
        *out_total = policy->map_size;
    return WEFT_OK;
}

int weft_thread_policy_stack_address_usable(const weft_thread_policy *policy,
                                            uintptr_t map_base,
                                            uintptr_t addr)
{
    uintptr_t start, end;
    if (!policy || !policy->initialized)
        return 0;
    if (map_base > UINTPTR_MAX - policy->map_size)
        return 0;
    start = map_base + policy->guard_size;
    end = map_base + policy->map_size;
    if (start > end)
        return 0;
    return addr >= start && addr < end;
}

void weft_thread_policy_reset(weft_thread_policy *policy)
{
    if (policy)
        memset(policy, 0, sizeof(*policy));
}

/* ---- thread-local nested call depth guard ---- */

typedef struct weft_thread_nesting_tls {
    size_t depth;
    size_t limit;
    char error[256];
} weft_thread_nesting_tls;

static _Thread_local weft_thread_nesting_tls g_nesting = {
    0, WEFT_THREAD_MAX_NESTING_DEPTH, ""};

static void nesting_set_error(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_nesting.error, sizeof(g_nesting.error), fmt, ap);
    va_end(ap);
    g_nesting.error[sizeof(g_nesting.error) - 1] = '\0';
}

void weft_thread_nesting_reset(void)
{
    g_nesting.depth = 0;
    g_nesting.limit = WEFT_THREAD_MAX_NESTING_DEPTH;
    g_nesting.error[0] = '\0';
}

int weft_thread_nesting_set_limit(size_t limit)
{
    if (limit == 0 || limit > WEFT_THREAD_MAX_NESTING_DEPTH) {
        nesting_set_error("invalid nesting depth limit %zu (expected 1..%zu)",
                          limit, (size_t)WEFT_THREAD_MAX_NESTING_DEPTH);
        return WEFT_ERR_INVALID;
    }
    if (limit < g_nesting.depth) {
        nesting_set_error("nesting limit %zu is below current depth %zu",
                          limit, g_nesting.depth);
        return WEFT_ERR_BUSY;
    }
    g_nesting.limit = limit;
    g_nesting.error[0] = '\0';
    return WEFT_OK;
}

size_t weft_thread_nesting_limit(void)
{
    if (g_nesting.limit == 0)
        g_nesting.limit = WEFT_THREAD_MAX_NESTING_DEPTH;
    return g_nesting.limit;
}

int weft_thread_nesting_enter(void)
{
    if (g_nesting.depth >= weft_thread_nesting_limit()) {
        nesting_set_error("guest nested call depth limit %zu exceeded",
                          weft_thread_nesting_limit());
        return WEFT_ERR_BUSY;
    }
    g_nesting.depth++;
    g_nesting.error[0] = '\0';
    return WEFT_OK;
}

int weft_thread_nesting_leave(void)
{
    if (g_nesting.depth == 0) {
        nesting_set_error("guest nested call depth underflow");
        return WEFT_ERR_INVALID;
    }
    g_nesting.depth--;
    return WEFT_OK;
}

size_t weft_thread_nesting_depth(void)
{
    return g_nesting.depth;
}

const char *weft_thread_nesting_error(void)
{
    return g_nesting.error;
}

void weft_thread_nesting_clear_error(void)
{
    g_nesting.error[0] = '\0';
}
