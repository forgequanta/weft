#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "loader/dl_lifecycle.h"

#include <dlfcn.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#ifndef RTLD_NOLOAD
#define RTLD_NOLOAD 0x00004
#endif
#ifndef RTLD_NODELETE
#define RTLD_NODELETE 0x01000
#endif
#ifndef RTLD_DI_LINKMAP
#define RTLD_DI_LINKMAP 2
#endif

typedef struct weft_dl_lifecycle_entry {
    void *handle;
    int refcount;
    int nodelete;
    struct weft_dl_lifecycle_entry *next;
} weft_dl_lifecycle_entry;

struct weft_dl_lifecycle {
    pthread_mutex_t lock;
    weft_dl_lifecycle_entry *head;
    weft_dl_lifecycle_unload_fn unload_cb;
    void *unload_user;
};

int weft_dl_lifecycle_flag_noload(int flags)
{
    return (flags & RTLD_NOLOAD) != 0;
}

int weft_dl_lifecycle_flag_nodelete(int flags)
{
    return (flags & RTLD_NODELETE) != 0;
}

int weft_dl_lifecycle_dlinfo_allowed(int request)
{
    return request == RTLD_DI_LINKMAP;
}

int weft_dl_lifecycle_create(weft_dl_lifecycle **out)
{
    weft_dl_lifecycle *lc;

    if (!out)
        return WEFT_ERR_INVALID;
    *out = NULL;
    lc = (weft_dl_lifecycle *)calloc(1, sizeof(*lc));
    if (!lc)
        return WEFT_ERR_NOMEM;
    pthread_mutex_init(&lc->lock, NULL);
    *out = lc;
    return WEFT_OK;
}

void weft_dl_lifecycle_destroy(weft_dl_lifecycle *lc)
{
    weft_dl_lifecycle_entry *e;
    weft_dl_lifecycle_entry *next;

    if (!lc)
        return;
    /* Callers must quiesce concurrent lifecycle calls before destroy. */
    e = lc->head;
    while (e) {
        next = e->next;
        free(e);
        e = next;
    }
    lc->head = NULL;
    pthread_mutex_destroy(&lc->lock);
    free(lc);
}

int weft_dl_lifecycle_set_unload_callback(weft_dl_lifecycle *lc,
                                          weft_dl_lifecycle_unload_fn fn,
                                          void *user)
{
    if (!lc)
        return WEFT_ERR_INVALID;
    pthread_mutex_lock(&lc->lock);
    lc->unload_cb = fn;
    lc->unload_user = fn ? user : NULL;
    pthread_mutex_unlock(&lc->lock);
    return WEFT_OK;
}

static weft_dl_lifecycle_entry *find_locked(weft_dl_lifecycle *lc,
                                            const void *handle)
{
    weft_dl_lifecycle_entry *e;

    for (e = lc->head; e; e = e->next) {
        if (e->handle == handle)
            return e;
    }
    return NULL;
}

int weft_dl_lifecycle_retain(weft_dl_lifecycle *lc, void *handle, int flags,
                             int *out_created)
{
    weft_dl_lifecycle_entry *e;

    if (out_created)
        *out_created = 0;
    if (!lc || !handle)
        return WEFT_ERR_INVALID;
    pthread_mutex_lock(&lc->lock);
    e = find_locked(lc, handle);
    if (!e) {
        e = (weft_dl_lifecycle_entry *)calloc(1, sizeof(*e));
        if (!e) {
            pthread_mutex_unlock(&lc->lock);
            return WEFT_ERR_NOMEM;
        }
        e->handle = handle;
        e->refcount = 1;
        e->nodelete = weft_dl_lifecycle_flag_nodelete(flags) ? 1 : 0;
        e->next = lc->head;
        lc->head = e;
        if (out_created)
            *out_created = 1;
    } else {
        if (e->refcount < 0)
            e->refcount = 0;
        e->refcount++;
        if (weft_dl_lifecycle_flag_nodelete(flags))
            e->nodelete = 1;
    }
    pthread_mutex_unlock(&lc->lock);
    return WEFT_OK;
}

