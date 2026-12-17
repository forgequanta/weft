/*
 * loader_runner.c -- host-side contract tests for the Weft loader initial
 * suite (task 5.2, red until the loader is implemented).
 *
 * The runner links against $WEFT_BUILD_DIR/libweft.so and isolates each case in
 * a forked child (unless --no-fork / WEFT_NO_FORK=1 is given). Guest fixture
 * .so files are compiled by run.sh and located through the
 * WEFT_LOADER_FIXTURE_DIR environment variable.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <link.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "common.h"
#include "weft.h"

#ifndef WEFT_HAVE_IFUNC
#define WEFT_HAVE_IFUNC 0
#endif
#ifndef WEFT_HAVE_SYMBOL_VERSION
#define WEFT_HAVE_SYMBOL_VERSION 0
#endif
#ifndef WEFT_HAVE_VERSION_MISSING_FIXTURE
#define WEFT_HAVE_VERSION_MISSING_FIXTURE 0
#endif
#ifndef WEFT_HAVE_TLS_LE
#define WEFT_HAVE_TLS_LE 0
#endif

static const char *g_fixture_dir = NULL;

static int fixture_path(char *buf, size_t cap, const char *name)
{
    int n;
    if (g_fixture_dir == NULL || g_fixture_dir[0] == '\0') {
        return -1;
    }
    n = snprintf(buf, cap, "%s/%s", g_fixture_dir, name);
    return (n > 0 && (size_t)n < cap) ? 0 : -1;
}

static int event_log_begin(char *path, size_t cap)
{
    const char *tmp = getenv("TMPDIR");
    int fd;
    int n;
    if (tmp == NULL || tmp[0] == '\0') {
        tmp = "/tmp";
    }
    n = snprintf(path, cap, "%s/weft-loader-evt-XXXXXX", tmp);
    if (n <= 0 || (size_t)n >= cap) {
        return -1;
    }
    fd = mkstemp(path);
    if (fd < 0) {
        return -1;
    }
    close(fd);
    if (setenv("WEFT_LOADER_EVENT_LOG", path, 1) != 0) {
        unlink(path);
        return -1;
    }
    return 0;
}

static void event_log_end(const char *path)
{
    if (path != NULL && path[0] != '\0') {
        unlink(path);
    }
    unsetenv("WEFT_LOADER_EVENT_LOG");
}

static int event_log_read(const char *path, char *buf, size_t cap)
{
    FILE *f;
    size_t n;
    if (cap == 0) {
        return -1;
    }
    buf[0] = '\0';
    f = fopen(path, "rb");
    if (f == NULL) {
        return -1;
    }
    n = fread(buf, 1, cap - 1, f);
    buf[n] = '\0';
    fclose(f);
    return (int)n;
}

static weft_ctx *make_ctx(void)
{
    weft_ctx *w = weft_load(NULL);
    if (w == NULL) {
        TEST_FAIL("weft_load", "weft_load(NULL) returned NULL");
    }
    return w;
}

static void *must_sym(weft_ctx *w, void *h, const char *name, const char *sig)
{
    void *p = weft_dlsym_with_signature(w, h, name, sig);
    if (p == NULL) {
        const char *err = weft_dlerror(w);
        TEST_FAIL("weft_dlsym_with_signature", "symbol %s (%s) not found: %s",
                  name, sig, err ? err : "(null)");
    }
    return p;
}

typedef int (*fn_v)(void);
typedef int (*fn_i)(int);

static int call_i0(weft_ctx *w, void *h, const char *name)
{
    fn_v f = (fn_v)(uintptr_t)must_sym(w, h, name, "iFv");
    return f != NULL ? f() : -0x7fffffff;
}

static int call_i1(weft_ctx *w, void *h, const char *name, int arg)
{
    fn_i f = (fn_i)(uintptr_t)must_sym(w, h, name, "iFi");
    return f != NULL ? f(arg) : -0x7fffffff;
}

/* ------------------------------------------------------------------ */
/* Cases                                                              */
/* ------------------------------------------------------------------ */

