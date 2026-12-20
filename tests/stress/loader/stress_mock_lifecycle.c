/*
 * Pure-Weft loader lifecycle stress fixture with a strong mock engine.
 *
 * Links the sanitized Weft core and runs from a temporary executable layout
 * containing loader_mock_engine.c compiled into libweft-engine.so, so
 * deterministic $ORIGIN engine loading works under ASan+UBSan, TSan and plain
 * builds without the unsanitized box64 engine.
 *
 * Covers:
 *   - repeated legal weft_load/dlopen/dlsym_with_signature/call/dlclose/unload
 *     cycles and resource/cleanup accounting;
 *   - final dlclose failure preserving the live handle, resolution visibility
 *     and both explicit and global stubs, followed by a successful retry;
 *   - unrelated and non-final closes keeping still-valid stubs usable;
 *   - failed eager IFUNC/fixup dlopen rollback through ordinary engine dlclose
 *     without disturbing unrelated stubs and with clean reload;
 *   - legal concurrent dlopen/dlsym/stub-call/dlclose of distinct libraries
 *     on one live context.
 * Post-close old pointers and overlapping final close are caller UB under the
 * simplified contract and are intentionally not exercised.
 */
#define _GNU_SOURCE 1
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "weft.h"
#include "weft_engine.h"
#include "../../fixtures/mock_engine/mock_engine_test_helpers.h"

#define MOCK_WORKERS 4

#if defined(__SANITIZE_THREAD__) && __SANITIZE_THREAD__
/* The host LoongArch TSan runtime's fstat interceptor crashes on this
 * toolchain/glibc combination (null call while handling fstat from
 * image_open). Route libc fstat through the kernel syscall so the sanitized
 * loader can parse the IFUNC ELF fixture; no race instrumentation is lost for
 * a one-shot stack stat buffer read. */
int fstat(int fd, struct stat *st)
{
    return (int)syscall(SYS_fstat, fd, st);
}
#endif

typedef void (*ctrl_reset_fn)(void);
typedef void *(*ctrl_void_fn)(void);
typedef void *(*ctrl_handle_t_fn)(int);
typedef int (*ctrl_refs_fn)(void *);
typedef void (*ctrl_set_fail_fn)(void *, int);
typedef void (*ctrl_set_fail_linkmap_fn)(int);
typedef void (*ctrl_set_call_fail_fn)(int);
typedef void (*ctrl_set_ifunc_guest_fn)(const char *);
typedef int (*ctrl_get_fn)(void);

typedef struct mock_loader_ctrl {
    void *lib;
    ctrl_reset_fn reset;
    ctrl_void_fn handle_a;
    ctrl_void_fn handle_b;
    ctrl_void_fn handle_c;
    ctrl_void_fn handle_u;
    ctrl_handle_t_fn handle_t;
    ctrl_refs_fn refs;
    ctrl_set_fail_fn set_fail;
    ctrl_set_fail_linkmap_fn set_fail_linkmap;
    ctrl_set_call_fail_fn set_call_fail;
    ctrl_set_ifunc_guest_fn set_ifunc_guest;
    ctrl_get_fn call_calls;
    ctrl_get_fn cleanup_calls;
    ctrl_get_fn init_calls;
    ctrl_get_fn dlopen_calls;
} mock_loader_ctrl;

static mock_loader_ctrl g_ctrl;
static atomic_int g_failures;

static void failf(const char *fmt, ...)
{
    va_list ap;
    fprintf(stderr, "[FAIL] stress.loader.mock_lifecycle: ");
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fprintf(stderr, "\n");
    atomic_fetch_add_explicit(&g_failures, 1, memory_order_relaxed);
}

#define CHECK(cond, ...)                                                       \
    do {                                                                       \
        if (!(cond))                                                           \
            failf(__VA_ARGS__);                                                \
    } while (0)

