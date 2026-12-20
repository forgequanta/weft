/*
 * Task 7.2 stress fixture: 6.7/6.9 unload snapshot ownership/rollback paths
 * against the real embedded engine (unsanitized libweft-engine.so) with a
 * sanitized test harness.
 *
 * Covers:
 *   - commit snapshot OOM fail-closed (WEFT_TEST_FORCE_OOM_UNLOADING_TRACK):
 *     close returns NOMEM, handle/stub stays usable, retry succeeds;
 *   - wrapped post-FreeBridge window: FIND_OWNER BUSY and root call rejected
 *     until commit cleanup, invalid close must not clear the snapshot;
 *   - owner CANCEL race: owner preflight reservation is canceled (test delay
 *     hook) while a worker starts a new final close that installs its own
 *     snapshot; the new snapshot remains effective in its post-FreeBridge
 *     window.
 *
 * TSan cannot coexist with the unsanitized box64 engine signal/JIT runtime in
 * the same process, so this fixture reports an explicit SKIP under TSan and is
 * covered by ASan+UBSan and plain runs plus pure-Weft TSan stress.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "weft_engine.h"

#ifndef WEFT_TEST_SKIP_RETURN_CODE
#define WEFT_TEST_SKIP_RETURN_CODE 77
#endif

#define DI_PREFLIGHT_DLCLOSE 0x57454602
#define DI_CANCEL_DLCLOSE 0x57454603
#define DI_FIND_OWNER 0x57454605

typedef struct engine_api {
    void *lib;
    int (*init)(const weft_engine_config *, weft_engine **);
    void (*cleanup)(weft_engine *);
    void *(*dlopen_fn)(weft_engine *, const char *, int);
    void *(*dlsym_fn)(weft_engine *, void *, const char *);
    int (*dlclose_fn)(weft_engine *, void *);
    int (*dlinfo_fn)(weft_engine *, void *, int, void *);
    const char *(*dlerror_fn)(weft_engine *);
    int (*call_fn)(weft_engine *, void *, weft_guest_regs *);
} engine_api;

static engine_api g_api;
static int g_failures;

static int find_root(char *out, size_t cap)
{
    const char *file = __FILE__;
    const char *marker = strstr(file, "/tests/stress/loader/");
    if (file[0] != '/' || marker == NULL)
        return 0;
    size_t len = (size_t)(marker - file);
    if (len + 1 > cap)
        return 0;
    memcpy(out, file, len);
    out[len] = '\0';
    return 1;
}

static int load_engine_api(const char *root)
{
    const char *envp = getenv("WEFT_ENGINE_PATH");
    char path[PATH_MAX];
    const char *cands[6];
    int n = 0;

    memset(&g_api, 0, sizeof(g_api));
    if (envp && envp[0])
        cands[n++] = envp;
    snprintf(path, sizeof(path), "%s/build/libweft-engine.so", root);
    cands[n++] = path;
    cands[n++] = "./libweft-engine.so";
    cands[n++] = "libweft-engine.so";
    cands[n] = NULL;
    for (int i = 0; cands[i]; i++) {
        g_api.lib = dlopen(cands[i], RTLD_NOW | RTLD_LOCAL);
        if (g_api.lib)
            break;
    }
    if (!g_api.lib)
        return 0;
    g_api.init = (int (*)(const weft_engine_config *, weft_engine **))
        dlsym(g_api.lib, "weft_engine_init");
    g_api.cleanup = (void (*)(weft_engine *))
        dlsym(g_api.lib, "weft_engine_cleanup");
    g_api.dlopen_fn = (void *(*)(weft_engine *, const char *, int))
        dlsym(g_api.lib, "weft_engine_dlopen");
    g_api.dlsym_fn = (void *(*)(weft_engine *, void *, const char *))
        dlsym(g_api.lib, "weft_engine_dlsym");
    g_api.dlclose_fn = (int (*)(weft_engine *, void *))
        dlsym(g_api.lib, "weft_engine_dlclose");
    g_api.dlinfo_fn = (int (*)(weft_engine *, void *, int, void *))
        dlsym(g_api.lib, "weft_engine_dlinfo");
    g_api.dlerror_fn = (const char *(*)(weft_engine *))
        dlsym(g_api.lib, "weft_engine_dlerror");
    g_api.call_fn = (int (*)(weft_engine *, void *, weft_guest_regs *))
        dlsym(g_api.lib, "weft_engine_call");
    if (!g_api.init || !g_api.cleanup || !g_api.dlopen_fn ||
        !g_api.dlsym_fn || !g_api.dlclose_fn || !g_api.dlinfo_fn ||
        !g_api.dlerror_fn || !g_api.call_fn) {
        dlclose(g_api.lib);
        memset(&g_api, 0, sizeof(g_api));
        return 0;
    }
    return 1;
}

static int init_engine(weft_engine **out)
{
    weft_engine_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.struct_size = sizeof(cfg);
    cfg.abi_version = WEFT_ABI_VERSION;
    cfg.dynarec = 0;
    cfg.exit_policy = WEFT_EXIT_LINUX;
    return g_api.init(&cfg, out);
}

struct close_arg {
    weft_engine *e;
    void *h;
    int retry_busy;
    int rc;
    int tries;
};

static void *close_worker(void *opaque)
{
    struct close_arg *a = (struct close_arg *)opaque;
    a->rc = -999;
    a->tries = 0;
    for (;;) {
        int rc = g_api.dlclose_fn(a->e, a->h);
        a->tries++;
        if (rc == WEFT_OK) {
            a->rc = WEFT_OK;
            break;
        }
        if (a->retry_busy && rc == WEFT_ERR_BUSY && a->tries < 2000) {
            usleep(2000);
            continue;
        }
        a->rc = rc;
        break;
    }
    return NULL;
}

static int test_oom_fail_closed(void)
{
    weft_engine *e = NULL;
    void *h, *stub;

    if (init_engine(&e) != WEFT_OK || !e)
        return -1;
    h = g_api.dlopen_fn(e, "librt.so.1", RTLD_NOW | RTLD_GLOBAL);
    if (!h) {
        g_api.cleanup(e);
        return 77;
    }
    stub = g_api.dlsym_fn(e, h, "clock_nanosleep");
    if (!stub) {
        g_api.cleanup(e);
        return 1;
    }
    setenv("WEFT_TEST_FORCE_OOM_UNLOADING_TRACK", "1", 1);
    int oom_rc = g_api.dlclose_fn(e, h);
    unsetenv("WEFT_TEST_FORCE_OOM_UNLOADING_TRACK");
    if (oom_rc != WEFT_ERR_NOMEM) {
        fprintf(stderr,
                "stress.loader.engine_unload.oom: close rc=%d expected %d\n",
                oom_rc, WEFT_ERR_NOMEM);
        g_api.cleanup(e);
        return 1;
    }
    if (g_api.dlsym_fn(e, h, "clock_nanosleep") == NULL) {
        fprintf(stderr,
                "stress.loader.engine_unload.oom: stub/handle invalidated "
                "after OOM\n");
        g_api.cleanup(e);
        return 1;
    }
    int retry_rc = g_api.dlclose_fn(e, h);
    if (retry_rc != WEFT_OK) {
        fprintf(stderr,
                "stress.loader.engine_unload.oom: retry close rc=%d\n",
                retry_rc);
        g_api.cleanup(e);
        return 1;
    }
    g_api.cleanup(e);
    printf("[PASS] stress.loader.engine_unload.oom: snapshot OOM failed closed "
           "and retry closed cleanly\n");
    return 0;
}

static int test_post_free_window(void)
{
    weft_engine *e = NULL;
    void *h, *bridge, *owner = (void *)0x1;
    pthread_t th;
    struct close_arg arg;

    if (init_engine(&e) != WEFT_OK || !e)
        return -1;
    h = g_api.dlopen_fn(e, "librt.so.1", RTLD_NOW | RTLD_GLOBAL);
    if (!h) {
        g_api.cleanup(e);
        return 77;
    }
    bridge = g_api.dlsym_fn(e, h, "clock_nanosleep");
    if (!bridge) {
        g_api.cleanup(e);
        return 1;
    }
    setenv("WEFT_TEST_WRAPPED_POST_FREE_DELAY_MS", "500", 1);
    memset(&arg, 0, sizeof(arg));
    arg.e = e;
    arg.h = h;
    arg.rc = -999;
    if (pthread_create(&th, NULL, close_worker, &arg) != 0) {
        g_api.cleanup(e);
        return 1;
    }
    usleep(120 * 1000);
    int find_rc = g_api.dlinfo_fn(e, bridge, DI_FIND_OWNER, &owner);
    weft_guest_regs regs;
    memset(&regs, 0, sizeof(regs));
    regs.rflags = 0x202;
    int call_rc = g_api.call_fn(e, bridge, &regs);
    int invalid_rc = g_api.dlclose_fn(e, (void *)(uintptr_t)0xdead1);
    pthread_join(th, NULL);
    unsetenv("WEFT_TEST_WRAPPED_POST_FREE_DELAY_MS");
    if (arg.rc != WEFT_OK || find_rc != WEFT_ERR_BUSY ||
        call_rc != WEFT_ERR_NOT_INIT || regs.rax != 0 ||
        invalid_rc != WEFT_ERR_INVALID) {
        fprintf(stderr,
                "stress.loader.engine_unload.postfree: close=%d find=%d "
                "call=%d rax=%llu invalid=%d\n",
                arg.rc, find_rc, call_rc, (unsigned long long)regs.rax,
                invalid_rc);
        g_api.cleanup(e);
        return 1;
    }
    h = g_api.dlopen_fn(e, "librt.so.1", RTLD_NOW | RTLD_GLOBAL);
    if (!h || !g_api.dlsym_fn(e, h, "clock_nanosleep") ||
        g_api.dlclose_fn(e, h) != WEFT_OK) {
        fprintf(stderr,
                "stress.loader.engine_unload.postfree: reload/close failed\n");
        g_api.cleanup(e);
        return 1;
    }
    g_api.cleanup(e);
    printf("[PASS] stress.loader.engine_unload.postfree: post-FreeBridge "
           "snapshot window stayed fail-closed\n");
    return 0;
}

static int test_owner_cancel_race(void)
{
    weft_engine *e = NULL;
    void *h, *bridge, *owner = (void *)0x1;
    pthread_t th;
    struct close_arg arg;
    int timeout = 2000;

    if (init_engine(&e) != WEFT_OK || !e)
        return -1;
    h = g_api.dlopen_fn(e, "librt.so.1", RTLD_NOW | RTLD_GLOBAL);
    if (!h) {
        g_api.cleanup(e);
        return 77;
    }
    bridge = g_api.dlsym_fn(e, h, "clock_nanosleep");
    if (!bridge) {
        g_api.cleanup(e);
        return 1;
    }
    if (g_api.dlinfo_fn(e, h, DI_PREFLIGHT_DLCLOSE, &timeout) != WEFT_OK) {
        fprintf(stderr,
                "stress.loader.engine_unload.cancel: preflight failed\n");
        g_api.cleanup(e);
        return 1;
    }
    setenv("WEFT_TEST_WRAPPED_POST_FREE_DELAY_MS", "700", 1);
    setenv("WEFT_TEST_CANCEL_CLEANUP_DELAY_MS", "200", 1);
    memset(&arg, 0, sizeof(arg));
    arg.e = e;
    arg.h = h;
    arg.retry_busy = 1;
    arg.rc = -999;
    if (pthread_create(&th, NULL, close_worker, &arg) != 0) {
        g_api.cleanup(e);
        return 1;
    }
    usleep(20 * 1000);
    int cancel_rc = g_api.dlinfo_fn(e, h, DI_CANCEL_DLCLOSE, &timeout);
    int invalid_rc = g_api.dlclose_fn(e, (void *)(uintptr_t)0xdead2);
    int find_rc = g_api.dlinfo_fn(e, bridge, DI_FIND_OWNER, &owner);
    weft_guest_regs regs;
    memset(&regs, 0, sizeof(regs));
    regs.rflags = 0x202;
    int call_rc = g_api.call_fn(e, bridge, &regs);
    pthread_join(th, NULL);
    unsetenv("WEFT_TEST_WRAPPED_POST_FREE_DELAY_MS");
    unsetenv("WEFT_TEST_CANCEL_CLEANUP_DELAY_MS");
    if (cancel_rc != WEFT_OK || arg.rc != WEFT_OK ||
        find_rc != WEFT_ERR_BUSY || call_rc != WEFT_ERR_NOT_INIT ||
        regs.rax != 0 || invalid_rc != WEFT_ERR_INVALID) {
        fprintf(stderr,
                "stress.loader.engine_unload.cancel: cancel=%d close=%d "
                "tries=%d find=%d call=%d rax=%llu invalid=%d\n",
                cancel_rc, arg.rc, arg.tries, find_rc, call_rc,
                (unsigned long long)regs.rax, invalid_rc);
        g_api.cleanup(e);
        return 1;
    }
    g_api.cleanup(e);
    printf("[PASS] stress.loader.engine_unload.cancel: owner CANCEL race kept "
           "new final-close snapshot active\n");
    return 0;
}

int main(void)
{
    char root[PATH_MAX];
    int rc;

#if defined(__SANITIZE_THREAD__) && __SANITIZE_THREAD__
    printf("[SKIP] stress.loader.engine_unload: TSan runtime cannot coexist "
           "with unsanitized box64 engine signal/JIT path; covered by "
           "ASan+UBSan/plain runs plus pure-Weft TSan snapshots stress\n");
    return WEFT_TEST_SKIP_RETURN_CODE;
#endif
    if (!find_root(root, sizeof(root))) {
        printf("[FAIL] stress.loader.engine_unload: cannot locate repo root\n");
        return 1;
    }
    if (!load_engine_api(root)) {
        printf("[SKIP] stress.loader.engine_unload: libweft-engine.so "
               "unavailable\n");
        return WEFT_TEST_SKIP_RETURN_CODE;
    }
    alarm(60);
    rc = test_oom_fail_closed();
    if (rc == 77) {
        printf("[SKIP] stress.loader.engine_unload: wrapped librt.so.1 "
               "unavailable\n");
        dlclose(g_api.lib);
        return WEFT_TEST_SKIP_RETURN_CODE;
    }
    if (rc != 0)
        g_failures++;
    if (rc == 0 && test_post_free_window() != 0)
        g_failures++;
    if (rc == 0 && test_owner_cancel_race() != 0)
        g_failures++;
    dlclose(g_api.lib);
    if (g_failures != 0)
        return 1;
    printf("[PASS] stress.loader.engine_unload: OOM/post-FreeBridge/owner "
           "CANCEL snapshot stress\n");
    fflush(stdout);
    return 0;
}