static int case_ctor_dtor_order_unload(void)
{
    char evt[512];
    weft_ctx *w;
    void *h;
    char path[512];
    char logbuf[256];
    int before = weft_test_failures;

    if (event_log_begin(evt, sizeof(evt)) != 0) {
        TEST_FAIL("loader.ctor_dtor", "cannot create event log");
        return 1;
    }
    w = make_ctx();
    if (w == NULL) {
        event_log_end(evt);
        return 1;
    }
    if (fixture_path(path, sizeof(path), "libguest_dep.so") != 0) {
        TEST_FAIL("loader.ctor_dtor", "fixture dir not set");
        weft_unload(w);
        event_log_end(evt);
        return 1;
    }
    h = weft_dlopen(w, path, RTLD_NOW);
    ASSERT_NOT_NULL(h, "loader.ctor_dtor.dlopen");
    if (h != NULL) {
        ASSERT_EQ(call_i0(w, h, "dep_call_b"), 42, "loader.ctor_dtor.call");
        if (event_log_read(evt, logbuf, sizeof(logbuf)) >= 0) {
            ASSERT_STREQ(logbuf, "BA", "loader.ctor_dtor.ctor_order");
        }
        ASSERT_EQ(weft_dlclose(w, h), 0, "loader.ctor_dtor.dlclose");
        if (event_log_read(evt, logbuf, sizeof(logbuf)) >= 0) {
            size_t len = strlen(logbuf);
            ASSERT_TRUE(strncmp(logbuf, "BA", 2) == 0,
                        "loader.ctor_dtor.log_prefix");
            ASSERT_TRUE(strchr(logbuf, 'X') != NULL,
                        "loader.ctor_dtor.atexit_ran");
            ASSERT_TRUE(len >= 2 && strcmp(logbuf + len - 2, "ab") == 0,
                        "loader.ctor_dtor.dtor_order_ab");
        } else {
            TEST_FAIL("loader.ctor_dtor.log", "event log missing");
        }

        /* Reload after unload: constructor must run again. */
        h = weft_dlopen(w, path, RTLD_NOW);
        ASSERT_NOT_NULL(h, "loader.ctor_dtor.reload");
        if (h != NULL) {
            ASSERT_EQ(call_i0(w, h, "dep_call_b"), 42, "loader.ctor_dtor.reload_call");
            ASSERT_EQ(call_i0(w, h, "dep_get_ctor_count"), 1,
                      "loader.ctor_dtor.reload_ctor_count");
            weft_dlclose(w, h);
        }
    }
    weft_unload(w);
    event_log_end(evt);
    return weft_test_failures == before ? 0 : 1;
}

static int case_refcount(void)
{
    char evt[512];
    weft_ctx *w;
    void *h;
    void *h2;
    char path[512];
    char logbuf[256];
    int before = weft_test_failures;

    if (event_log_begin(evt, sizeof(evt)) != 0) {
        TEST_FAIL("loader.refcount", "cannot create event log");
        return 1;
    }
    w = make_ctx();
    if (w == NULL) {
        event_log_end(evt);
        return 1;
    }
    if (fixture_path(path, sizeof(path), "libguest_dep.so") != 0) {
        TEST_FAIL("loader.refcount", "fixture dir not set");
        weft_unload(w);
        event_log_end(evt);
        return 1;
    }

    h = weft_dlopen(w, path, RTLD_NOW);
    ASSERT_NOT_NULL(h, "loader.refcount.open1");
    h2 = weft_dlopen(w, path, RTLD_NOW);
    ASSERT_NOT_NULL(h2, "loader.refcount.open2");
    if (h != NULL && h2 != NULL) {
        ASSERT_EQ(call_i0(w, h, "dep_call_b"), 42, "loader.refcount.call1");
        ASSERT_EQ(weft_dlclose(w, h), 0, "loader.refcount.close1");
        /* Still loaded after one reference release. */
        ASSERT_EQ(call_i0(w, h2, "dep_call_b"), 42, "loader.refcount.call_after_one_close");
        if (event_log_read(evt, logbuf, sizeof(logbuf)) >= 0) {
            ASSERT_STREQ(logbuf, "BA", "loader.refcount.no_dtor_after_one_close");
        }
        ASSERT_EQ(weft_dlclose(w, h2), 0, "loader.refcount.close2");
        if (event_log_read(evt, logbuf, sizeof(logbuf)) >= 0) {
            size_t len = strlen(logbuf);
            ASSERT_TRUE(len >= 2 && strcmp(logbuf + len - 2, "ab") == 0,
                        "loader.refcount.dtor_after_last_close");
        }
    }
    weft_unload(w);
    event_log_end(evt);
    return weft_test_failures == before ? 0 : 1;
}