static int ctrl_open(void)
{
    const char *dir = getenv("WEFT_LOADER_MOCK_DIR");
    char path[1024];

    memset(&g_ctrl, 0, sizeof(g_ctrl));
    if (dir == NULL || dir[0] == '\0')
        return -1;
    snprintf(path, sizeof(path), "%s/libweft-engine.so", dir);
    g_ctrl.lib = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (g_ctrl.lib == NULL)
        return -1;
    g_ctrl.reset =
        (ctrl_reset_fn)dlsym(g_ctrl.lib, "mock_loader_reset");
    g_ctrl.handle_a =
        (ctrl_void_fn)dlsym(g_ctrl.lib, "mock_loader_handle_a");
    g_ctrl.handle_b =
        (ctrl_void_fn)dlsym(g_ctrl.lib, "mock_loader_handle_b");
    g_ctrl.handle_c =
        (ctrl_void_fn)dlsym(g_ctrl.lib, "mock_loader_handle_c");
    g_ctrl.handle_u =
        (ctrl_void_fn)dlsym(g_ctrl.lib, "mock_loader_handle_u");
    g_ctrl.handle_t =
        (ctrl_handle_t_fn)dlsym(g_ctrl.lib, "mock_loader_handle_t");
    g_ctrl.refs = (ctrl_refs_fn)dlsym(g_ctrl.lib, "mock_loader_refs");
    g_ctrl.set_fail =
        (ctrl_set_fail_fn)dlsym(g_ctrl.lib, "mock_loader_set_fail");
    g_ctrl.set_fail_linkmap = (ctrl_set_fail_linkmap_fn)dlsym(
        g_ctrl.lib, "mock_loader_set_fail_linkmap");
    g_ctrl.set_call_fail =
        (ctrl_set_call_fail_fn)dlsym(g_ctrl.lib,
                                     "mock_loader_set_call_fail");
    g_ctrl.set_ifunc_guest = (ctrl_set_ifunc_guest_fn)dlsym(
        g_ctrl.lib, "mock_loader_set_ifunc_guest");
    g_ctrl.call_calls =
        (ctrl_get_fn)dlsym(g_ctrl.lib, "mock_loader_call_calls");
    g_ctrl.cleanup_calls =
        (ctrl_get_fn)dlsym(g_ctrl.lib, "mock_loader_cleanup_calls");
    g_ctrl.init_calls =
        (ctrl_get_fn)dlsym(g_ctrl.lib, "mock_loader_init_calls");
    g_ctrl.dlopen_calls =
        (ctrl_get_fn)dlsym(g_ctrl.lib, "mock_loader_dlopen_calls");
    if (!g_ctrl.reset || !g_ctrl.handle_a || !g_ctrl.handle_b ||
        !g_ctrl.handle_c || !g_ctrl.handle_u || !g_ctrl.handle_t ||
        !g_ctrl.refs || !g_ctrl.set_fail || !g_ctrl.set_fail_linkmap ||
        !g_ctrl.set_call_fail || !g_ctrl.set_ifunc_guest ||
        !g_ctrl.call_calls || !g_ctrl.cleanup_calls || !g_ctrl.init_calls ||
        !g_ctrl.dlopen_calls) {
        dlclose(g_ctrl.lib);
        g_ctrl.lib = NULL;
        return -1;
    }
    return 0;
}

static long stress_iters(long def)
{
    const char *v = getenv("WEFT_STRESS_ITERS");
    if (v != NULL && v[0] != '\0') {
        char *end = NULL;
        long n = strtol(v, &end, 10);
        if (end != NULL && *end == '\0' && n > 0)
            return n;
    }
    return def;
}

static int call_stub_sig(void *stub, const char *sig)
{
    if (stub == NULL)
        return -999;
    if (strcmp(sig, "iFi") == 0) {
        int (*fn)(int) = NULL;
        memcpy(&fn, &stub, sizeof(fn));
        return fn != NULL ? fn(7) : -998;
    }
    if (strcmp(sig, "iFii") == 0) {
        int (*fn)(int, int) = NULL;
        memcpy(&fn, &stub, sizeof(fn));
        return fn != NULL ? fn(7, 11) : -997;
    }
    return -996;
}

static int expect_stub_sig(void *stub, const char *sig, const char *label)
{
    int rc = call_stub_sig(stub, sig);
    if (rc != 123) {
        failf("%s stub call sig=%s rc=%d expected=123", label, sig, rc);
        return 0;
    }
    return 1;
}

static int expect_stub(void *stub, const char *label)
{
    return expect_stub_sig(stub, "iFi", label);
}