int weft_dl_lifecycle_release(weft_dl_lifecycle *lc, void *handle,
                              int *out_should_unload)
{
    weft_dl_lifecycle_entry *e;
    weft_dl_lifecycle_entry *prev = NULL;
    weft_dl_lifecycle_unload_fn cb = NULL;
    void *cb_user = NULL;
    int should_unload = 0;

    if (out_should_unload)
        *out_should_unload = 0;
    if (!lc || !handle)
        return WEFT_ERR_INVALID;
    pthread_mutex_lock(&lc->lock);
    e = lc->head;
    while (e) {
        if (e->handle == handle)
            break;
        prev = e;
        e = e->next;
    }
    if (!e || e->refcount <= 0) {
        pthread_mutex_unlock(&lc->lock);
        return WEFT_ERR_NOT_FOUND;
    }
    e->refcount--;
    if (e->refcount == 0) {
        if (e->nodelete) {
            /* Retained forever in the public lifecycle table; the underlying
             * box64 object also pins a permanent reference. */
            should_unload = 0;
        } else {
            if (prev)
                prev->next = e->next;
            else
                lc->head = e->next;
            free(e);
            should_unload = 1;
            cb = lc->unload_cb;
            cb_user = lc->unload_user;
        }
    }
    pthread_mutex_unlock(&lc->lock);
    if (out_should_unload)
        *out_should_unload = should_unload;
    if (should_unload && cb)
        cb(cb_user, handle);
    return WEFT_OK;
}

int weft_dl_lifecycle_mark_nodelete(weft_dl_lifecycle *lc, void *handle)
{
    weft_dl_lifecycle_entry *e;

    if (!lc || !handle)
        return WEFT_ERR_INVALID;
    pthread_mutex_lock(&lc->lock);
    e = find_locked(lc, handle);
    if (!e) {
        pthread_mutex_unlock(&lc->lock);
        return WEFT_ERR_NOT_FOUND;
    }
    e->nodelete = 1;
    pthread_mutex_unlock(&lc->lock);
    return WEFT_OK;
}

int weft_dl_lifecycle_is_nodelete(weft_dl_lifecycle *lc, const void *handle)
{
    weft_dl_lifecycle_entry *e;
    int result = 0;

    if (!lc || !handle)
        return 0;
    pthread_mutex_lock(&lc->lock);
    e = find_locked(lc, handle);
    if (e && e->nodelete)
        result = 1;
    pthread_mutex_unlock(&lc->lock);
    return result;
}

int weft_dl_lifecycle_refcount(weft_dl_lifecycle *lc, const void *handle)
{
    weft_dl_lifecycle_entry *e;
    int result = -1;

    if (!lc || !handle)
        return -1;
    pthread_mutex_lock(&lc->lock);
    e = find_locked(lc, handle);
    if (e)
        result = e->refcount;
    pthread_mutex_unlock(&lc->lock);
    return result;
}

size_t weft_dl_lifecycle_entry_count(weft_dl_lifecycle *lc)
{
    weft_dl_lifecycle_entry *e;
    size_t n = 0;

    if (!lc)
        return 0;
    pthread_mutex_lock(&lc->lock);
    for (e = lc->head; e; e = e->next)
        n++;
    pthread_mutex_unlock(&lc->lock);
    return n;
}

size_t weft_dl_lifecycle_live_count(weft_dl_lifecycle *lc)
{
    weft_dl_lifecycle_entry *e;
    size_t n = 0;

    if (!lc)
        return 0;
    pthread_mutex_lock(&lc->lock);
    for (e = lc->head; e; e = e->next) {
        if (e->refcount > 0)
            n++;
    }
    pthread_mutex_unlock(&lc->lock);
    return n;
}

int weft_dl_lifecycle_has_leaks(weft_dl_lifecycle *lc)
{
    return weft_dl_lifecycle_live_count(lc) != 0;
}

int weft_dl_lifecycle_validate_dlinfo(weft_dl_lifecycle *lc, void *handle,
                                      int request, void *arg)
{
    weft_dl_lifecycle_entry *e;
    int active = 0;

    if (!lc || !handle || !arg)
        return WEFT_ERR_INVALID;
    pthread_mutex_lock(&lc->lock);
    e = find_locked(lc, handle);
    if (e && e->refcount > 0)
        active = 1;
    pthread_mutex_unlock(&lc->lock);
    if (!active)
        return WEFT_ERR_NOT_FOUND;
    if (!weft_dl_lifecycle_dlinfo_allowed(request))
        return WEFT_ERR_UNSUPPORTED;
    return WEFT_OK;
}