static int case_runpath_origin(void)
{
    weft_ctx *w;
    void *h;
    char path[512];
    int before = weft_test_failures;

    if (fixture_path(path, sizeof(path), "libguest_dep_runpath.so") != 0) {
        TEST_FAIL("loader.runpath_origin", "fixture dir not set");
        return 1;
    }
    if (access(path, R_OK) != 0) {
        printf("[SKIP] loader.runpath_origin: fixture %s not built\n", path);
        return 0;
    }
    w = make_ctx();
    if (w == NULL) {
        return 1;
    }
    h = weft_dlopen(w, path, RTLD_NOW);
    ASSERT_NOT_NULL(h, "loader.runpath_origin.dlopen");
    if (h != NULL) {
        ASSERT_EQ(call_i0(w, h, "dep_call_b"), 42, "loader.runpath_origin.call_b");
        weft_dlclose(w, h);
    }
    weft_unload(w);
    return weft_test_failures == before ? 0 : 1;
}

static int case_flags_lazy_local_deepbind(void)
{
    weft_ctx *w;
    void *h;
    char path[512];
    int before = weft_test_failures;

    if (fixture_path(path, sizeof(path), "libguest_dep.so") != 0) {
        TEST_FAIL("loader.flags", "fixture dir not set");
        return 1;
    }
    w = make_ctx();
    if (w == NULL) {
        return 1;
    }

    h = weft_dlopen(w, path, RTLD_LAZY | RTLD_LOCAL);
    ASSERT_NOT_NULL(h, "loader.flags.open_lazy_local");
    if (h != NULL) {
        ASSERT_EQ(call_i0(w, h, "dep_call_b"), 42, "loader.flags.lazy_local_call");
        /* RTLD_LOCAL symbols must not be visible through RTLD_DEFAULT. */
        if (weft_dlsym(w, RTLD_DEFAULT, "dep_call_b") != NULL) {
            TEST_FAIL("loader.flags.local_not_global",
                      "RTLD_LOCAL symbol visible via RTLD_DEFAULT");
        }
        ASSERT_EQ(weft_dlclose(w, h), 0, "loader.flags.close_lazy_local");
    }

    h = weft_dlopen(w, path, RTLD_NOW | RTLD_GLOBAL);
    ASSERT_NOT_NULL(h, "loader.flags.open_now_global");
    if (h != NULL) {
        void *gs = weft_dlsym(w, RTLD_DEFAULT, "dep_call_b");
        ASSERT_NOT_NULL(gs, "loader.flags.global_visible");
        if (gs != NULL) {
            fn_v f = (fn_v)(uintptr_t)weft_dlsym_with_signature(w, RTLD_DEFAULT,
                                                              "dep_call_b", "iFv");
            ASSERT_NOT_NULL(f, "loader.flags.global_signature_stub");
            if (f != NULL) {
                ASSERT_EQ(f(), 42, "loader.flags.global_call");
            }
        }
        weft_dlclose(w, h);
    }

    h = weft_dlopen(w, path, RTLD_NOW | RTLD_DEEPBIND);
    ASSERT_NOT_NULL(h, "loader.flags.open_deepbind");
    if (h != NULL) {
        ASSERT_EQ(call_i0(w, h, "dep_call_b"), 42, "loader.flags.deepbind_call");
        weft_dlclose(w, h);
    }
    weft_unload(w);
    return weft_test_failures == before ? 0 : 1;
}