static int test_legal_cycles(void)
{
    long rounds = stress_iters(20);
    int before_init = g_ctrl.init_calls();
    int before_cleanup = g_ctrl.cleanup_calls();

    for (long r = 0; r < rounds; r++) {
        weft_ctx *w = weft_load(NULL);
        void *h;
        void *stub;
        if (w == NULL) {
            failf("cycle %ld weft_load failed: %s", r,
                  weft_dlerror(NULL) ? weft_dlerror(NULL) : "(null)");
            return 0;
        }
        h = weft_dlopen(w, "/mock/A.so", RTLD_NOW);
        if (h == NULL) {
            failf("cycle %ld dlopen failed: %s", r,
                  weft_dlerror(w) ? weft_dlerror(w) : "(null)");
            (void)weft_unload(w);
            return 0;
        }
        stub = weft_dlsym_with_signature(w, h, "alpha", "iFi");
        if (stub == NULL) {
            failf("cycle %ld dlsym_with_signature failed: %s", r,
                  weft_dlerror(w) ? weft_dlerror(w) : "(null)");
            (void)weft_dlclose(w, h);
            (void)weft_unload(w);
            return 0;
        }
        if (!expect_stub(stub, "cycle")) {
            (void)weft_dlclose(w, h);
            (void)weft_unload(w);
            return 0;
        }
        if (weft_dlclose(w, h) != WEFT_OK) {
            failf("cycle %ld dlclose failed: %s", r,
                  weft_dlerror(w) ? weft_dlerror(w) : "(null)");
            (void)weft_unload(w);
            return 0;
        }
        if (weft_unload(w) != WEFT_OK) {
            failf("cycle %ld unload failed", r);
            return 0;
        }
    }
    CHECK(g_ctrl.refs(g_ctrl.handle_a()) == 0,
          "legal cycles left mock handle A refs=%d",
          g_ctrl.refs(g_ctrl.handle_a()));
    CHECK(g_ctrl.init_calls() == before_init + (int)rounds,
          "legal cycles init calls=%d expected=%d", g_ctrl.init_calls(),
          before_init + (int)rounds);
    CHECK(g_ctrl.cleanup_calls() == before_cleanup + (int)rounds,
          "legal cycles cleanup calls=%d expected=%d", g_ctrl.cleanup_calls(),
          before_cleanup + (int)rounds);
    return atomic_load(&g_failures) == 0;
}

static int test_close_failure_stub_retention(void)
{
    weft_ctx *w = weft_load(NULL);
    void *hA;
    void *stubA;
    void *globalA;
    void *again;
    int before;
    int cleanup_before;
    int closed = 0;

    if (w == NULL) {
        failf("close_failure weft_load failed");
        return 0;
    }
    hA = weft_dlopen(w, "/mock/A.so", RTLD_NOW | RTLD_GLOBAL);
    if (hA == NULL) {
        failf("close_failure dlopen A failed: %s",
              weft_dlerror(w) ? weft_dlerror(w) : "(null)");
        (void)weft_unload(w);
        return 0;
    }
    stubA = weft_dlsym_with_signature(w, hA, "alpha", "iFi");
    globalA = weft_dlsym_with_signature(w, RTLD_DEFAULT, "alpha", "iFi");
    if (stubA == NULL || globalA == NULL) {
        failf("close_failure resolve stubs failed: %s",
              weft_dlerror(w) ? weft_dlerror(w) : "(null)");
        (void)weft_dlclose(w, hA);
        (void)weft_unload(w);
        return 0;
    }
    if (!expect_stub(stubA, "pre-failure explicit") ||
        !expect_stub(globalA, "pre-failure global"))
        goto done_close;

    g_ctrl.set_fail(hA, 1);
    CHECK(weft_dlclose(w, hA) != WEFT_OK,
          "close_failure expected dlclose failure");
    CHECK(g_ctrl.refs(hA) == 1,
          "close_failure refs=%d expected 1 after failed close",
          g_ctrl.refs(hA));
    if (!expect_stub(stubA, "post-failure explicit") ||
        !expect_stub(globalA, "post-failure global"))
        goto done_close;
    CHECK(weft_dlsym(w, hA, "alpha") != NULL,
          "close_failure resolution visibility lost after failed close");
    again = weft_dlsym_with_signature(w, hA, "alpha", "iFi");
    if (again == NULL || !expect_stub(again, "post-failure fresh"))
        goto done_close;
    g_ctrl.set_fail(hA, 0);
    before = g_ctrl.call_calls();
    {
        int rc = weft_dlclose(w, hA);
        CHECK(rc == WEFT_OK, "close_failure retry dlclose failed: %s",
              weft_dlerror(w) ? weft_dlerror(w) : "(null)");
        if (rc == WEFT_OK)
            closed = 1;
    }
    CHECK(g_ctrl.refs(hA) == 0, "close_failure refs=%d expected 0",
          g_ctrl.refs(hA));
    CHECK(g_ctrl.call_calls() == before,
          "close_failure retry unexpectedly called stub");

done_close:
    g_ctrl.set_fail(hA, 0);
    if (!closed) {
        int rc = weft_dlclose(w, hA);
        CHECK(rc == WEFT_OK || g_ctrl.refs(hA) == 0,
              "close_failure cleanup dlclose failed rc=%d refs=%d", rc,
              g_ctrl.refs(hA));
    }
    cleanup_before = g_ctrl.cleanup_calls();
    CHECK(weft_unload(w) == WEFT_OK, "close_failure unload failed");
    CHECK(g_ctrl.cleanup_calls() == cleanup_before + 1,
          "close_failure cleanup delta=%d",
          g_ctrl.cleanup_calls() - cleanup_before);
    return atomic_load(&g_failures) == 0;
}