static int case_noload_nodelete(void)
{
    char evt[512];
    weft_ctx *w;
    void *h;
    void *h2;
    void *h3;
    char path[512];
    char logbuf[256];
    int before = weft_test_failures;

    if (event_log_begin(evt, sizeof(evt)) != 0) {
        TEST_FAIL("loader.nodelete", "cannot create event log");
        return 1;
    }
    if (fixture_path(path, sizeof(path), "libguest_dep.so") != 0) {
        TEST_FAIL("loader.nodelete", "fixture dir not set");
        event_log_end(evt);
        return 1;
    }
    w = make_ctx();
    if (w == NULL) {
        event_log_end(evt);
        return 1;
    }

    /* RTLD_NOLOAD on a library that is not loaded must fail with dlerror. */
    errno = 0;
    h = weft_dlopen(w, path, RTLD_NOW | RTLD_NOLOAD);
    ASSERT_NULL(h, "loader.noload_not_loaded_returns_null");
    if (h == NULL) {
        const char *err = weft_dlerror(w);
        ASSERT_NOT_NULL(err, "loader.noload_error_set");
        ASSERT_TRUE(err != NULL && err[0] != '\0', "loader.noload_error_nonempty");
    }

    h = weft_dlopen(w, path, RTLD_NOW | RTLD_NODELETE);
    ASSERT_NOT_NULL(h, "loader.nodelete.open");
    if (h != NULL) {
        ASSERT_EQ(call_i0(w, h, "dep_call_b"), 42, "loader.nodelete.call");
        ASSERT_EQ(weft_dlclose(w, h), 0, "loader.nodelete.close");
        if (event_log_read(evt, logbuf, sizeof(logbuf)) >= 0) {
            ASSERT_STREQ(logbuf, "BA", "loader.nodelete.no_dtor_on_close");
        }
        h2 = weft_dlopen(w, path, RTLD_NOW | RTLD_NOLOAD);
        ASSERT_NOT_NULL(h2, "loader.nodelete.noload_after_close");
        if (h2 != NULL) {
            ASSERT_EQ(call_i0(w, h2, "dep_call_b"), 42,
                      "loader.nodelete.symbol_after_close");
            /* Even another dlclose must leave a NODELETE library mapped. */
            ASSERT_EQ(weft_dlclose(w, h2), 0, "loader.nodelete.close2");
            h3 = weft_dlopen(w, path, RTLD_NOW | RTLD_NOLOAD);
            ASSERT_NOT_NULL(h3, "loader.nodelete.still_present");
            if (h3 != NULL) {
                ASSERT_EQ(call_i0(w, h3, "dep_call_b"), 42,
                          "loader.nodelete.call_after_second_close");
            }
        }
    }
    weft_unload(w);
    event_log_end(evt);
    return weft_test_failures == before ? 0 : 1;
}

static int case_errors_dlinfo(void)
{
    weft_ctx *w;
    void *h;
    void *bad;
    char path[512];
    struct link_map *lm = NULL;
    const char *err;
    int before = weft_test_failures;

    w = make_ctx();
    if (w == NULL) {
        return 1;
    }

    /* Missing library path. */
    h = weft_dlopen(w, "/nonexistent/weft-loader-does-not-exist.so", RTLD_NOW);
    ASSERT_NULL(h, "loader.errors.missing_lib_null");
    err = weft_dlerror(w);
    ASSERT_TRUE(err != NULL && err[0] != '\0', "loader.errors.missing_lib_error");

    if (fixture_path(path, sizeof(path), "libguest_dep.so") != 0) {
        TEST_FAIL("loader.errors", "fixture dir not set");
        weft_unload(w);
        return 1;
    }
    h = weft_dlopen(w, path, RTLD_NOW);
    ASSERT_NOT_NULL(h, "loader.errors.open");
    if (h == NULL) {
        weft_unload(w);
        return 1;
    }

    /* Missing symbol must return NULL and set a readable error. */
    bad = weft_dlsym_with_signature(w, h, "no_such_symbol_weft_loader", "iFv");
    ASSERT_NULL(bad, "loader.errors.missing_symbol_null");
    err = weft_dlerror(w);
    ASSERT_TRUE(err != NULL && err[0] != '\0', "loader.errors.missing_symbol_error");
    ASSERT_TRUE(err != NULL && strstr(err, "no_such_symbol_weft_loader") != NULL,
                "loader.errors.missing_symbol_names_symbol");

    /* RTLD_DI_LINKMAP supported. */
    lm = NULL;
    ASSERT_EQ(weft_dlinfo(w, h, RTLD_DI_LINKMAP, &lm), 0,
              "loader.errors.dlinfo_linkmap_rc");
    ASSERT_NOT_NULL(lm, "loader.errors.dlinfo_linkmap_result");

    /* Unsupported dlinfo request must return a clear error. */
#ifdef RTLD_DI_SERINFO
    {
        int dummy = 0;
        ASSERT_NE(weft_dlinfo(w, h, RTLD_DI_SERINFO, &dummy), 0,
                  "loader.errors.dlinfo_unsupported");
    }
#else
    {
        int dummy = 0;
        ASSERT_NE(weft_dlinfo(w, h, 0x7fff, &dummy), 0,
                  "loader.errors.dlinfo_unsupported");
    }
#endif

    /* Forged handle. */
    ASSERT_NE(weft_dlclose(w, (void *)(uintptr_t)0x12345), 0,
              "loader.errors.forged_dlclose");
    ASSERT_NE(weft_dlinfo(w, (void *)(uintptr_t)0x12345, RTLD_DI_LINKMAP, &lm), 0,
              "loader.errors.forged_dlinfo");

    ASSERT_EQ(weft_dlclose(w, h), 0, "loader.errors.close");
    /* Closing an already-closed handle must report an error, not crash. */
    ASSERT_NE(weft_dlclose(w, h), 0, "loader.errors.double_close");
    weft_unload(w);
    return weft_test_failures == before ? 0 : 1;
}

struct tls_thread_arg {
    weft_ctx *w;
    void *h;
    int failures;
};

static void *tls_worker(void *opaque)
{
    struct tls_thread_arg *a = (struct tls_thread_arg *)opaque;
    int before = weft_test_failures;
    /* Fresh thread must see static TLS initial values. */
    ASSERT_EQ(call_i0(a->w, a->h, "dep_tls_get_gd"), 100, "loader.tls.thread_init_gd");
    ASSERT_EQ(call_i0(a->w, a->h, "dep_tls_get_ld"), 200, "loader.tls.thread_init_ld");
    ASSERT_EQ(call_i0(a->w, a->h, "dep_tls_get_ie"), 300, "loader.tls.thread_init_ie");
    ASSERT_EQ(call_i0(a->w, a->h, "dep_get_b_tls"), 9, "loader.tls.thread_init_b");

    ASSERT_EQ(call_i1(a->w, a->h, "dep_tls_swap_gd", 111), 100,
              "loader.tls.thread_swap_gd");
    ASSERT_EQ(call_i1(a->w, a->h, "dep_tls_swap_ld", 222), 200,
              "loader.tls.thread_swap_ld");
    ASSERT_EQ(call_i1(a->w, a->h, "dep_tls_swap_ie", 333), 300,
              "loader.tls.thread_swap_ie");
    ASSERT_EQ(call_i1(a->w, a->h, "dep_swap_b_tls", 444), 9,
              "loader.tls.thread_swap_b");
#if WEFT_HAVE_TLS_LE
    ASSERT_EQ(call_i0(a->w, a->h, "dep_tls_get_le"), 400, "loader.tls.thread_init_le");
    ASSERT_EQ(call_i1(a->w, a->h, "dep_tls_swap_le", 444), 400,
              "loader.tls.thread_swap_le");
#endif
    ASSERT_EQ(call_i0(a->w, a->h, "dep_tls_get_gd"), 111, "loader.tls.thread_gd_new");
    ASSERT_EQ(call_i0(a->w, a->h, "dep_tls_get_ld"), 222, "loader.tls.thread_ld_new");
    ASSERT_EQ(call_i0(a->w, a->h, "dep_tls_get_ie"), 333, "loader.tls.thread_ie_new");
    ASSERT_EQ(call_i0(a->w, a->h, "dep_get_b_tls"), 444, "loader.tls.thread_b_new");
    a->failures = weft_test_failures == before ? 0 : 1;
    return NULL;
}