static int test_unrelated_and_nonfinal_close(void)
{
    weft_ctx *w = weft_load(NULL);
    void *hA, *hA2, *hB;
    void *stubA, *globalA;
    int before;

    if (w == NULL) {
        failf("unrelated_close weft_load failed");
        return 0;
    }
    hA = weft_dlopen(w, "/mock/A.so", RTLD_NOW | RTLD_GLOBAL);
    hB = weft_dlopen(w, "/mock/B.so", RTLD_NOW);
    if (hA == NULL || hB == NULL) {
        failf("unrelated_close dlopen failed");
        goto done;
    }
    stubA = weft_dlsym_with_signature(w, hA, "alpha", "iFi");
    globalA = weft_dlsym_with_signature(w, RTLD_DEFAULT, "alpha", "iFi");
    if (stubA == NULL || globalA == NULL) {
        failf("unrelated_close resolve A failed");
        goto done;
    }
    if (!expect_stub(stubA, "unrelated pre") ||
        !expect_stub(globalA, "unrelated global pre"))
        goto done;

    CHECK(weft_dlclose(w, hB) == WEFT_OK, "unrelated_close close B failed");
    if (!expect_stub(stubA, "unrelated post B") ||
        !expect_stub(globalA, "unrelated globals post B"))
        goto done;

    hA2 = weft_dlopen(w, "/mock/A.so", RTLD_NOW);
    CHECK(hA2 != NULL && hA2 == hA, "nonfinal close reopen handle mismatch");
    CHECK(weft_dlclose(w, hA2) == WEFT_OK, "nonfinal close A ref2 failed");
    if (!expect_stub(stubA, "nonfinal ref1"))
        goto done;
    before = g_ctrl.call_calls();
    CHECK(call_stub_sig(stubA, "iFi") == 123 &&
              g_ctrl.call_calls() == before + 1,
          "nonfinal close A stub wrong");
    CHECK(weft_dlclose(w, hA) == WEFT_OK, "nonfinal close A final failed");
    CHECK(g_ctrl.refs(hA) == 0 && g_ctrl.refs(hB) == 0,
          "unrelated_close refs A=%d B=%d expected 0/0",
          g_ctrl.refs(hA), g_ctrl.refs(hB));
    CHECK(weft_unload(w) == WEFT_OK, "unrelated_close unload failed");
    return atomic_load(&g_failures) == 0;

done:
    (void)weft_dlclose(w, hA);
    (void)weft_dlclose(w, hB);
    (void)weft_unload(w);
    return 0;
}

static int test_ifunc_linkmap_failure_rollback(void)
{
    weft_ctx *w = weft_load(NULL);
    void *hA, *hC;
    void *stubC;
    int before;

    if (w == NULL) {
        failf("linkmap rollback weft_load failed");
        return 0;
    }
    hC = weft_dlopen(w, "/mock/C.so", RTLD_NOW);
    if (hC == NULL) {
        failf("linkmap rollback dlopen C failed");
        (void)weft_unload(w);
        return 0;
    }
    stubC = weft_dlsym_with_signature(w, hC, "gamma", "iFi");
    if (stubC == NULL || !expect_stub(stubC, "linkmap rollback baseline")) {
        failf("linkmap rollback baseline stub failed");
        (void)weft_dlclose(w, hC);
        (void)weft_unload(w);
        return 0;
    }
    g_ctrl.set_fail_linkmap(1);
    hA = weft_dlopen(w, "/mock/A.so", RTLD_NOW);
    g_ctrl.set_fail_linkmap(0);
    CHECK(hA == NULL, "linkmap rollback expected dlopen A failure");
    CHECK(g_ctrl.refs(g_ctrl.handle_a()) == 0,
          "linkmap rollback left A refs=%d expected 0",
          g_ctrl.refs(g_ctrl.handle_a()));
    before = g_ctrl.call_calls();
    CHECK(call_stub_sig(stubC, "iFi") == 123 &&
              g_ctrl.call_calls() == before + 1,
          "linkmap rollback disturbed unrelated stub C");

    hA = weft_dlopen(w, "/mock/A.so", RTLD_NOW);
    CHECK(hA != NULL, "linkmap rollback retry dlopen A failed: %s",
          weft_dlerror(w) ? weft_dlerror(w) : "(null)");
    if (hA != NULL)
        CHECK(weft_dlclose(w, hA) == WEFT_OK,
              "linkmap rollback close retry A failed");
    CHECK(weft_dlclose(w, hC) == WEFT_OK, "linkmap rollback close C failed");
    CHECK(g_ctrl.refs(g_ctrl.handle_a()) == 0 &&
              g_ctrl.refs(g_ctrl.handle_c()) == 0,
          "linkmap rollback final refs A=%d C=%d expected 0/0",
          g_ctrl.refs(g_ctrl.handle_a()), g_ctrl.refs(g_ctrl.handle_c()));
    CHECK(weft_unload(w) == WEFT_OK, "linkmap rollback unload failed");
    return atomic_load(&g_failures) == 0;
}

static int test_ifunc_call_failure_rollback(void)
{
    const char *guest = getenv("WEFT_LOADER_IFUNC_GUEST");
    weft_ctx *w;
    void *hA, *hC;
    void *stubC;
    char err[512];
    int before;

    if (guest == NULL || guest[0] == '\0') {
        failf("resolver-call rollback missing IFUNC guest fixture");
        return 0;
    }
    w = weft_load(NULL);
    if (w == NULL) {
        failf("resolver-call rollback weft_load failed");
        return 0;
    }
    hC = weft_dlopen(w, "/mock/C.so", RTLD_NOW);
    if (hC == NULL) {
        failf("resolver-call rollback dlopen C failed");
        (void)weft_unload(w);
        return 0;
    }
    stubC = weft_dlsym_with_signature(w, hC, "gamma", "iFi");
    if (stubC == NULL ||
        !expect_stub(stubC, "resolver-call rollback baseline")) {
        failf("resolver-call rollback baseline stub failed");
        (void)weft_dlclose(w, hC);
        (void)weft_unload(w);
        return 0;
    }

    before = g_ctrl.call_calls();
    g_ctrl.set_call_fail(1);
    g_ctrl.set_ifunc_guest(guest);
    hA = weft_dlopen(w, "/mock/A.so", RTLD_NOW);
    {
        const char *dlerr = weft_dlerror(w);
        snprintf(err, sizeof(err), "%s", dlerr ? dlerr : "");
    }
    g_ctrl.set_ifunc_guest(NULL);
    g_ctrl.set_call_fail(0);

    CHECK(hA == NULL, "resolver-call rollback expected dlopen A failure");
    CHECK(strstr(err, "IFUNC") != NULL,
          "resolver-call rollback missing IFUNC fixup diagnostic: %s", err);
    CHECK(strstr(err, "rollback failed") == NULL,
          "resolver-call rollback unexpectedly failed rollback: %s", err);
    CHECK(g_ctrl.call_calls() == before + 1,
          "resolver-call rollback call_calls delta=%d expected=1",
          g_ctrl.call_calls() - before);
    CHECK(g_ctrl.refs(g_ctrl.handle_a()) == 0,
          "resolver-call rollback left A refs=%d expected 0",
          g_ctrl.refs(g_ctrl.handle_a()));
    before = g_ctrl.call_calls();
    CHECK(call_stub_sig(stubC, "iFi") == 123 &&
              g_ctrl.call_calls() == before + 1,
          "resolver-call rollback disturbed unrelated stub C");

    hA = weft_dlopen(w, "/mock/A.so", RTLD_NOW);
    CHECK(hA != NULL, "resolver-call rollback retry dlopen A failed: %s",
          weft_dlerror(w) ? weft_dlerror(w) : "(null)");
    if (hA != NULL)
        CHECK(weft_dlclose(w, hA) == WEFT_OK,
              "resolver-call rollback close retry A failed");
    CHECK(weft_dlclose(w, hC) == WEFT_OK,
          "resolver-call rollback close C failed");
    CHECK(g_ctrl.refs(g_ctrl.handle_a()) == 0 &&
              g_ctrl.refs(g_ctrl.handle_c()) == 0,
          "resolver-call rollback final refs A=%d C=%d expected 0/0",
          g_ctrl.refs(g_ctrl.handle_a()), g_ctrl.refs(g_ctrl.handle_c()));
    CHECK(weft_unload(w) == WEFT_OK,
          "resolver-call rollback unload failed");
    return atomic_load(&g_failures) == 0;
}