static int case_tls_models(void)
{
    weft_ctx *w;
    void *h;
    char path[512];
    pthread_t th;
    struct tls_thread_arg arg;
    int before = weft_test_failures;

    if (fixture_path(path, sizeof(path), "libguest_dep.so") != 0) {
        TEST_FAIL("loader.tls", "fixture dir not set");
        return 1;
    }
    w = make_ctx();
    if (w == NULL) {
        return 1;
    }
    h = weft_dlopen(w, path, RTLD_NOW);
    ASSERT_NOT_NULL(h, "loader.tls.dlopen");
    if (h == NULL) {
        weft_unload(w);
        return 1;
    }

    ASSERT_EQ(call_i0(w, h, "dep_tls_get_gd"), 100, "loader.tls.main_init_gd");
    ASSERT_EQ(call_i0(w, h, "dep_tls_get_ld"), 200, "loader.tls.main_init_ld");
    ASSERT_EQ(call_i0(w, h, "dep_tls_get_ie"), 300, "loader.tls.main_init_ie");
    ASSERT_EQ(call_i0(w, h, "dep_get_b_tls"), 9, "loader.tls.main_init_b");
#if WEFT_HAVE_TLS_LE
    ASSERT_EQ(call_i0(w, h, "dep_tls_get_le"), 400, "loader.tls.main_init_le");
#else
    printf("[SKIP] loader.tls.local_exec: toolchain cannot emit local-exec TLS in a DSO\n");
#endif

    ASSERT_EQ(call_i1(w, h, "dep_tls_swap_gd", 11), 100, "loader.tls.main_swap_gd");
    ASSERT_EQ(call_i1(w, h, "dep_tls_swap_ld", 22), 200, "loader.tls.main_swap_ld");
    ASSERT_EQ(call_i1(w, h, "dep_tls_swap_ie", 33), 300, "loader.tls.main_swap_ie");
    ASSERT_EQ(call_i1(w, h, "dep_swap_b_tls", 44), 9, "loader.tls.main_swap_b");

    arg.w = w;
    arg.h = h;
    arg.failures = 1;
    if (pthread_create(&th, NULL, tls_worker, &arg) != 0) {
        TEST_FAIL("loader.tls.pthread_create", "pthread_create failed");
    } else {
        pthread_join(th, NULL);
        ASSERT_EQ(arg.failures, 0, "loader.tls.worker");
    }

    /* Main thread values must be unaffected by the worker thread. */
    ASSERT_EQ(call_i0(w, h, "dep_tls_get_gd"), 11, "loader.tls.main_kept_gd");
    ASSERT_EQ(call_i0(w, h, "dep_tls_get_ld"), 22, "loader.tls.main_kept_ld");
    ASSERT_EQ(call_i0(w, h, "dep_tls_get_ie"), 33, "loader.tls.main_kept_ie");
    ASSERT_EQ(call_i0(w, h, "dep_get_b_tls"), 44, "loader.tls.main_kept_b");

    weft_dlclose(w, h);
    weft_unload(w);
    return weft_test_failures == before ? 0 : 1;
}

static int case_symbol_version_missing(void)
{
    weft_ctx *w;
    void *h;
    char path[512];
    const char *err;
    int before = weft_test_failures;

#if !WEFT_HAVE_SYMBOL_VERSION
    printf("[SKIP] loader.symbol_version_missing: toolchain lacks symbol versioning\n");
    (void)w; (void)h; (void)path; (void)err;
    return 0;
#elif !WEFT_HAVE_VERSION_MISSING_FIXTURE
    printf("[SKIP] loader.symbol_version_missing: missing-version fixture unavailable\n");
    (void)w; (void)h; (void)path; (void)err;
    return 0;
#else
    if (fixture_path(path, sizeof(path), "libguest_ver_missing.so") != 0) {
        TEST_FAIL("loader.symbol_version_missing", "fixture dir not set");
        return 1;
    }
    w = make_ctx();
    if (w == NULL) {
        return 1;
    }
    h = weft_dlopen(w, path, RTLD_NOW);
    ASSERT_NULL(h, "loader.symbol_version_missing.returns_null");
    err = weft_dlerror(w);
    ASSERT_TRUE(err != NULL && err[0] != '\0',
                "loader.symbol_version_missing.error_nonempty");
    ASSERT_TRUE(err != NULL &&
                (strstr(err, "WEFT_2.0") != NULL ||
                 strstr(err, "version") != NULL ||
                 strstr(err, "dep_b_versioned") != NULL),
                "loader.symbol_version_missing.error_mentions_version");
    weft_unload(w);
    return weft_test_failures == before ? 0 : 1;
#endif
}