typedef struct mock_worker_arg {
    weft_ctx *w;
    int id;
    long iterations;
    atomic_llong *ops;
} mock_worker_arg;

static void *mock_worker(void *opaque)
{
    mock_worker_arg *a = (mock_worker_arg *)opaque;
    char path[64];
    char sym[64];

    snprintf(path, sizeof(path), "/mock/T%d.so", a->id);
    snprintf(sym, sizeof(sym), "sym_t%d", a->id);
    for (long i = 0; i < a->iterations; i++) {
        static const char *const sigs[] = {"iFi", "iFii"};
        void *h = weft_dlopen(a->w, path, RTLD_NOW);
        void *stub;
        const char *sig = sigs[(unsigned)(a->id + i) % 2u];
        if (h == NULL) {
            failf("worker %d iter %ld dlopen failed: %s", a->id, i,
                  weft_dlerror(a->w) ? weft_dlerror(a->w) : "(null)");
            return NULL;
        }
        stub = weft_dlsym_with_signature(a->w, h, sym, sig);
        if (stub == NULL) {
            failf("worker %d iter %ld dlsym_with_signature failed: %s", a->id,
                  i, weft_dlerror(a->w) ? weft_dlerror(a->w) : "(null)");
            (void)weft_dlclose(a->w, h);
            return NULL;
        }
        if (!expect_stub_sig(stub, sig, "concurrent")) {
            (void)weft_dlclose(a->w, h);
            return NULL;
        }
        if (weft_dlclose(a->w, h) != WEFT_OK) {
            failf("worker %d iter %ld dlclose failed: %s", a->id, i,
                  weft_dlerror(a->w) ? weft_dlerror(a->w) : "(null)");
            return NULL;
        }
        atomic_fetch_add_explicit(a->ops, 1, memory_order_relaxed);
    }
    return NULL;
}

static int test_concurrent_distinct_libraries(void)
{
    weft_ctx *w = weft_load(NULL);
    pthread_t th[MOCK_WORKERS];
    mock_worker_arg args[MOCK_WORKERS];
    atomic_llong ops;
    long iters = stress_iters(60);

    if (w == NULL) {
        failf("concurrent weft_load failed");
        return 0;
    }
    atomic_init(&ops, 0);
    for (int i = 0; i < MOCK_WORKERS; i++) {
        args[i].w = w;
        args[i].id = i;
        args[i].iterations = iters;
        args[i].ops = &ops;
        if (pthread_create(&th[i], NULL, mock_worker, &args[i]) != 0) {
            failf("concurrent pthread_create %d failed", i);
            for (int j = 0; j < i; j++)
                pthread_join(th[j], NULL);
            (void)weft_unload(w);
            return 0;
        }
    }
    for (int i = 0; i < MOCK_WORKERS; i++)
        pthread_join(th[i], NULL);
    CHECK(atomic_load(&ops) == (long long)iters * MOCK_WORKERS,
          "concurrent ops=%lld expected=%lld",
          (long long)atomic_load(&ops),
          (long long)(iters * MOCK_WORKERS));
    for (int i = 0; i < MOCK_WORKERS; i++) {
        CHECK(g_ctrl.refs(g_ctrl.handle_t(i)) == 0,
              "concurrent T%d refs=%d expected 0", i,
              g_ctrl.refs(g_ctrl.handle_t(i)));
    }
    CHECK(weft_unload(w) == WEFT_OK, "concurrent unload failed");
    return atomic_load(&g_failures) == 0;
}

static int run_child(void)
{
    alarm(90);
    atomic_init(&g_failures, 0);
    if (ctrl_open() != 0) {
        fprintf(stderr,
                "[FAIL] stress.loader.mock_lifecycle: mock engine controls "
                "unavailable\n");
        return 1;
    }
    g_ctrl.reset();
    test_legal_cycles();
    test_close_failure_stub_retention();
    test_unrelated_and_nonfinal_close();
    test_ifunc_linkmap_failure_rollback();
    test_ifunc_call_failure_rollback();
    test_concurrent_distinct_libraries();
    int failed = atomic_load(&g_failures);
    dlclose(g_ctrl.lib);
    if (failed != 0) {
        fprintf(stderr,
                "[FAIL] stress.loader.mock_lifecycle: %d failure(s)\n", failed);
        return 1;
    }
    printf("[PASS] stress.loader.mock_lifecycle: legal cycles, close-failure "
           "stub retention, unrelated/non-final close, LINKMAP and resolver-"
           "call fixup rollback and concurrent distinct-library lifecycle\n");
    fflush(stdout);
    return 0;
}

static int run_parent(void)
{
    char tmpdir[512];
    char src[1200];
    char so[1200];
    char bin[1200];
    char ifunc_src[1200];
    char ifunc_so[1200];
    char cmd[4096];
    const char *root = mock_repo_root();
    pid_t pid;
    int status = 0;

    if (!mock_make_tmpdir("weft_loader_mock", tmpdir, sizeof(tmpdir))) {
        fprintf(stderr,
                "[FAIL] stress.loader.mock_lifecycle: tmpdir creation failed\n");
        return 1;
    }
    snprintf(src, sizeof(src),
             "%s/tests/stress/loader/loader_mock_engine.c", root);
    snprintf(so, sizeof(so), "%s/libweft-engine.so", tmpdir);
    snprintf(bin, sizeof(bin), "%s/stress_mock_lifecycle_child", tmpdir);
    snprintf(ifunc_src, sizeof(ifunc_src),
             "%s/tests/initial/suites/loader/guest_rollback_ifunc.c", root);
    snprintf(ifunc_so, sizeof(ifunc_so), "%s/libifunc_guest.so", tmpdir);
    snprintf(cmd, sizeof(cmd), "sh '%s/tests/initial/build_guest.sh' '%s' '%s'",
             root, ifunc_src, ifunc_so);
    if (mock_compile_shared(src, so, "") != 0 ||
        mock_copy_file("/proc/self/exe", bin) != 0 ||
        chmod(bin, 0755) != 0 || system(cmd) != 0) {
        fprintf(stderr,
                "[FAIL] stress.loader.mock_lifecycle: mock engine/layout "
                "setup failed\n");
        mock_remove_tree(tmpdir);
        return 1;
    }
    fflush(NULL);
    pid = fork();
    if (pid == 0) {
        setenv("WEFT_LOADER_MOCK_DIR", tmpdir, 1);
        setenv("WEFT_LOADER_IFUNC_GUEST", ifunc_so, 1);
        execl(bin, bin, (char *)NULL);
        _exit(127);
    }
    if (pid < 0) {
        mock_remove_tree(tmpdir);
        return 1;
    }
    status = mock_wait_child(pid, 120000);
    mock_remove_tree(tmpdir);
    if (status == -2) {
        fprintf(stderr,
                "[FAIL] stress.loader.mock_lifecycle: child timed out\n");
        return 1;
    }
    if (!mock_status_ok(status)) {
        if (status >= 0 && WIFSIGNALED(status))
            fprintf(stderr,
                    "[FAIL] stress.loader.mock_lifecycle: child signal %d\n",
                    WTERMSIG(status));
        return 1;
    }
    return 0;
}

int main(void)
{
    if (getenv("WEFT_LOADER_MOCK_DIR") != NULL)
        return run_child();
    return run_parent();
}