/* The load_dep_chain case is separate because it needs the event log path. */
static int case_load_dep_chain(void)
{
    char evt[512];
    weft_ctx *w;
    void *h;
    char path[512];
    char logbuf[256];
    int before = weft_test_failures;

    if (event_log_begin(evt, sizeof(evt)) != 0) {
        TEST_FAIL("loader.dep_chain", "cannot create event log");
        return 1;
    }
    if (fixture_path(path, sizeof(path), "libguest_dep.so") != 0) {
        TEST_FAIL("loader.dep_chain", "fixture dir not set");
        event_log_end(evt);
        return 1;
    }
    w = make_ctx();
    if (w == NULL) {
        event_log_end(evt);
        return 1;
    }
    h = weft_dlopen(w, path, RTLD_NOW);
    ASSERT_NOT_NULL(h, "loader.dep_chain.dlopen");
    if (h != NULL) {
        ASSERT_EQ(call_i0(w, h, "dep_call_b"), 42, "loader.dep_chain.call_b");
        ASSERT_EQ(call_i0(w, h, "dep_get_b_global"), 7, "loader.dep_chain.global");
        ASSERT_EQ(call_i0(w, h, "dep_call_b_weak"), 123, "loader.dep_chain.weak_call");
        ASSERT_EQ(call_i0(w, h, "dep_missing_weak_is_null"), 1,
                  "loader.dep_chain.weak_undef_null");
        ASSERT_EQ(call_i0(w, h, "dep_tls_sum"), 600, "loader.dep_chain.tls_sum");
        ASSERT_EQ(call_i0(w, h, "dep_ctor_saw_b_ready"), 1,
                  "loader.dep_chain.dep_ctor_after_b");
        ASSERT_EQ(call_i0(w, h, "dep_get_ctor_count"), 1,
                  "loader.dep_chain.ctor_once");
#if WEFT_HAVE_IFUNC
        ASSERT_EQ(call_i0(w, h, "dep_call_b_ifunc"), 77, "loader.dep_chain.ifunc");
#else
        printf("[SKIP] loader.dep_chain.ifunc: toolchain lacks IFUNC support\n");
#endif
#if WEFT_HAVE_SYMBOL_VERSION
        ASSERT_EQ(call_i0(w, h, "dep_call_b_versioned"), 5,
                  "loader.dep_chain.symbol_version");
#else
        printf("[SKIP] loader.dep_chain.symbol_version: toolchain lacks symbol versioning\n");
#endif
        if (event_log_read(evt, logbuf, sizeof(logbuf)) >= 0) {
            ASSERT_STREQ(logbuf, "BA", "loader.dep_chain.ctor_order");
        } else {
            TEST_FAIL("loader.dep_chain.event_log", "event log missing");
        }
        weft_dlclose(w, h);
    }
    weft_unload(w);
    event_log_end(evt);
    return weft_test_failures == before ? 0 : 1;
}

/* ------------------------------------------------------------------ */
/* Harness                                                            */
/* ------------------------------------------------------------------ */

typedef int (*case_fn)(void);

struct case_entry {
    const char *name;
    case_fn fn;
};

static int run_one_case(const struct case_entry *c, int no_fork)
{
    if (no_fork) {
        int before = weft_test_failures;
        int rc = c->fn();
        if (rc == 0 && weft_test_failures == before) {
            TEST_PASS(c->name);
            return 0;
        }
        TEST_FAIL(c->name, "case assertions failed (no-fork)");
        return 1;
    }

    {
        pid_t pid = fork();
        int status = 0;
        if (pid < 0) {
            TEST_FAIL(c->name, "fork failed: %s", strerror(errno));
            return 1;
        }
        if (pid == 0) {
            int before = weft_test_failures;
            int rc = c->fn();
            fflush(stdout);
            _exit((rc == 0 && weft_test_failures == before) ? 0 : 1);
        }
        if (waitpid(pid, &status, 0) < 0) {
            TEST_FAIL(c->name, "waitpid failed: %s", strerror(errno));
            return 1;
        }
        if (WIFSIGNALED(status)) {
            TEST_FAIL(c->name, "child terminated by signal %d (%s)",
                      WTERMSIG(status), strsignal(WTERMSIG(status)));
            return 1;
        }
        if (!WIFEXITED(status)) {
            TEST_FAIL(c->name, "child did not exit normally (status=0x%x)", status);
            return 1;
        }
        if (WEXITSTATUS(status) != 0) {
            TEST_FAIL(c->name, "child exited with code %d", WEXITSTATUS(status));
            return 1;
        }
        TEST_PASS(c->name);
        return 0;
    }
}

int main(int argc, char **argv)
{
    int no_fork = 0;
    int i;
    int failed = 0;
    int tamper = 0;
    const char *case_filter = NULL;
    static const struct case_entry cases[] = {
        { "loader.dep_chain", case_load_dep_chain },
        { "loader.runpath_origin", case_runpath_origin },
        { "loader.ctor_dtor_order_unload", case_ctor_dtor_order_unload },
        { "loader.refcount", case_refcount },
        { "loader.flags_lazy_local_deepbind", case_flags_lazy_local_deepbind },
        { "loader.noload_nodelete", case_noload_nodelete },
        { "loader.errors_dlinfo", case_errors_dlinfo },
        { "loader.tls_models", case_tls_models },
        { "loader.symbol_version_missing", case_symbol_version_missing },
    };
    size_t ncases = sizeof(cases) / sizeof(cases[0]);
    size_t idx;

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--no-fork") == 0) {
            no_fork = 1;
        } else if (strcmp(argv[i], "--tamper") == 0) {
            tamper = 1;
        } else if (strcmp(argv[i], "--case") == 0 && i + 1 < argc) {
            case_filter = argv[++i];
        }
    }
    {
        const char *env = getenv("WEFT_NO_FORK");
        if (env != NULL && env[0] != '\0' && strcmp(env, "0") != 0) {
            no_fork = 1;
        }
    }
    g_fixture_dir = getenv("WEFT_LOADER_FIXTURE_DIR");
    if (g_fixture_dir == NULL || g_fixture_dir[0] == '\0') {
        TEST_FAIL("loader.fixture_env",
                  "WEFT_LOADER_FIXTURE_DIR is not set by run.sh");
        return 1;
    }

    /* In --no-fork debugging mode keep one process-wide engine reference for
     * the duration of the run. Case-by-case fork isolation exercises full
     * engine init/cleanup, while box64's process-global dynarec/wrapped-bridge
     * caches are not fully reset across repeated cleanup/reinit cycles in the
     * same process. Pinning the active engine lets --no-fork exercise all
     * loader lifecycle cases without that unrelated engine reinit limitation. */
    {
        weft_ctx *no_fork_pin = NULL;
        if (no_fork) {
            no_fork_pin = weft_load(NULL);
            if (no_fork_pin == NULL) {
                TEST_FAIL("loader.no_fork_pin",
                          "weft_load(NULL) for no-fork engine pin failed");
                return 1;
            }
        }
        for (idx = 0; idx < ncases; idx++) {
            if (case_filter != NULL &&
                strstr(cases[idx].name, case_filter) == NULL)
                continue;
            if (run_one_case(&cases[idx], no_fork) != 0) {
                failed++;
            }
        }
        if (no_fork_pin != NULL)
            (void)weft_unload(no_fork_pin);
    }

    if (tamper) {
        /* Negative self-check: this deliberate failure must make the suite
         * report [FAIL] and exit non-zero. */
        TEST_FAIL("loader.tamper", "intentional negative self-check failure");
        failed++;
    }
    if (failed != 0) {
        printf("[FAIL] loader.suite: %d/%zu cases failed\n", failed, ncases);
        return 1;
    }
    return 0;
}
