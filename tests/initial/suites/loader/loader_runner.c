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
#include <dirent.h>
#include <dlfcn.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <link.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "common.h"
#include "weft.h"
#include "weft_engine.h"
#include "runtime/weft_runtime.h"
#include "loader/dl_elf.h"
#include "loader/weft_loader.h"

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
static char g_run_tmpdir[PATH_MAX];
static int g_run_tmpdir_active = 0;
static int g_case_skip = 0;
static char g_case_skip_reason[256];
static const char *g_current_case = "";

static void loader_remove_tree(const char *path)
{
    DIR *d = opendir(path);
    if (d != NULL) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            char child[PATH_MAX];
            struct stat st;
            if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
                continue;
            if (snprintf(child, sizeof(child), "%s/%s", path, e->d_name) >=
                (int)sizeof(child))
                continue;
            if (lstat(child, &st) == 0 && S_ISDIR(st.st_mode))
                loader_remove_tree(child);
            else
                unlink(child);
        }
        closedir(d);
    }
}

static void loader_clear_tmp_contents(void)
{
    if (!g_run_tmpdir_active || g_run_tmpdir[0] == '\0')
        return;
    {
        DIR *d = opendir(g_run_tmpdir);
        struct dirent *e;
        if (d == NULL)
            return;
        while ((e = readdir(d)) != NULL) {
            char child[PATH_MAX];
            struct stat st;
            if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
                continue;
            if (snprintf(child, sizeof(child), "%s/%s", g_run_tmpdir,
                         e->d_name) >= (int)sizeof(child))
                continue;
            if (lstat(child, &st) == 0 && S_ISDIR(st.st_mode))
                loader_remove_tree(child);
            else
                unlink(child);
        }
        closedir(d);
    }
}

static void loader_cleanup_tmpdir(void)
{
    if (g_run_tmpdir_active && g_run_tmpdir[0] != '\0') {
        loader_clear_tmp_contents();
        rmdir(g_run_tmpdir);
    }
    g_run_tmpdir_active = 0;
    g_run_tmpdir[0] = '\0';
}

static void loader_signal_cleanup(int sig)
{
    loader_cleanup_tmpdir();
    signal(sig, SIG_DFL);
    raise(sig);
}

static int loader_init_tmpdir(void)
{
    const char *base = getenv("TMPDIR");
    char tmpl[PATH_MAX];
    if (base == NULL || base[0] == '\0')
        base = "/tmp";
    if (snprintf(tmpl, sizeof(tmpl), "%s/weft-loader-run-XXXXXX", base) >=
            (int)sizeof(tmpl) ||
        mkdtemp(tmpl) == NULL)
        return -1;
    snprintf(g_run_tmpdir, sizeof(g_run_tmpdir), "%s", tmpl);
    g_run_tmpdir_active = 1;
    atexit(loader_cleanup_tmpdir);
    signal(SIGINT, loader_signal_cleanup);
    signal(SIGTERM, loader_signal_cleanup);
    if (setenv("TMPDIR", g_run_tmpdir, 1) != 0) {
        loader_cleanup_tmpdir();
        return -1;
    }
    return 0;
}

static int fixture_path(char *buf, size_t cap, const char *name)
{
    int n;
    if (g_fixture_dir == NULL || g_fixture_dir[0] == '\0') {
        return -1;
    }
    n = snprintf(buf, cap, "%s/%s", g_fixture_dir, name);
    return (n > 0 && (size_t)n < cap) ? 0 : -1;
}

static int policy_fixture_path(char *buf, size_t cap, const char *subdir,
                               const char *name)
{
    int n;
    if (g_fixture_dir == NULL || g_fixture_dir[0] == '\0') {
        return -1;
    }
    n = snprintf(buf, cap, "%s/policy/%s/%s", g_fixture_dir, subdir, name);
    return (n > 0 && (size_t)n < cap) ? 0 : -1;
}

static void loader_case_skip(const char *fmt, ...)
{
    va_list ap;
    g_case_skip = 1;
    va_start(ap, fmt);
    vsnprintf(g_case_skip_reason, sizeof(g_case_skip_reason), fmt, ap);
    va_end(ap);
    printf("[SKIP] %s: %s\n", g_current_case, g_case_skip_reason);
    fflush(stdout);
}

static void init_config_with_paths(weft_config *cfg, const char *library_paths)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->library_paths = library_paths;
    cfg->dynarec = -1;
    cfg->trace = 0;
    cfg->exit_policy = WEFT_EXIT_LINUX;
    cfg->struct_size = sizeof(*cfg);
    cfg->abi_version = WEFT_ABI_VERSION;
}

static int policy_expected_decision(const char *lib_dir, const char *soname,
                                    weft_load_decision *out, char *errbuf,
                                    size_t errlen)
{
    weft_loader_policy policy;
    memset(&policy, 0, sizeof(policy));
    policy.library_paths = lib_dir;
    if (weft_loader_policy_init(&policy) != WEFT_OK) {
        snprintf(errbuf, errlen, "policy init failed for %s", soname);
        return -1;
    }
    if (errbuf && errlen)
        errbuf[0] = '\0';
    *out = weft_loader_decide(&policy, soname, NULL, errbuf, errlen);
    weft_loader_policy_free(&policy);
    if (*out == WEFT_LOAD_DECISION_ERROR)
        return -1;
    return 0;
}

static const char *const g_hostile_env_names[] = {
    "LD_LIBRARY_PATH", "LD_PRELOAD", "BOX64_LD_LIBRARY_PATH", "BOX64_PATH",
    "BOX64_LD_PRELOAD", "SDL_VIDEO_GL_DRIVER", NULL,
};

typedef struct hostile_env_snapshot {
    char *old[6];
    int had[6];
} hostile_env_snapshot;

static void save_hostile_loader_env(hostile_env_snapshot *s)
{
    memset(s, 0, sizeof(*s));
    for (int i = 0; g_hostile_env_names[i] != NULL; i++) {
        const char *v = getenv(g_hostile_env_names[i]);
        s->had[i] = v != NULL;
        s->old[i] = v != NULL ? strdup(v) : NULL;
    }
}

static void restore_hostile_loader_env(hostile_env_snapshot *s)
{
    for (int i = 0; g_hostile_env_names[i] != NULL; i++) {
        if (s->had[i])
            setenv(g_hostile_env_names[i], s->old[i] ? s->old[i] : "", 1);
        else
            unsetenv(g_hostile_env_names[i]);
        free(s->old[i]);
        s->old[i] = NULL;
    }
    memset(s, 0, sizeof(*s));
}

static void install_hostile_loader_env(const char *evil_dir)
{
    if (evil_dir == NULL || evil_dir[0] == '\0')
        return;
    setenv("LD_LIBRARY_PATH", evil_dir, 1);
    setenv("LD_PRELOAD", "/nonexistent/libweft-evil.so", 1);
    setenv("BOX64_LD_LIBRARY_PATH", evil_dir, 1);
    setenv("BOX64_PATH", evil_dir, 1);
    setenv("BOX64_LD_PRELOAD", "libweft_evil_guest.so", 1);
    setenv("SDL_VIDEO_GL_DRIVER", "/nonexistent/libweft-evil-gl.so", 1);
}

static int file_readable(const char *path)
{
    return path != NULL && access(path, R_OK) == 0;
}

/* Check whether the host native dynamic loader can load a wrapped-library
 * soname.  Used to pick a non-essential wrapped test library that really
 * exists on the host, so wrapped success is observable rather than a load
 * failure accidentally looking like "not emulated". */
static int host_native_library_available(const char *soname)
{
    void *h;
    if (soname == NULL || soname[0] == '\0')
        return 0;
    h = dlopen(soname, RTLD_NOW | RTLD_LOCAL);
    if (h == NULL)
        return 0;
    dlclose(h);
    return 1;
}

/* Return a path to a host-default x86 libffi.so.6, or NULL if none exists.
 * The explicit-path isolation test uses this to prove the current engine's
 * implicit fallback into host default directories. */
static int host_default_libffi_path(char *out, size_t cap)
{
    static const char *const candidates[] = {
        "/usr/gnemul/lat-x86_64/usr/lib/x86_64-linux-gnu/libffi.so.6",
        "/usr/gnemul/lat-x86_64/lib/x86_64-linux-gnu/libffi.so.6",
        "/usr/gnemul/lat-x86_64/usr/local/lib/x86_64/libffi.so.6",
        "/usr/gnemul/lat-x86_64/usr/local/lib/libffi.so.6",
        "/usr/lib/x86_64-linux-gnu/libffi.so.6",
        "/lib/x86_64-linux-gnu/libffi.so.6",
        "/usr/x86_64-linux-gnu/lib/libffi.so.6",
        "/usr/lib/box64-x86_64-linux-gnu/libffi.so.6",
        "/opt/box64/lib64/libffi.so.6",
        "/usr/lib64/libffi.so.6",
        "/lib64/libffi.so.6",
        "/usr/local/lib/libffi.so.6",
        NULL,
    };
    for (int i = 0; candidates[i] != NULL; i++) {
        if (file_readable(candidates[i])) {
            int n = snprintf(out, cap, "%s", candidates[i]);
            if (n > 0 && (size_t)n < cap)
                return 1;
        }
    }
    return 0;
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
/* Task 5.1: loader policy / search-isolation red contracts             */
/* ------------------------------------------------------------------ */

static int case_explicit_paths_isolation(void)
{
    weft_ctx *w;
    void *h;
    weft_config cfg;
    char explicit_dir[PATH_MAX];
    char evil_dir[PATH_MAX];
    char parent[PATH_MAX];
    char host_ffi[PATH_MAX];
    int before = weft_test_failures;
    hostile_env_snapshot env;

    if (g_fixture_dir == NULL || g_fixture_dir[0] == '\0') {
        TEST_FAIL("loader.explicit_paths_isolation", "fixture dir not set");
        return 1;
    }
    snprintf(explicit_dir, sizeof(explicit_dir), "%s/policy/explicit",
             g_fixture_dir);
    snprintf(evil_dir, sizeof(evil_dir), "%s/policy/evil", g_fixture_dir);
    if (policy_fixture_path(parent, sizeof(parent), "explicit",
                            "libpolicy_isolation_parent.so") != 0 ||
        !file_readable(parent)) {
        TEST_FAIL("loader.explicit_paths_isolation", "fixture missing: %s",
                  parent);
        return 1;
    }
    if (!host_default_libffi_path(host_ffi, sizeof(host_ffi))) {
        loader_case_skip("no host-default x86 libffi.so.6 available to "
                         "exercise implicit host-directory fallback");
        return 0;
    }

    /* Red contract: explicit library_paths must not fall back to host default
     * directories.  Hostile env is ALSO populated (evil/ contains a fake
     * libffi.so.6), so a 5.2 fix that swaps host-default fallback for env
     * search still fails this case. */
    save_hostile_loader_env(&env);
    install_hostile_loader_env(evil_dir);
    init_config_with_paths(&cfg, explicit_dir);
    w = weft_load(&cfg);
    ASSERT_NOT_NULL(w, "loader.explicit_paths_isolation.load");
    if (w == NULL) {
        restore_hostile_loader_env(&env);
        return weft_test_failures == before ? 0 : 1;
    }

    h = weft_dlopen(w, "libpolicy_isolation_parent.so", RTLD_NOW);
    if (h != NULL) {
        TEST_FAIL("loader.explicit_paths_isolation.host_default_fallback",
                  "dlopen succeeded although libffi.so.6 is absent from "
                  "explicit library_paths=%s (host default %s was used)",
                  explicit_dir, host_ffi);
        weft_dlclose(w, h);
    } else {
        const char *err = weft_dlerror(w);
        ASSERT_TRUE(err != NULL && err[0] != '\0',
                    "loader.explicit_paths_isolation.error_diagnostic");
    }
    weft_unload(w);
    restore_hostile_loader_env(&env);
    return weft_test_failures == before ? 0 : 1;
}

static int case_explicit_paths_origin_rpath(void)
{
    weft_ctx *w;
    void *h;
    weft_config cfg;
    char origin_dir[PATH_MAX];
    char evil_dir[PATH_MAX];
    char parent[PATH_MAX];
    int before = weft_test_failures;
    hostile_env_snapshot env;

    if (g_fixture_dir == NULL || g_fixture_dir[0] == '\0') {
        TEST_FAIL("loader.explicit_paths_origin_rpath", "fixture dir not set");
        return 1;
    }
    snprintf(origin_dir, sizeof(origin_dir), "%s/policy/origin",
             g_fixture_dir);
    snprintf(evil_dir, sizeof(evil_dir), "%s/policy/evil", g_fixture_dir);
    if (policy_fixture_path(parent, sizeof(parent), "origin",
                            "libpolicy_origin_parent.so") != 0 ||
        !file_readable(parent)) {
        TEST_FAIL("loader.explicit_paths_origin_rpath",
                  "fixture missing: %s", parent);
        return 1;
    }

    /* Regression guard for 5.2: RPATH/RUNPATH/$ORIGIN remains allowed under
     * explicit library_paths, and hostile env must not win over $ORIGIN. */
    save_hostile_loader_env(&env);
    install_hostile_loader_env(evil_dir);
    init_config_with_paths(&cfg, origin_dir);
    w = weft_load(&cfg);
    ASSERT_NOT_NULL(w, "loader.explicit_paths_origin_rpath.load");
    if (w == NULL) {
        restore_hostile_loader_env(&env);
        return weft_test_failures == before ? 0 : 1;
    }
    h = weft_dlopen(w, "libpolicy_origin_parent.so", RTLD_NOW);
    ASSERT_NOT_NULL(h, "loader.explicit_paths_origin_rpath.dlopen");
    if (h != NULL) {
        ASSERT_EQ(call_i0(w, h, "policy_origin_parent_call"), 42,
                  "loader.explicit_paths_origin_rpath.call_origin_dep");
        weft_dlclose(w, h);
    }
    weft_unload(w);
    restore_hostile_loader_env(&env);
    return weft_test_failures == before ? 0 : 1;
}

static int case_env_not_searched_for_explicit_paths(void)
{
    weft_ctx *w;
    void *h;
    weft_config cfg;
    char explicit_dir[PATH_MAX];
    char evil_dir[PATH_MAX];
    char parent[PATH_MAX];
    int before = weft_test_failures;
    hostile_env_snapshot env;

    /* 5.2 regression guard, NOT a 5.1 red test.  The current embedded engine
     * builds its search path only in setup_library_paths() and bypasses
     * box64's core.c LoadLDPath(), so LD_LIBRARY_PATH/BOX64_* are already
     * ignored for x86 guest search.  This case locks that behavior so 5.2's
     * explicit/default split does not accidentally start reading host env. */
    printf("[NOTE] loader.env_not_searched: 5.2 regression guard "
           "(current embedded engine already ignores x86 env search)\n");
    if (g_fixture_dir == NULL || g_fixture_dir[0] == '\0') {
        TEST_FAIL("loader.env_not_searched", "fixture dir not set");
        return 1;
    }
    snprintf(explicit_dir, sizeof(explicit_dir),
             "%s/policy/explicit_evil_only", g_fixture_dir);
    snprintf(evil_dir, sizeof(evil_dir), "%s/policy/evil", g_fixture_dir);
    if (policy_fixture_path(parent, sizeof(parent), "explicit_evil_only",
                            "libpolicy_evil_only_parent.so") != 0 ||
        !file_readable(parent)) {
        TEST_FAIL("loader.env_not_searched", "fixture missing: %s", parent);
        return 1;
    }

    save_hostile_loader_env(&env);
    install_hostile_loader_env(evil_dir);
    init_config_with_paths(&cfg, explicit_dir);
    w = weft_load(&cfg);
    ASSERT_NOT_NULL(w, "loader.env_not_searched.load");
    if (w == NULL) {
        restore_hostile_loader_env(&env);
        return weft_test_failures == before ? 0 : 1;
    }
    h = weft_dlopen(w, "libpolicy_evil_only_parent.so", RTLD_NOW);
    if (h != NULL) {
        TEST_FAIL("loader.env_not_searched.environment_hijack",
                  "dlopen resolved a dependency only present in hostile "
                  "LD_LIBRARY_PATH/BOX64_* directory %s", evil_dir);
        weft_dlclose(w, h);
    }
    weft_unload(w);
    restore_hostile_loader_env(&env);
    return weft_test_failures == before ? 0 : 1;
}

/* Verify one explicit-path library against the documented policy decision.
 * For wrapped: load MUST succeed and the emulated-only probe MUST NOT resolve.
 * For emulated: load MUST succeed and the probe MUST resolve/call correctly.
 * A plain load failure is never accepted as proof of either category. */
static int verify_explicit_path_category(weft_ctx *w, const char *lib_dir,
                                         const char *label,
                                         const char *soname,
                                         const char *path,
                                         const char *probe, int probe_value)
{
    weft_load_decision expected;
    char err[256];
    void *h;
    void *stub = NULL;
    int probe_ok = 0;
    int rc = 0;

    err[0] = '\0';
    if (policy_expected_decision(lib_dir, soname, &expected, err,
                                 sizeof(err)) != 0) {
        TEST_FAIL(label, "policy decision failed for %s: %s", soname, err);
        return 1;
    }
    h = weft_dlopen(w, path, RTLD_NOW);
    if (h == NULL) {
        const char *derr = weft_dlerror(w);
        TEST_FAIL(label,
                  "dlopen of %s failed (policy expected %s): %s",
                  soname,
                  expected == WEFT_LOAD_DECISION_WRAPPED ? "wrapped"
                                                          : "emulated",
                  (derr && derr[0]) ? derr : "(no dlerror)");
        return 1;
    }
    stub = weft_dlsym_with_signature(w, h, probe, "iFv");
    if (stub != NULL) {
        fn_v f;
        memcpy(&f, &stub, sizeof(f));
        if (f != NULL && f() == probe_value)
            probe_ok = 1;
    }
    if (expected == WEFT_LOAD_DECISION_WRAPPED) {
        if (stub != NULL) {
            TEST_FAIL(label,
                      "explicit path %s resolved emulated fixture probe "
                      "'%s'; policy says wrapped",
                      soname, probe);
            rc = 1;
        }
    } else if (expected == WEFT_LOAD_DECISION_EMULATED) {
        if (!probe_ok) {
            TEST_FAIL(label,
                      "policy says %s is emulated but fixture probe '%s' "
                      "did not resolve/call to %d",
                      soname, probe, probe_value);
            rc = 1;
        }
    } else {
        TEST_FAIL(label, "unexpected policy decision %d for %s", expected,
                  soname);
        rc = 1;
    }
    weft_dlclose(w, h);
    return rc;
}

static int case_explicit_path_libc_wrapped(void)
{
    weft_ctx *w;
    weft_config cfg;
    char fake_dir[PATH_MAX];
    char fake_libc[PATH_MAX];
    char fake_candidate[PATH_MAX];
    char chosen_soname[128];
    static const char *const wrapped_candidates[] = {
        "libcrypt.so.1", "libatomic.so.1", NULL,
    };
    int before = weft_test_failures;
    int have_candidate = 0;

    if (g_fixture_dir == NULL || g_fixture_dir[0] == '\0') {
        TEST_FAIL("loader.explicit_path_libc_wrapped", "fixture dir not set");
        return 1;
    }
    snprintf(fake_dir, sizeof(fake_dir), "%s/policy/fake_libc",
             g_fixture_dir);
    if (policy_fixture_path(fake_libc, sizeof(fake_libc), "fake_libc",
                            "libc.so.6") != 0 ||
        !file_readable(fake_libc)) {
        TEST_FAIL("loader.explicit_path_libc_wrapped", "fixture missing");
        return 1;
    }
    /* Pick a policy-wrapped, non-essential library that (a) has a box64
     * wrapped backend and (b) exists natively on this host so a wrapped load
     * can actually succeed after 5.3. */
    for (int i = 0; wrapped_candidates[i] != NULL; i++) {
        if (policy_fixture_path(fake_candidate, sizeof(fake_candidate),
                                "fake_libc", wrapped_candidates[i]) == 0 &&
            file_readable(fake_candidate) &&
            host_native_library_available(wrapped_candidates[i])) {
            snprintf(chosen_soname, sizeof(chosen_soname), "%s",
                     wrapped_candidates[i]);
            have_candidate = 1;
            break;
        }
    }
    if (!have_candidate) {
        loader_case_skip("no policy-wrapped non-essential library available "
                         "both in fixture dir and host native loader");
        return 0;
    }

    init_config_with_paths(&cfg, fake_dir);
    w = weft_load(&cfg);
    ASSERT_NOT_NULL(w, "loader.explicit_path_libc_wrapped.load");
    if (w == NULL)
        return weft_test_failures == before ? 0 : 1;

    /* libc.so.6 is essential: wrapped even with an explicit '/' path. */
    (void)verify_explicit_path_category(w, fake_dir,
                                        "loader.explicit_path_libc_wrapped."
                                        "libc_precise_bypass",
                                        "libc.so.6", fake_libc,
                                        "weft_libc_probe", 321);

    /* Non-essential policy-wrapped library: prefer_emulated + path-with-'/'
     * precise heuristic currently emulates the fixture instead. */
    (void)verify_explicit_path_category(w, fake_dir,
                                        "loader.explicit_path_libc_wrapped."
                                        "path_bypass",
                                        chosen_soname, fake_candidate,
                                        "weft_wrapped_policy_probe", 331);
    weft_unload(w);
    return weft_test_failures == before ? 0 : 1;
}

static int runtime_category_consistency(const char *label, const char *soname,
                                        const char *filename,
                                        const char *probe, int probe_value)
{
    weft_ctx *w;
    void *h;
    void *stub;
    weft_config cfg;
    char fake_dir[PATH_MAX];
    char fake_path[PATH_MAX];
    char err[256];
    int before = weft_test_failures;
    weft_load_decision expected;
    int probe_ok = 0;

    if (g_fixture_dir == NULL || g_fixture_dir[0] == '\0') {
        TEST_FAIL(label, "fixture dir not set");
        return 1;
    }
    snprintf(fake_dir, sizeof(fake_dir), "%s/policy/fake_runtime",
             g_fixture_dir);
    if (policy_fixture_path(fake_path, sizeof(fake_path), "fake_runtime",
                            filename) != 0 ||
        !file_readable(fake_path)) {
        TEST_FAIL(label, "fixture missing: %s", fake_path);
        return 1;
    }

    err[0] = '\0';
    if (policy_expected_decision(fake_dir, soname, &expected, err,
                                 sizeof(err)) != 0) {
        TEST_FAIL(label, "policy decision failed for %s: %s", soname, err);
        return 1;
    }

    init_config_with_paths(&cfg, fake_dir);
    w = weft_load(&cfg);
    ASSERT_NOT_NULL(w, "loader.runtime_category.load");
    if (w == NULL)
        return weft_test_failures == before ? 0 : 1;
    h = weft_dlopen(w, fake_path, RTLD_NOW);
    if (h == NULL) {
        const char *derr = weft_dlerror(w);
        TEST_FAIL(label,
                  "dlopen of %s failed (policy expected %s): %s", soname,
                  expected == WEFT_LOAD_DECISION_WRAPPED ? "wrapped"
                                                          : "emulated",
                  (derr && derr[0]) ? derr : "(no dlerror)");
        weft_unload(w);
        return weft_test_failures == before ? 0 : 1;
    }
    stub = weft_dlsym_with_signature(w, h, probe, "iFv");
    if (stub != NULL) {
        fn_v f;
        memcpy(&f, &stub, sizeof(f));
        if (f != NULL && f() == probe_value)
            probe_ok = 1;
    }
    weft_dlclose(w, h);
    weft_unload(w);

    if (expected == WEFT_LOAD_DECISION_WRAPPED) {
        if (stub != NULL) {
            TEST_FAIL(label,
                      "policy says %s is wrapped but emulated fixture probe "
                      "'%s' resolved (returned %d)",
                      soname, probe, probe_value);
        }
    } else if (expected == WEFT_LOAD_DECISION_EMULATED) {
        if (!probe_ok) {
            TEST_FAIL(label,
                      "policy says %s is emulated but fixture probe '%s' "
                      "did not resolve/call to %d",
                      soname, probe, probe_value);
        }
    } else {
        TEST_FAIL(label, "unexpected policy decision %d for %s", expected,
                  soname);
    }
    return weft_test_failures == before ? 0 : 1;
}

static int case_runtime_category_libstdcxx(void)
{
    return runtime_category_consistency(
        "loader.runtime_category_libstdcxx", "libstdc++.so.6",
        "libstdc++.so.6", "weft_cxx_runtime_probe", 111);
}

static int case_runtime_category_libgcc(void)
{
    return runtime_category_consistency(
        "loader.runtime_category_libgcc", "libgcc_s.so.1", "libgcc_s.so.1",
        "weft_gcc_runtime_probe", 222);
}

static int case_default_search_regression(void)
{
    weft_ctx *w;
    void *h;
    char host_ffi[PATH_MAX];
    int before = weft_test_failures;

    if (!host_default_libffi_path(host_ffi, sizeof(host_ffi))) {
        loader_case_skip("no doc-default system x86 library available for "
                         "default-search regression");
        return 0;
    }
    w = weft_load(NULL);
    ASSERT_NOT_NULL(w, "loader.default_search.load");
    if (w == NULL)
        return weft_test_failures == before ? 0 : 1;
    h = weft_dlopen(w, "libffi.so.6", RTLD_NOW);
    ASSERT_NOT_NULL(h, "loader.default_search.dlopen_libffi");
    if (h != NULL)
        weft_dlclose(w, h);
    weft_unload(w);
    return weft_test_failures == before ? 0 : 1;
}

static int case_explicit_paths_whitespace_trimmed(void)
{
    weft_ctx *w;
    void *h;
    weft_config cfg;
    char origin_dir[PATH_MAX];
    char padded[PATH_MAX + 32];
    char parent[PATH_MAX];
    int before = weft_test_failures;
    hostile_env_snapshot env;

    if (g_fixture_dir == NULL || g_fixture_dir[0] == '\0') {
        TEST_FAIL("loader.explicit_paths_whitespace", "fixture dir not set");
        return 1;
    }
    snprintf(origin_dir, sizeof(origin_dir), "%s/policy/origin",
             g_fixture_dir);
    if (policy_fixture_path(parent, sizeof(parent), "origin",
                            "libpolicy_origin_parent.so") != 0 ||
        !file_readable(parent)) {
        TEST_FAIL("loader.explicit_paths_whitespace",
                  "fixture missing: %s", parent);
        return 1;
    }
    /* 5.2 contract: surrounding whitespace/empty entries in library_paths are
     * normalized like the loader policy; the trimmed $ORIGIN directory still
     * resolves the parent and its dependency. */
    snprintf(padded, sizeof(padded), " \t %s \n : : /nonexistent-weft ",
             origin_dir);
    save_hostile_loader_env(&env);
    install_hostile_loader_env(g_run_tmpdir);
    init_config_with_paths(&cfg, padded);
    w = weft_load(&cfg);
    ASSERT_NOT_NULL(w, "loader.explicit_paths_whitespace.load");
    if (w == NULL) {
        restore_hostile_loader_env(&env);
        return weft_test_failures == before ? 0 : 1;
    }
    h = weft_dlopen(w, "libpolicy_origin_parent.so", RTLD_NOW);
    ASSERT_NOT_NULL(h, "loader.explicit_paths_whitespace.dlopen");
    if (h != NULL) {
        ASSERT_EQ(call_i0(w, h, "policy_origin_parent_call"), 42,
                  "loader.explicit_paths_whitespace.call_origin_dep");
        weft_dlclose(w, h);
    }
    weft_unload(w);
    restore_hostile_loader_env(&env);
    return weft_test_failures == before ? 0 : 1;
}

static int case_blank_paths_use_default(void)
{
    weft_ctx *w;
    void *h;
    weft_config cfg;
    char host_ffi[PATH_MAX];
    int before = weft_test_failures;

    if (!host_default_libffi_path(host_ffi, sizeof(host_ffi))) {
        loader_case_skip("no doc-default system x86 library available for "
                         "blank library_paths default fallback");
        return 0;
    }
    /* 5.2 contract: empty/whitespace-only library_paths is not an explicit
     * configuration and uses the documented default search set. */
    init_config_with_paths(&cfg, " \t  :  ");
    w = weft_load(&cfg);
    ASSERT_NOT_NULL(w, "loader.blank_paths_use_default.load");
    if (w == NULL)
        return weft_test_failures == before ? 0 : 1;
    h = weft_dlopen(w, "libffi.so.6", RTLD_NOW);
    ASSERT_NOT_NULL(h, "loader.blank_paths_use_default.dlopen_libffi");
    if (h != NULL)
        weft_dlclose(w, h);
    weft_unload(w);
    return weft_test_failures == before ? 0 : 1;
}

static int case_default_env_not_searched(void)
{
    weft_ctx *w;
    void *h;
    char evil_dir[PATH_MAX];
    char parent[PATH_MAX];
    int before = weft_test_failures;
    hostile_env_snapshot env;

    if (g_fixture_dir == NULL || g_fixture_dir[0] == '\0') {
        TEST_FAIL("loader.default_env_not_searched", "fixture dir not set");
        return 1;
    }
    snprintf(evil_dir, sizeof(evil_dir), "%s/policy/evil", g_fixture_dir);
    if (policy_fixture_path(parent, sizeof(parent), "explicit_evil_only",
                            "libpolicy_evil_only_parent.so") != 0 ||
        !file_readable(parent)) {
        TEST_FAIL("loader.default_env_not_searched",
                  "fixture missing: %s", parent);
        return 1;
    }
    /* Default search set must also ignore host search environment variables;
     * the dependency exists only in the hostile-env directory. */
    save_hostile_loader_env(&env);
    install_hostile_loader_env(evil_dir);
    w = weft_load(NULL);
    ASSERT_NOT_NULL(w, "loader.default_env_not_searched.load");
    if (w == NULL) {
        restore_hostile_loader_env(&env);
        return weft_test_failures == before ? 0 : 1;
    }
    h = weft_dlopen(w, parent, RTLD_NOW);
    if (h != NULL) {
        TEST_FAIL("loader.default_env_not_searched.environment_hijack",
                  "default search resolved a dependency only present in "
                  "hostile environment directory %s", evil_dir);
        weft_dlclose(w, h);
    } else {
        const char *err = weft_dlerror(w);
        ASSERT_TRUE(err != NULL && err[0] != '\0',
                    "loader.default_env_not_searched.error_diagnostic");
    }
    weft_unload(w);
    restore_hostile_loader_env(&env);
    return weft_test_failures == before ? 0 : 1;
}

typedef int (*direct_engine_init_fn)(const weft_engine_config *,
                                     weft_engine **);
typedef void (*direct_engine_cleanup_fn)(weft_engine *);
typedef void *(*direct_engine_dlopen_fn)(weft_engine *, const char *, int);
typedef void *(*direct_engine_dlsym_fn)(weft_engine *, void *, const char *);
typedef int (*direct_engine_dlclose_fn)(weft_engine *, void *);
typedef const char *(*direct_engine_dlerror_fn)(weft_engine *);
typedef int (*direct_engine_call_fn)(weft_engine *, void *, weft_guest_regs *);

static int copy_file_raw(const char *src, const char *dst);

static int loader_source_path(char *out, size_t cap, const char *rel)
{
    const char *needle = "tests/initial/suites/loader/loader_runner.c";
    const char *self = __FILE__;
    const char *hit = strstr(self, needle);
    size_t prefix;
    int n;

    if (!hit || !out || !rel)
        return 0;
    prefix = (size_t)(hit - self);
    if (prefix > 0 && self[prefix - 1] == '/')
        prefix--;
    if (prefix == 0)
        n = snprintf(out, cap, "%s", rel);
    else
        n = snprintf(out, cap, "%.*s/%s", (int)prefix, self, rel);
    return n > 0 && (size_t)n < cap;
}

static int parse_wrapped_table(const char *path, const char *marker,
                               char tokens[][64], int max, int *count)
{
    FILE *f;
    char line[4096];
    int in_table = 0;
    int total = 0;

    f = fopen(path, "r");
    if (!f)
        return -1;
    while (fgets(line, sizeof(line), f) != NULL) {
        char *p;
        if (!in_table) {
            if (strstr(line, marker) != NULL)
                in_table = 1;
            continue;
        }
        if (strstr(line, "};") != NULL)
            break;
        p = line;
        while ((p = strchr(p, '"')) != NULL) {
            char *q = strchr(p + 1, '"');
            size_t n;
            if (!q)
                break;
            n = (size_t)(q - p - 1);
            if (n == 0 || n >= 64) {
                fclose(f);
                return -1;
            }
            if (total >= max) {
                fclose(f);
                return -1;
            }
            memcpy(tokens[total], p + 1, n);
            tokens[total][n] = '\0';
            total++;
            p = q + 1;
        }
    }
    fclose(f);
    *count = total;
    return total > 0 ? 0 : -1;
}

static int table_contains_token(char tokens[][64], int count,
                                const char *token)
{
    int i;
    for (i = 0; i < count; i++) {
        if (strcmp(tokens[i], token) == 0)
            return 1;
    }
    return 0;
}

static int case_direct_engine_default_policy_matches_oracle(void)
{
    struct category_fixture {
        const char *rel;
        const char *soname;
        const char *probe;
        int probe_value;
        int require_wrapped_success;
    };
    static const struct category_fixture fixtures[] = {
        { "policy/category/libc.so.6.bad", "libc.so.6.bad",
          "weft_libc_probe", 321, 0 },
        { "policy/category/libc.so.6x", "libc.so.6x",
          "weft_libc_probe", 321, 0 },
        { "policy/category/libc.so", "libc.so",
          "weft_libc_probe", 321, 0 },
        { "policy/fake_libc/libc.so.6", "libc.so.6",
          "weft_libc_probe", 321, 1 },
        { "policy/fake_runtime/libstdc++.so.6", "libstdc++.so.6",
          "weft_cxx_runtime_probe", 111, 0 },
        { "policy/fake_runtime/libgcc_s.so.1", "libgcc_s.so.1",
          "weft_gcc_runtime_probe", 222, 0 },
        { "policy/category/libX11.so.6", "libX11.so.6",
          "weft_libc_probe", 321, 0 },
        { "policy/category/libX11-xcb.so.1", "libX11-xcb.so.1",
          "weft_libc_probe", 321, 0 },
        { "policy/category/libXtst.so.6", "libXtst.so.6",
          "weft_libc_probe", 321, 0 },
        { "policy/category/libXt.so.6", "libXt.so.6",
          "weft_libc_probe", 321, 0 },
        { "policy/category/libxcb-shape.so.0", "libxcb-shape.so.0",
          "weft_libc_probe", 321, 0 },
        { "policy/category/libpulse-mainloop-glib.so.0",
          "libpulse-mainloop-glib.so.0", "weft_libc_probe", 321, 0 },
        { "policy/category/libGL.so.1", "libGL.so.1",
          "weft_libc_probe", 321, 0 },
        { "policy/category/libcrypt.so.1", "libcrypt.so.1",
          "weft_wrapped_policy_probe", 331, 0 },
    };
    const char *engine_path = getenv("WEFT_ENGINE_LIB");
    void *lib;
    direct_engine_init_fn eng_init;
    direct_engine_cleanup_fn eng_cleanup;
    direct_engine_dlopen_fn eng_dlopen;
    direct_engine_dlsym_fn eng_dlsym;
    direct_engine_dlclose_fn eng_dlclose;
    direct_engine_dlerror_fn eng_dlerror;
    direct_engine_call_fn eng_call;
    weft_engine_config ecfg;
    weft_engine *e = NULL;
    int before = weft_test_failures;
    int rc;
    size_t i;

    if (g_fixture_dir == NULL || g_fixture_dir[0] == '\0') {
        TEST_FAIL("loader.direct_engine_policy", "fixture dir not set");
        return 1;
    }
    if (engine_path == NULL || engine_path[0] == '\0') {
        TEST_FAIL("loader.direct_engine_policy",
                  "WEFT_ENGINE_LIB not set by run.sh");
        return 1;
    }
    lib = dlopen(engine_path, RTLD_NOW | RTLD_LOCAL);
    if (lib == NULL) {
        TEST_FAIL("loader.direct_engine_policy", "dlopen(%s): %s",
                  engine_path, dlerror());
        return 1;
    }
    eng_init = (direct_engine_init_fn)dlsym(lib, "weft_engine_init");
    eng_cleanup =
        (direct_engine_cleanup_fn)dlsym(lib, "weft_engine_cleanup");
    eng_dlopen = (direct_engine_dlopen_fn)dlsym(lib, "weft_engine_dlopen");
    eng_dlsym = (direct_engine_dlsym_fn)dlsym(lib, "weft_engine_dlsym");
    eng_dlclose = (direct_engine_dlclose_fn)dlsym(lib, "weft_engine_dlclose");
    eng_dlerror =
        (direct_engine_dlerror_fn)dlsym(lib, "weft_engine_dlerror");
    eng_call = (direct_engine_call_fn)dlsym(lib, "weft_engine_call");
    if (!eng_init || !eng_cleanup || !eng_dlopen || !eng_dlsym ||
        !eng_dlclose || !eng_dlerror || !eng_call) {
        TEST_FAIL("loader.direct_engine_policy",
                  "missing direct engine entry points");
        dlclose(lib);
        return 1;
    }

    /* Direct engine API with NO library_policy callback: must use a default
     * classification identical to the loader policy oracle (no ERROR for all
     * DSOs, no divergent suffix matching). */
    memset(&ecfg, 0, sizeof(ecfg));
    ecfg.struct_size = sizeof(ecfg);
    ecfg.abi_version = WEFT_ABI_VERSION;
    ecfg.dynarec = -1;
    ecfg.exit_policy = WEFT_EXIT_LINUX;
    ecfg.library_policy = NULL;
    ecfg.library_policy_user = NULL;
    rc = eng_init(&ecfg, &e);
    if (rc == WEFT_ERR_BUSY) {
        loader_case_skip("direct engine busy because --no-fork parent already "
                         "has the singleton engine loaded");
        dlclose(lib);
        return 0;
    }
    ASSERT_EQ(rc, WEFT_OK, "loader.direct_engine_policy.init");
    ASSERT_NOT_NULL(e, "loader.direct_engine_policy.engine");
    if (e == NULL) {
        dlclose(lib);
        return weft_test_failures == before ? 0 : 1;
    }

    for (i = 0; i < sizeof(fixtures) / sizeof(fixtures[0]); i++) {
        const struct category_fixture *fx = &fixtures[i];
        char path[PATH_MAX];
        char label[256];
        weft_load_decision expected;
        char err[256];
        void *h;
        void *sym;
        int n;

        n = snprintf(path, sizeof(path), "%s/%s", g_fixture_dir, fx->rel);
        snprintf(label, sizeof(label), "loader.direct_engine_policy.%s",
                 fx->soname);
        if (n <= 0 || (size_t)n >= sizeof(path) || !file_readable(path)) {
            TEST_FAIL(label, "fixture missing: %s", path);
            continue;
        }
        err[0] = '\0';
        if (policy_expected_decision(g_fixture_dir, fx->soname, &expected,
                                     err, sizeof(err)) != 0) {
            TEST_FAIL(label, "policy oracle failed: %s", err);
            continue;
        }
        h = eng_dlopen(e, path, RTLD_NOW);
        if (expected == WEFT_LOAD_DECISION_EMULATED) {
            if (h == NULL) {
                const char *derr = eng_dlerror(e);
                TEST_FAIL(label,
                          "direct engine (no hook) failed to load %s as "
                          "policy-oracle emulated: %s",
                          fx->soname,
                          (derr && derr[0]) ? derr : "(no dlerror)");
                continue;
            }
            sym = eng_dlsym(e, h, fx->probe);
            if (sym == NULL) {
                TEST_FAIL(label,
                          "policy says emulated but direct engine exposed no "
                          "fixture probe '%s'", fx->probe);
            } else {
                weft_guest_regs regs;
                memset(&regs, 0, sizeof(regs));
                regs.rflags = 0x202;
                rc = eng_call(e, sym, &regs);
                if (rc != WEFT_OK || (int)regs.rax != fx->probe_value) {
                    TEST_FAIL(label,
                              "emulated probe '%s' call failed rc=%d rax=%lld "
                              "(expected %d)",
                              fx->probe, rc, (long long)regs.rax,
                              fx->probe_value);
                }
            }
            (void)eng_dlclose(e, h);
        } else if (expected == WEFT_LOAD_DECISION_WRAPPED) {
            if (h == NULL) {
                if (fx->require_wrapped_success) {
                    const char *derr = eng_dlerror(e);
                    TEST_FAIL(label,
                              "direct engine (no hook) failed to load known "
                              "wrapped %s: %s",
                              fx->soname,
                              (derr && derr[0]) ? derr : "(no dlerror)");
                }
                continue;
            }
            sym = eng_dlsym(e, h, fx->probe);
            if (sym != NULL) {
                TEST_FAIL(label,
                          "policy says wrapped but direct engine resolved "
                          "emulated fixture probe '%s'", fx->probe);
            }
            (void)eng_dlclose(e, h);
        } else {
            TEST_FAIL(label, "unexpected policy decision %d", expected);
        }
    }

    /* Full default wrapped table parity: root policy.c and box64 no-hook
     * default must have the same 75 entries, with both incomplete
     * libxcb-render wrappers absent (emulated). */
    {
        char root_policy_path[PATH_MAX];
        char box64_context_path[PATH_MAX];
        static char root_tokens[80][64];
        static char box_tokens[80][64];
        int root_count = 0;
        int box_count = 0;
        int ti;

        if (!loader_source_path(root_policy_path, sizeof(root_policy_path),
                                "src/loader/policy.c") ||
            !loader_source_path(box64_context_path, sizeof(box64_context_path),
                                "third_party/box64/src/box64context.c")) {
            TEST_FAIL("loader.direct_engine_policy.table_path",
                      "cannot derive repository root from %s", __FILE__);
        } else if (parse_wrapped_table(
                       root_policy_path,
                       "static const char *const k_default_wrapped[] = {",
                       root_tokens, 80, &root_count) != 0 ||
                   parse_wrapped_table(
                       box64_context_path,
                       "static const char* const weft_default_wrapped_libs[] = {",
                       box_tokens, 80, &box_count) != 0) {
            TEST_FAIL("loader.direct_engine_policy.table_parse",
                      "failed to parse default wrapped tables");
        } else {
            ASSERT_EQ(root_count, 75,
                      "loader.direct_engine_policy.root_table_count");
            ASSERT_EQ(box_count, 75,
                      "loader.direct_engine_policy.box64_table_count");
            for (ti = 0; ti < root_count && ti < 80; ti++) {
                ASSERT_TRUE(table_contains_token(box_tokens, box_count,
                                                 root_tokens[ti]),
                            "loader.direct_engine_policy.box64_table_has_root_entry");
            }
            for (ti = 0; ti < box_count && ti < 80; ti++) {
                ASSERT_TRUE(table_contains_token(root_tokens, root_count,
                                                 box_tokens[ti]),
                            "loader.direct_engine_policy.root_table_has_box64_entry");
            }
            ASSERT_TRUE(!table_contains_token(root_tokens, root_count,
                                              "libxcb-render.so"),
                        "loader.direct_engine_policy.root_no_xcb_render");
            ASSERT_TRUE(!table_contains_token(root_tokens, root_count,
                                              "libxcb-render-util.so"),
                        "loader.direct_engine_policy.root_no_xcb_render_util");
            ASSERT_TRUE(!table_contains_token(box_tokens, box_count,
                                              "libxcb-render.so"),
                        "loader.direct_engine_policy.box64_no_xcb_render");
            ASSERT_TRUE(!table_contains_token(box_tokens, box_count,
                                              "libxcb-render-util.so"),
                        "loader.direct_engine_policy.box64_no_xcb_render_util");
        }
    }

    /* libxcb-render.so.0 / libxcb-render-util.so.0 must classify as
     * emulated in both the root policy oracle and direct engine no-hook
     * default, and direct engine must load the emulated fixture probe. */
    {
        static const char *const xcb_libs[] = {
            "libxcb-render.so.0",
            "libxcb-render-util.so.0",
        };
        char base_fixture[PATH_MAX];
        size_t xi;

        if (fixture_path(base_fixture, sizeof(base_fixture),
                         "policy/fake_libc/libc.so.6") != 0 ||
            !file_readable(base_fixture)) {
            TEST_FAIL("loader.direct_engine_policy.xcb_fixture",
                      "missing base policy fixture");
        } else {
            for (xi = 0; xi < sizeof(xcb_libs) / sizeof(xcb_libs[0]); xi++) {
                const char *xname = xcb_libs[xi];
                char xpath[PATH_MAX];
                char label[256];
                weft_load_decision xexpected;
                char xerr[256];
                void *xh;
                void *xsym;
                int n;

                n = snprintf(xpath, sizeof(xpath), "%s/%s", g_run_tmpdir,
                             xname);
                snprintf(label, sizeof(label),
                         "loader.direct_engine_policy.%s", xname);
                if (n <= 0 || (size_t)n >= sizeof(xpath) ||
                    !copy_file_raw(base_fixture, xpath)) {
                    TEST_FAIL(label, "failed to stage emulated fixture");
                    continue;
                }
                xerr[0] = '\0';
                if (policy_expected_decision(g_fixture_dir, xname, &xexpected,
                                             xerr, sizeof(xerr)) != 0 ||
                    xexpected != WEFT_LOAD_DECISION_EMULATED) {
                    TEST_FAIL(label,
                              "root policy expected emulated decision, got "
                              "%d (%s)", (int)xexpected, xerr);
                    continue;
                }
                xh = eng_dlopen(e, xpath, RTLD_NOW);
                if (xh == NULL) {
                    const char *derr = eng_dlerror(e);
                    TEST_FAIL(label,
                              "direct engine no-hook failed to load emulated "
                              "library: %s",
                              (derr && derr[0]) ? derr : "(no dlerror)");
                    continue;
                }
                xsym = eng_dlsym(e, xh, "weft_libc_probe");
                if (xsym == NULL) {
                    TEST_FAIL(label,
                              "emulated fixture probe not resolved");
                } else {
                    weft_guest_regs regs;
                    memset(&regs, 0, sizeof(regs));
                    regs.rflags = 0x202;
                    rc = eng_call(e, xsym, &regs);
                    if (rc != WEFT_OK || (int)regs.rax != 321) {
                        TEST_FAIL(label,
                                  "emulated probe call failed rc=%d rax=%lld",
                                  rc, (long long)regs.rax);
                    }
                }
                (void)eng_dlclose(e, xh);
            }
        }
    }

    eng_cleanup(e);
    dlclose(lib);
    return weft_test_failures == before ? 0 : 1;
}

static int write_sstrip_copy(const char *src_path, const char *dst_path)
{
    FILE *in;
    FILE *out;
    unsigned char *buf;
    long sz;
    int ok = 0;

    in = fopen(src_path, "rb");
    if (in == NULL)
        return 0;
    if (fseek(in, 0, SEEK_END) != 0) {
        fclose(in);
        return 0;
    }
    sz = ftell(in);
    if (sz < (long)sizeof(Elf64_Ehdr) || fseek(in, 0, SEEK_SET) != 0) {
        fclose(in);
        return 0;
    }
    buf = malloc((size_t)sz);
    if (buf == NULL) {
        fclose(in);
        return 0;
    }
    if (fread(buf, 1, (size_t)sz, in) == (size_t)sz &&
        memcmp(buf, ELFMAG, SELFMAG) == 0 &&
        buf[EI_CLASS] == ELFCLASS64) {
        /* Zero the section-header table pointer/counts while keeping program
         * headers, PT_DYNAMIC and the rest of the file intact (sstrip). */
        memset(buf + offsetof(Elf64_Ehdr, e_shoff), 0,
               sizeof(((Elf64_Ehdr *)0)->e_shoff));
        memset(buf + offsetof(Elf64_Ehdr, e_shentsize), 0,
               sizeof(((Elf64_Ehdr *)0)->e_shentsize));
        memset(buf + offsetof(Elf64_Ehdr, e_shnum), 0,
               sizeof(((Elf64_Ehdr *)0)->e_shnum));
        memset(buf + offsetof(Elf64_Ehdr, e_shstrndx), 0,
               sizeof(((Elf64_Ehdr *)0)->e_shstrndx));
        out = fopen(dst_path, "wb");
        if (out != NULL) {
            ok = fwrite(buf, 1, (size_t)sz, out) == (size_t)sz;
            fclose(out);
        }
    }
    free(buf);
    fclose(in);
    return ok;
}

static int g_cross_protect_calls = 0;
static weft_ctx *g_cross_ctx = NULL;
static int g_cross_tree_before = 0;

static int page_perms(uintptr_t addr, char perms[8])
{
    FILE *f = fopen("/proc/self/maps", "r");
    char *line = NULL;
    size_t cap = 0;
    int found = 0;
    if (f == NULL)
        return 0;
    while (getline(&line, &cap, f) > 0) {
        unsigned long start = 0, end = 0;
        char p[8] = {0};
        if (sscanf(line, "%lx-%lx %7s", &start, &end, p) == 3 &&
            addr >= (uintptr_t)start && addr < (uintptr_t)end) {
            snprintf(perms, 8, "%s", p);
            found = 1;
            break;
        }
    }
    free(line);
    fclose(f);
    return found;
}

static int cross_protect_host(void *slot)
{
    long ps = sysconf(_SC_PAGESIZE);
    uintptr_t page;
    weft_engine_memory_ops *ops;
    g_cross_protect_calls++;
    if (ps <= 0)
        ps = 4096;
    page = (uintptr_t)slot & ~((uintptr_t)ps - 1u);
    ops = g_cross_ctx ? g_cross_ctx->engine_config.memory_ops : NULL;
    if (ops && ops->set_protection) {
        if (!ops->set_protection(ops->user, page, (size_t)ps * 2u,
                                 PROT_READ))
            return 0;
        if (ops->get_protection)
            (void)ops->get_protection(ops->user, page, &g_cross_tree_before);
        return 1;
    }
    return mprotect((void *)page, (size_t)ps * 2u, PROT_READ) == 0 ? 1 : 0;
}

#if WEFT_HAVE_IFUNC
static weft_ctx *g_reentry_ctx = NULL;
static char g_reentry_target[PATH_MAX];
static int g_reentry_calls = 0;

static int reentry_probe_host(void)
{
    void *h;
    void *sym;
    g_reentry_calls++;
    if (g_reentry_ctx == NULL || g_reentry_target[0] == '\0')
        return 0;
    h = weft_dlopen(g_reentry_ctx, g_reentry_target, RTLD_NOW);
    if (h == NULL)
        return 0;
    sym = weft_dlsym(g_reentry_ctx, h, "dep_call_b");
    (void)weft_dlclose(g_reentry_ctx, h);
    return sym != NULL ? 1 : 0;
}
#endif

static int case_ifunc_relative_soname_now(void)
{
#if !WEFT_HAVE_IFUNC
    loader_case_skip("toolchain lacks IFUNC support");
    return 0;
#else
    weft_ctx *w;
    weft_config cfg;
    void *h;
    char dir[PATH_MAX];
    const char *derr;
    int before = weft_test_failures;

    snprintf(dir, sizeof(dir), "%s/ifunc", g_fixture_dir);
    init_config_with_paths(&cfg, dir);
    w = weft_load(&cfg);
    if (w == NULL) {
        TEST_FAIL("loader.ifunc_relative_soname_now.load",
                  "weft_load failed: %s", weft_dlerror(NULL));
        return 1;
    }
    h = weft_dlopen(w, "libguest_ifunc_parent.so", RTLD_NOW);
    if (h == NULL) {
        derr = weft_dlerror(w);
        TEST_FAIL("loader.ifunc_relative_soname_now.dlopen",
                  "dlopen failed: %s", derr ? derr : "(no dlerror)");
    } else {
        ASSERT_EQ(call_i0(w, h, "parent_call_ifunc"), 77,
                  "loader.ifunc_relative_soname_now.call");
        weft_dlclose(w, h);
    }
    weft_unload(w);
    return weft_test_failures == before ? 0 : 1;
#endif
}

static int case_ifunc_relative_soname_lazy_bindnow(void)
{
#if !WEFT_HAVE_IFUNC
    loader_case_skip("toolchain lacks IFUNC support");
    return 0;
#else
    weft_ctx *w;
    weft_config cfg;
    void *h;
    char dir[PATH_MAX];
    const char *derr;
    int before = weft_test_failures;

    snprintf(dir, sizeof(dir), "%s/ifunc", g_fixture_dir);
    init_config_with_paths(&cfg, dir);
    w = weft_load(&cfg);
    if (w == NULL) {
        TEST_FAIL("loader.ifunc_relative_soname_lazy.load",
                  "weft_load failed: %s", weft_dlerror(NULL));
        return 1;
    }
    /* Parent was linked with -z now; RTLD_LAZY must still eagerly patch. */
    h = weft_dlopen(w, "libguest_ifunc_parent_now.so", RTLD_LAZY);
    if (h == NULL) {
        derr = weft_dlerror(w);
        TEST_FAIL("loader.ifunc_relative_soname_lazy.dlopen",
                  "dlopen failed: %s", derr ? derr : "(no dlerror)");
    } else {
        ASSERT_EQ(call_i0(w, h, "parent_call_ifunc"), 77,
                  "loader.ifunc_relative_soname_lazy.call");
        weft_dlclose(w, h);
    }
    weft_unload(w);
    return weft_test_failures == before ? 0 : 1;
#endif
}

static int case_ifunc_default_search_path(void)
{
#if !WEFT_HAVE_IFUNC
    loader_case_skip("toolchain lacks IFUNC support");
    return 0;
#else
    weft_ctx *w;
    void *h;
    char default_dir[PATH_MAX];
    char parent[PATH_MAX];
    char saved_cwd[PATH_MAX];
    int before = weft_test_failures;

    snprintf(default_dir, sizeof(default_dir), "%s/ifunc_default",
             g_fixture_dir);
    snprintf(parent, sizeof(parent), "%s/lib/libguest_ifunc_parent2.so",
             default_dir);
    if (!file_readable(parent)) {
        TEST_FAIL("loader.ifunc_default_search.fixture",
                  "fixture missing: %s", parent);
        return 1;
    }
    if (getcwd(saved_cwd, sizeof(saved_cwd)) == NULL)
        saved_cwd[0] = '\0';
    if (chdir(default_dir) != 0) {
        TEST_FAIL("loader.ifunc_default_search.chdir", "chdir failed: %s",
                  strerror(errno));
        return 1;
    }
    w = weft_load(NULL);
    if (w == NULL) {
        TEST_FAIL("loader.ifunc_default_search.load",
                  "weft_load failed: %s", weft_dlerror(NULL));
        if (saved_cwd[0])
            (void)chdir(saved_cwd);
        return 1;
    }
    /* Parent is in ./lib, IFUNC dependency is in ./lib64: both are in the
     * default search set, but only box64 resolves the dependency. */
    h = weft_dlopen(w, parent, RTLD_NOW);
    if (h == NULL) {
        const char *derr = weft_dlerror(w);
        TEST_FAIL("loader.ifunc_default_search.dlopen", "dlopen failed: %s",
                  derr ? derr : "(no dlerror)");
    } else {
        ASSERT_EQ(call_i0(w, h, "parent2_call_ifunc"), 78,
                  "loader.ifunc_default_search.call");
        weft_dlclose(w, h);
    }
    weft_unload(w);
    if (saved_cwd[0])
        (void)chdir(saved_cwd);
    return weft_test_failures == before ? 0 : 1;
#endif
}

static int case_ifunc_same_name_two_libs(void)
{
#if !WEFT_HAVE_IFUNC
    loader_case_skip("toolchain lacks IFUNC support");
    return 0;
#else
    weft_ctx *w;
    void *h;
    char parent[PATH_MAX];
    int before = weft_test_failures;

    snprintf(parent, sizeof(parent), "%s/ifunc/libguest_ifunc_same_parent.so",
             g_fixture_dir);
    if (!file_readable(parent)) {
        TEST_FAIL("loader.ifunc_same_name.fixture", "fixture missing: %s",
                  parent);
        return 1;
    }
    w = weft_load(NULL);
    if (w == NULL)
        return 1;
    h = weft_dlopen(w, parent, RTLD_NOW);
    if (h == NULL) {
        const char *derr = weft_dlerror(w);
        TEST_FAIL("loader.ifunc_same_name.dlopen", "dlopen failed: %s",
                  derr ? derr : "(no dlerror)");
    } else {
        void *slot_a = weft_dlsym(w, h, "shared_slot_a");
        void *slot_b = weft_dlsym(w, h, "shared_slot_b");
        uint64_t val_a = 0;
        uint64_t val_b = 0;
        if (slot_a != NULL)
            memcpy(&val_a, slot_a, sizeof(val_a));
        if (slot_b != NULL)
            memcpy(&val_b, slot_b, sizeof(val_b));
        ASSERT_TRUE(slot_a != NULL && slot_b != NULL &&
                        slot_a != slot_b && val_a != 0 && val_b != 0,
                    "loader.ifunc_same_name.slots_present");
        ASSERT_EQ(call_i0(w, h, "a_call_shared"), 11,
                  "loader.ifunc_same_name.a_value");
        ASSERT_EQ(call_i0(w, h, "b_call_shared"), 22,
                  "loader.ifunc_same_name.b_value");
        weft_dlclose(w, h);
    }
    weft_unload(w);
    return weft_test_failures == before ? 0 : 1;
#endif
}

static int case_ifunc_many_over_64(void)
{
#if !WEFT_HAVE_IFUNC
    loader_case_skip("toolchain lacks IFUNC support");
    return 0;
#else
    weft_ctx *w;
    void *h;
    char path[PATH_MAX];
    int before = weft_test_failures;

    snprintf(path, sizeof(path), "%s/ifunc/libguest_ifunc_many_parent.so",
             g_fixture_dir);
    if (!file_readable(path)) {
        TEST_FAIL("loader.ifunc_many_over_64.fixture", "fixture missing: %s",
                  path);
        return 1;
    }
    w = weft_load(NULL);
    if (w == NULL)
        return 1;
    h = weft_dlopen(w, path, RTLD_NOW);
    if (h == NULL) {
        const char *derr = weft_dlerror(w);
        TEST_FAIL("loader.ifunc_many_over_64.dlopen", "dlopen failed: %s",
                  derr ? derr : "(no dlerror)");
    } else {
        ASSERT_EQ(call_i0(w, h, "many_parent_sum"), 2080,
                  "loader.ifunc_many_over_64.sum_all_65");
        weft_dlclose(w, h);
    }
    weft_unload(w);
    return weft_test_failures == before ? 0 : 1;
#endif
}

static int case_ifunc_chain_over_32(void)
{
#if !WEFT_HAVE_IFUNC
    loader_case_skip("toolchain lacks IFUNC support");
    return 0;
#else
    weft_ctx *w;
    void *h;
    char path[PATH_MAX];
    int before = weft_test_failures;

    snprintf(path, sizeof(path), "%s/ifunc_chain/libifunc_chain_0.so",
             g_fixture_dir);
    if (!file_readable(path)) {
        TEST_FAIL("loader.ifunc_chain_over_32.fixture", "fixture missing: %s",
                  path);
        return 1;
    }
    w = weft_load(NULL);
    if (w == NULL)
        return 1;
    h = weft_dlopen(w, path, RTLD_NOW);
    if (h == NULL) {
        const char *derr = weft_dlerror(w);
        TEST_FAIL("loader.ifunc_chain_over_32.dlopen", "dlopen failed: %s",
                  derr ? derr : "(no dlerror)");
    } else {
        ASSERT_EQ(call_i0(w, h, "chain_call_0"), 33,
                  "loader.ifunc_chain_over_32.call");
        weft_dlclose(w, h);
    }
    weft_unload(w);
    return weft_test_failures == before ? 0 : 1;
#endif
}

static int case_ifunc_cross_page_slot(void)
{
#if !WEFT_HAVE_IFUNC
    loader_case_skip("toolchain lacks IFUNC support");
    return 0;
#else
    weft_ctx *w;
    void *h;
    char path[PATH_MAX];
    int before = weft_test_failures;

    snprintf(path, sizeof(path), "%s/ifunc/libguest_ifunc_cross.so",
             g_fixture_dir);
    if (!file_readable(path)) {
        TEST_FAIL("loader.ifunc_cross_page.fixture", "fixture missing: %s",
                  path);
        return 1;
    }
    w = weft_load(NULL);
    if (w == NULL)
        return 1;
    g_cross_protect_calls = 0;
    g_cross_ctx = w;
    g_cross_tree_before = 0;
    ASSERT_EQ(weft_register_hostfunc(w, (const void *)&cross_protect_host,
                                     "weft_cross_protect", "iFp"),
              WEFT_OK, "loader.ifunc_cross_page.register");
    h = weft_dlopen(w, path, RTLD_NOW);
    ASSERT_TRUE(g_cross_protect_calls >= 1,
                "loader.ifunc_cross_page.ctor_host_protect");
    if (h == NULL) {
        const char *derr = weft_dlerror(w);
        TEST_FAIL("loader.ifunc_cross_page.dlopen", "dlopen failed: %s",
                  derr ? derr : "(no dlerror)");
    } else {
        void *slot = weft_dlsym(w, h, "weft_cross_slot");
        long ps = sysconf(_SC_PAGESIZE);
        char perms1[8] = {0};
        char perms2[8] = {0};
        if (ps <= 0)
            ps = 4096;
        ASSERT_NOT_NULL(slot, "loader.ifunc_cross_page.slot_symbol");
        if (slot != NULL) {
            ASSERT_EQ((uintptr_t)slot & ((uintptr_t)ps - 1u),
                      (uintptr_t)(ps - 4),
                      "loader.ifunc_cross_page.slot_host_page_end");
            ASSERT_TRUE(page_perms((uintptr_t)slot, perms1) &&
                            perms1[0] == 'r' && perms1[1] == '-',
                        "loader.ifunc_cross_page.first_page_restored_ro");
            ASSERT_TRUE(page_perms((uintptr_t)slot + 8u, perms2) &&
                            perms2[0] == 'r' && perms2[1] == '-',
                        "loader.ifunc_cross_page.second_page_restored_ro");
            {
                weft_engine_memory_ops *ops =
                    w->engine_config.memory_ops;
                int after = 0;
                if (ops && ops->get_protection &&
                    ops->get_protection(ops->user, (uintptr_t)slot & ~((uintptr_t)ps - 1u),
                                        &after)) {
                    int basic = PROT_READ | PROT_WRITE | PROT_EXEC;
                    ASSERT_TRUE((after & ~basic) ==
                                        (g_cross_tree_before & ~basic) &&
                                    (after & basic) == PROT_READ,
                                "loader.ifunc_cross_page.protection_tree_preserved");
                }
            }
        }
        ASSERT_EQ(call_i0(w, h, "cross_call"), 55,
                  "loader.ifunc_cross_page.call");
        weft_dlclose(w, h);
    }
    (void)weft_unregister_hostfunc(w, (const void *)&cross_protect_host,
                                   "weft_cross_protect");
    g_cross_ctx = NULL;
    weft_unload(w);
    return weft_test_failures == before ? 0 : 1;
#endif
}

static int case_ifunc_resolver_reentry(void)
{
#if !WEFT_HAVE_IFUNC
    loader_case_skip("toolchain lacks IFUNC support");
    return 0;
#else
    weft_ctx *w;
    void *h;
    char path[PATH_MAX];
    char target[PATH_MAX];
    int before = weft_test_failures;

    snprintf(path, sizeof(path), "%s/ifunc/libguest_ifunc_reentry.so",
             g_fixture_dir);
    snprintf(target, sizeof(target), "%s/libguest_dep.so", g_fixture_dir);
    if (!file_readable(path) || !file_readable(target)) {
        TEST_FAIL("loader.ifunc_resolver_reentry.fixture",
                  "fixture missing: %s or %s", path, target);
        return 1;
    }
    w = weft_load(NULL);
    if (w == NULL)
        return 1;
    g_reentry_ctx = w;
    snprintf(g_reentry_target, sizeof(g_reentry_target), "%s", target);
    g_reentry_calls = 0;
    ASSERT_EQ(weft_register_hostfunc(w, (const void *)&reentry_probe_host,
                                     "weft_reentry_probe", "iFv"),
              WEFT_OK, "loader.ifunc_resolver_reentry.register");
    h = weft_dlopen(w, path, RTLD_NOW);
    if (h == NULL) {
        const char *derr = weft_dlerror(w);
        TEST_FAIL("loader.ifunc_resolver_reentry.dlopen", "dlopen failed: %s",
                  derr ? derr : "(no dlerror)");
    } else {
        ASSERT_EQ(call_i0(w, h, "reentry_call"), 88,
                  "loader.ifunc_resolver_reentry.call");
        ASSERT_TRUE(g_reentry_calls >= 1,
                    "loader.ifunc_resolver_reentry.probe_called");
        weft_dlclose(w, h);
    }
    (void)weft_unregister_hostfunc(w, (const void *)&reentry_probe_host,
                                   "weft_reentry_probe");
    g_reentry_ctx = NULL;
    g_reentry_target[0] = '\0';
    weft_unload(w);
    return weft_test_failures == before ? 0 : 1;
#endif
}

static int copy_file_raw(const char *src, const char *dst)
{
    FILE *in = fopen(src, "rb");
    FILE *out;
    unsigned char buf[8192];
    size_t n;
    if (in == NULL)
        return 0;
    out = fopen(dst, "wb");
    if (out == NULL) {
        fclose(in);
        return 0;
    }
    while ((n = fread(buf, 1, sizeof(buf), in)) > 0) {
        if (fwrite(buf, 1, n, out) != n) {
            fclose(in);
            fclose(out);
            return 0;
        }
    }
    fclose(in);
    return fclose(out) == 0;
}

static int case_elf_sstrip_ifunc_and_version(void)
{
    weft_ctx *w;
    void *h;
    char sdir[PATH_MAX];
    char src[PATH_MAX];
    char dst[PATH_MAX];
    char dst_dep[PATH_MAX];
    const char *err;
    int before = weft_test_failures;

#if !WEFT_HAVE_IFUNC
    loader_case_skip("toolchain lacks IFUNC support");
    return 0;
#else
    snprintf(sdir, sizeof(sdir), "%s/sstrip_ifunc", g_run_tmpdir);
    if (mkdir(sdir, 0700) != 0 && errno != EEXIST) {
        TEST_FAIL("loader.elf_sstrip_ifunc.mkdir", "mkdir failed: %s",
                  strerror(errno));
        return 1;
    }
    snprintf(dst_dep, sizeof(dst_dep), "%s/libguest_ifunc_dep.so", sdir);
    snprintf(dst, sizeof(dst), "%s/libguest_ifunc_ss_parent.so", sdir);
    snprintf(src, sizeof(src), "%s/ifunc/libguest_ifunc_dep.so",
             g_fixture_dir);
    if (!file_readable(src) ||
        !write_sstrip_copy(src, dst_dep)) {
        TEST_FAIL("loader.elf_sstrip_ifunc.fixture",
                  "could not create sstrip dep copy from %s", src);
        return 1;
    }
    snprintf(src, sizeof(src), "%s/ifunc/libguest_ifunc_ss_parent.so",
             g_fixture_dir);
    if (!file_readable(src) || !write_sstrip_copy(src, dst)) {
        TEST_FAIL("loader.elf_sstrip_ifunc.fixture",
                  "could not create sstrip parent copy from %s", src);
        return 1;
    }
    w = weft_load(NULL);
    if (w == NULL)
        return 1;
    h = weft_dlopen(w, dst, RTLD_NOW);
    if (h == NULL) {
        err = weft_dlerror(w);
        TEST_FAIL("loader.elf_sstrip_ifunc.dlopen", "dlopen failed: %s",
                  err ? err : "(no dlerror)");
    } else {
        ASSERT_EQ(call_i0(w, h, "ss_parent_call_ifunc"), 77,
                  "loader.elf_sstrip_ifunc.call");
        weft_dlclose(w, h);
    }
    weft_unload(w);
#endif

#if WEFT_HAVE_SYMBOL_VERSION && WEFT_HAVE_VERSION_MISSING_FIXTURE
    snprintf(sdir, sizeof(sdir), "%s/sstrip_version", g_run_tmpdir);
    if (mkdir(sdir, 0700) == 0 || errno == EEXIST) {
        snprintf(dst_dep, sizeof(dst_dep), "%s/libguest_dep_b.so", sdir);
        snprintf(dst, sizeof(dst), "%s/libguest_ver_missing.so", sdir);
        snprintf(src, sizeof(src), "%s/libguest_dep_b.so", g_fixture_dir);
        if (file_readable(src) && copy_file_raw(src, dst_dep)) {
            snprintf(src, sizeof(src), "%s/libguest_ver_missing.so",
                     g_fixture_dir);
            if (file_readable(src) && write_sstrip_copy(src, dst)) {
                w = weft_load(NULL);
                if (w != NULL) {
                    h = weft_dlopen(w, dst, RTLD_NOW);
                    ASSERT_NULL(h,
                                "loader.elf_sstrip_version.returns_null");
                    err = weft_dlerror(w);
                    ASSERT_TRUE(err != NULL && err[0] != '\0' &&
                                    (strstr(err, "WEFT_2.0") != NULL ||
                                     strstr(err, "version") != NULL ||
                                     strstr(err, "dep_b_versioned") != NULL),
                                "loader.elf_sstrip_version.error_mentions_version");
                    weft_unload(w);
                }
            }
        }
    }
#endif
    return weft_test_failures == before ? 0 : 1;
}

static int case_dlclose_dependency_and_stub_ownership(void)
{
    char evt[512];
    char path_a[PATH_MAX];
    char path_b[PATH_MAX];
    char logbuf[512];
    weft_ctx *w;
    void *h_a;
    void *h_b;
    void *stub_a;
    void *stub_b;
    fn_v call_a;
    fn_v call_b;
    int before = weft_test_failures;

    if (event_log_begin(evt, sizeof(evt)) != 0) {
        TEST_FAIL("loader.dlclose_dependency", "cannot create event log");
        return 1;
    }
    snprintf(path_a, sizeof(path_a), "%s/libguest_dep.so", g_fixture_dir);
    snprintf(path_b, sizeof(path_b), "%s/libguest_dep_b.so", g_fixture_dir);
    if (!file_readable(path_a) || !file_readable(path_b)) {
        TEST_FAIL("loader.dlclose_dependency.fixture", "fixtures missing");
        event_log_end(evt);
        return 1;
    }
    w = weft_load(NULL);
    if (w == NULL) {
        event_log_end(evt);
        return 1;
    }
    h_b = weft_dlopen(w, path_b, RTLD_NOW);
    h_a = weft_dlopen(w, path_a, RTLD_NOW);
    ASSERT_NOT_NULL(h_b, "loader.dlclose_dependency.open_b");
    ASSERT_NOT_NULL(h_a, "loader.dlclose_dependency.open_a");
    if (h_a == NULL || h_b == NULL) {
        weft_unload(w);
        event_log_end(evt);
        return 1;
    }
    stub_b = weft_dlsym_with_signature(w, h_b, "dep_b_value", "iFv");
    stub_a = weft_dlsym_with_signature(w, h_a, "dep_call_b", "iFv");
    ASSERT_NOT_NULL(stub_b, "loader.dlclose_dependency.stub_b");
    ASSERT_NOT_NULL(stub_a, "loader.dlclose_dependency.stub_a");
    memcpy(&call_b, &stub_b, sizeof(call_b));
    memcpy(&call_a, &stub_a, sizeof(call_a));
    if (call_b != NULL)
        ASSERT_EQ(call_b(), 41, "loader.dlclose_dependency.call_b");
    if (call_a != NULL)
        ASSERT_EQ(call_a(), 42, "loader.dlclose_dependency.call_a");

    /* Close explicit B handle while A still depends on B: B stays mapped and
     * A's call stub must remain usable; B-owned stub safe-fails. */
    ASSERT_EQ(weft_dlclose(w, h_b), 0, "loader.dlclose_dependency.close_b");
    if (call_a != NULL)
        ASSERT_EQ(call_a(), 42,
                  "loader.dlclose_dependency.a_stub_after_b_close");
    if (call_b != NULL)
        ASSERT_TRUE(call_b() != 41,
                    "loader.dlclose_dependency.b_stub_invalidated");
    if (event_log_read(evt, logbuf, sizeof(logbuf)) >= 0)
        ASSERT_STREQ(logbuf, "BA",
                     "loader.dlclose_dependency.no_fini_while_a_holds_b");

    ASSERT_EQ(weft_dlclose(w, h_a), 0, "loader.dlclose_dependency.close_a");
    if (call_a != NULL)
        ASSERT_TRUE(call_a() != 42,
                    "loader.dlclose_dependency.a_stub_invalidated");
    if (event_log_read(evt, logbuf, sizeof(logbuf)) >= 0) {
        size_t len = strlen(logbuf);
        ASSERT_TRUE(len >= 2 && strcmp(logbuf + len - 2, "ab") == 0,
                    "loader.dlclose_dependency.dtors_after_last_ref");
    }
    weft_unload(w);
    event_log_end(evt);
    return weft_test_failures == before ? 0 : 1;
}

static int log_has_atfork_events(const char *path, char *out, size_t outcap)
{
    if (event_log_read(path, out, outcap) < 0)
        return 0;
    return strchr(out, 'p') != NULL && strchr(out, 'P') != NULL &&
           strchr(out, 'C') != NULL;
}

static int case_global_stub_shared_dependency(void)
{
    char path_a[PATH_MAX];
    char path_b[PATH_MAX];
    weft_ctx *w;
    void *h_a;
    void *h_b;
    void *stub;
    fn_v call;
    int before = weft_test_failures;

    if (fixture_path(path_a, sizeof(path_a), "libguest_dep.so") != 0 ||
        fixture_path(path_b, sizeof(path_b), "libguest_dep_b.so") != 0) {
        TEST_FAIL("loader.global_stub_shared_dependency.fixture",
                  "fixtures missing");
        return 1;
    }
    w = weft_load(NULL);
    if (w == NULL)
        return 1;
    h_b = weft_dlopen(w, path_b, RTLD_NOW | RTLD_GLOBAL);
    h_a = weft_dlopen(w, path_a, RTLD_NOW);
    if (h_b == NULL || h_a == NULL) {
        TEST_FAIL("loader.global_stub_shared_dependency",
                  "dlopen failed: %s",
                  weft_dlerror(w) ? weft_dlerror(w) : "(null)");
        weft_unload(w);
        return 1;
    }
    stub = weft_dlsym_with_signature(w, RTLD_DEFAULT, "dep_b_value", "iFv");
    ASSERT_NOT_NULL(stub, "loader.global_stub_shared_dependency.stub");
    if (stub == NULL) {
        weft_unload(w);
        return 1;
    }
    memcpy(&call, &stub, sizeof(call));
    ASSERT_EQ(call(), 41, "loader.global_stub_shared_dependency.call");
    /* Closing the explicit B handle must not invalidate a global stub while
     * A's dependency keeps the target ELF mapped. */
    ASSERT_EQ(weft_dlclose(w, h_b), 0,
              "loader.global_stub_shared_dependency.close_b");
    ASSERT_EQ(call(), 41,
              "loader.global_stub_shared_dependency.stub_after_b_close");
    ASSERT_EQ(weft_dlclose(w, h_a), 0,
              "loader.global_stub_shared_dependency.close_a");
    ASSERT_TRUE(call() != 41,
                "loader.global_stub_shared_dependency.stub_final_invalidated");
    weft_unload(w);
    return weft_test_failures == before ? 0 : 1;
}

static int loader_global_probe_host(int x)
{
    return x + 7;
}

static int case_global_hostfunc_and_pseudo_stub(void)
{
    char path_dep[PATH_MAX];
    weft_ctx *w;
    void *h, *g;
    void *s_def_host, *s_p_guest, *s_p_host, *s_h, *s_g;
    fn_v call_v;
    int (*call_i)(int);
    int before = weft_test_failures;

    if (fixture_path(path_dep, sizeof(path_dep), "libguest_dep.so") != 0) {
        TEST_FAIL("loader.global_hostfunc_pseudo.fixture", "fixture missing");
        return 1;
    }
    w = weft_load(NULL);
    if (!w)
        return 1;
    ASSERT_EQ(weft_register_hostfunc(w,
                                     (const void *)&loader_global_probe_host,
                                     "global_probe_host", "iFi"),
              WEFT_OK, "loader.global_hostfunc_pseudo.register");
    h = weft_dlopen(w, path_dep, RTLD_NOW | RTLD_GLOBAL);
    ASSERT_NOT_NULL(h, "loader.global_hostfunc_pseudo.open_h");
    if (!h) {
        weft_unload(w);
        return 1;
    }
    s_def_host = weft_dlsym_with_signature(w, RTLD_DEFAULT,
                                           "global_probe_host", "iFi");
    ASSERT_NOT_NULL(s_def_host, "loader.global_hostfunc_pseudo.default_host");
    if (s_def_host == NULL) {
        weft_unload(w);
        return 1;
    }
    memcpy(&call_i, &s_def_host, sizeof(call_i));
    ASSERT_EQ(call_i(5), 12, "loader.global_hostfunc_pseudo.default_call");
    g = weft_dlopen(w, NULL, RTLD_NOW);
    ASSERT_NOT_NULL(g, "loader.global_hostfunc_pseudo.open_pseudo");
    if (!g) {
        weft_unload(w);
        return 1;
    }
    s_p_guest = weft_dlsym_with_signature(w, g, "dep_call_b", "iFv");
    s_p_host = weft_dlsym_with_signature(w, g, "global_probe_host", "iFi");
    ASSERT_NOT_NULL(s_p_guest, "loader.global_hostfunc_pseudo.pseudo_guest");
    ASSERT_NOT_NULL(s_p_host, "loader.global_hostfunc_pseudo.pseudo_host");
    if (s_p_guest != NULL) {
        memcpy(&call_v, &s_p_guest, sizeof(call_v));
        ASSERT_EQ(call_v(), 42,
                  "loader.global_hostfunc_pseudo.pseudo_guest_call");
    }
    if (s_p_host != NULL) {
        memcpy(&call_i, &s_p_host, sizeof(call_i));
        ASSERT_EQ(call_i(5), 12,
                  "loader.global_hostfunc_pseudo.pseudo_host_call");
    }
    ASSERT_EQ(weft_dlclose(w, g), WEFT_OK,
              "loader.global_hostfunc_pseudo.close_pseudo");
    if (s_p_guest != NULL) {
        memcpy(&call_v, &s_p_guest, sizeof(call_v));
        ASSERT_TRUE(call_v() != 42,
                    "loader.global_hostfunc_pseudo.pseudo_guest_invalidated");
    }
    if (s_p_host != NULL) {
        memcpy(&call_i, &s_p_host, sizeof(call_i));
        ASSERT_TRUE(call_i(5) != 12,
                    "loader.global_hostfunc_pseudo.pseudo_host_invalidated");
    }
    memcpy(&call_i, &s_def_host, sizeof(call_i));
    ASSERT_EQ(call_i(5), 12,
              "loader.global_hostfunc_pseudo.default_survives_pseudo_close");
    s_h = weft_dlsym_with_signature(w, h, "dep_call_b", "iFv");
    s_g = weft_dlsym_with_signature(w, RTLD_DEFAULT, "dep_call_b", "iFv");
    ASSERT_NOT_NULL(s_h, "loader.global_hostfunc_pseudo.explicit_after");
    ASSERT_NOT_NULL(s_g, "loader.global_hostfunc_pseudo.global_after");
    if (s_h != NULL) {
        memcpy(&call_v, &s_h, sizeof(call_v));
        ASSERT_EQ(call_v(), 42,
                  "loader.global_hostfunc_pseudo.explicit_after_call");
    }
    if (s_g != NULL) {
        memcpy(&call_v, &s_g, sizeof(call_v));
        ASSERT_EQ(call_v(), 42,
                  "loader.global_hostfunc_pseudo.global_after_call");
    }
    ASSERT_EQ(weft_dlclose(w, h), WEFT_OK,
              "loader.global_hostfunc_pseudo.close_h");
    if (s_h != NULL) {
        memcpy(&call_v, &s_h, sizeof(call_v));
        ASSERT_TRUE(call_v() != 42,
                    "loader.global_hostfunc_pseudo.explicit_invalidated");
    }
    if (s_g != NULL) {
        memcpy(&call_v, &s_g, sizeof(call_v));
        ASSERT_TRUE(call_v() != 42,
                    "loader.global_hostfunc_pseudo.global_invalidated");
    }
    memcpy(&call_i, &s_def_host, sizeof(call_i));
    ASSERT_EQ(call_i(5), 12,
              "loader.global_hostfunc_pseudo.default_host_remains");
    weft_unload(w);
    return weft_test_failures == before ? 0 : 1;
}

/* Real-E2E stale-stub lifetime across final weft_unload: explicit handle,
 * RTLD_DEFAULT global, pseudo handle (dlopen(NULL)) and ownerless hostfunc
 * stubs must all safe-fail after the context is unloaded, without crashing or
 * entering unmapped code. */
static int case_unload_stub_lifetime(void)
{
    char path_dep[PATH_MAX];
    weft_ctx *w;
    void *h, *g;
    void *s_explicit, *s_default, *s_pseudo, *s_host;
    fn_v call_v;
    int (*call_i)(int);
    int before = weft_test_failures;

    if (fixture_path(path_dep, sizeof(path_dep), "libguest_dep.so") != 0) {
        TEST_FAIL("loader.unload_stub_lifetime.fixture", "fixture missing");
        return 1;
    }
    w = weft_load(NULL);
    if (!w)
        return 1;
    ASSERT_EQ(weft_register_hostfunc(w,
                                     (const void *)&loader_global_probe_host,
                                     "global_probe_host", "iFi"),
              WEFT_OK, "loader.unload_stub_lifetime.register");
    h = weft_dlopen(w, path_dep, RTLD_NOW | RTLD_GLOBAL);
    ASSERT_NOT_NULL(h, "loader.unload_stub_lifetime.open_h");
    g = weft_dlopen(w, NULL, RTLD_NOW);
    ASSERT_NOT_NULL(g, "loader.unload_stub_lifetime.open_pseudo");
    if (!h || !g) {
        weft_unload(w);
        return weft_test_failures == before ? 0 : 1;
    }
    s_explicit = weft_dlsym_with_signature(w, h, "dep_call_b", "iFv");
    s_default = weft_dlsym_with_signature(w, RTLD_DEFAULT, "dep_call_b", "iFv");
    s_pseudo = weft_dlsym_with_signature(w, g, "dep_call_b", "iFv");
    s_host = weft_dlsym_with_signature(w, RTLD_DEFAULT, "global_probe_host",
                                       "iFi");
    ASSERT_NOT_NULL(s_explicit, "loader.unload_stub_lifetime.explicit_stub");
    ASSERT_NOT_NULL(s_default, "loader.unload_stub_lifetime.default_stub");
    ASSERT_NOT_NULL(s_pseudo, "loader.unload_stub_lifetime.pseudo_stub");
    ASSERT_NOT_NULL(s_host, "loader.unload_stub_lifetime.host_stub");
    if (s_explicit) {
        memcpy(&call_v, &s_explicit, sizeof(call_v));
        ASSERT_EQ(call_v(), 42, "loader.unload_stub_lifetime.explicit_before");
    }
    if (s_default) {
        memcpy(&call_v, &s_default, sizeof(call_v));
        ASSERT_EQ(call_v(), 42, "loader.unload_stub_lifetime.default_before");
    }
    if (s_pseudo) {
        memcpy(&call_v, &s_pseudo, sizeof(call_v));
        ASSERT_EQ(call_v(), 42, "loader.unload_stub_lifetime.pseudo_before");
    }
    if (s_host) {
        memcpy(&call_i, &s_host, sizeof(call_i));
        ASSERT_EQ(call_i(5), 12, "loader.unload_stub_lifetime.host_before");
    }

    ASSERT_EQ(weft_unload(w), WEFT_OK, "loader.unload_stub_lifetime.unload");
    for (int round = 0; round < 2; ++round) {
        if (s_explicit) {
            memcpy(&call_v, &s_explicit, sizeof(call_v));
            ASSERT_TRUE(call_v() != 42,
                        "loader.unload_stub_lifetime.explicit_invalidated");
        }
        if (s_default) {
            memcpy(&call_v, &s_default, sizeof(call_v));
            ASSERT_TRUE(call_v() != 42,
                        "loader.unload_stub_lifetime.default_invalidated");
        }
        if (s_pseudo) {
            memcpy(&call_v, &s_pseudo, sizeof(call_v));
            ASSERT_TRUE(call_v() != 42,
                        "loader.unload_stub_lifetime.pseudo_invalidated");
        }
        if (s_host) {
            memcpy(&call_i, &s_host, sizeof(call_i));
            ASSERT_TRUE(call_i(5) != 12,
                        "loader.unload_stub_lifetime.host_invalidated");
        }
    }
    return weft_test_failures == before ? 0 : 1;
}

static int case_dlclose_ranges_oom_failclosed(void)
{
    char path_a[PATH_MAX];
    char path_b[PATH_MAX];
    weft_ctx *w;
    void *h_a, *h_b;
    void *s_global, *s_a, *s_b;
    fn_v call;
    int before = weft_test_failures;

    if (fixture_path(path_a, sizeof(path_a), "libguest_dep.so") != 0 ||
        fixture_path(path_b, sizeof(path_b), "libguest_dep_b.so") != 0) {
        TEST_FAIL("loader.dlclose_ranges_oom.fixture", "fixtures missing");
        return 1;
    }
    w = weft_load(NULL);
    if (!w)
        return 1;
    h_b = weft_dlopen(w, path_b, RTLD_NOW);
    h_a = weft_dlopen(w, path_a, RTLD_NOW | RTLD_GLOBAL);
    if (!h_b || !h_a) {
        TEST_FAIL("loader.dlclose_ranges_oom", "dlopen failed");
        weft_unload(w);
        return 1;
    }
    s_global = weft_dlsym_with_signature(w, RTLD_DEFAULT, "dep_call_b",
                                         "iFv");
    s_a = weft_dlsym_with_signature(w, h_a, "dep_call_b", "iFv");
    s_b = weft_dlsym_with_signature(w, h_b, "dep_b_value", "iFv");
    ASSERT_NOT_NULL(s_global, "loader.dlclose_ranges_oom.global_stub");
    ASSERT_NOT_NULL(s_a, "loader.dlclose_ranges_oom.explicit_stub");
    ASSERT_NOT_NULL(s_b, "loader.dlclose_ranges_oom.other_stub");
    if (s_b != NULL) {
        memcpy(&call, &s_b, sizeof(call));
        ASSERT_EQ(call(), 41, "loader.dlclose_ranges_oom.other_call");
    }
    setenv("WEFT_TEST_FORCE_OOM_DLCLOSE_RANGES", "1", 1);
    int drc = weft_dlclose(w, h_a);
    unsetenv("WEFT_TEST_FORCE_OOM_DLCLOSE_RANGES");
    ASSERT_EQ(drc, WEFT_OK, "loader.dlclose_ranges_oom.close_a");
    if (s_global != NULL) {
        memcpy(&call, &s_global, sizeof(call));
        ASSERT_TRUE(call() != 42,
                    "loader.dlclose_ranges_oom.global_invalidated");
    }
    if (s_a != NULL) {
        memcpy(&call, &s_a, sizeof(call));
        ASSERT_TRUE(call() != 42,
                    "loader.dlclose_ranges_oom.explicit_invalidated");
    }
    if (s_b != NULL) {
        memcpy(&call, &s_b, sizeof(call));
        ASSERT_EQ(call(), 41,
                  "loader.dlclose_ranges_oom.unrelated_stub_survives");
    }
    ASSERT_EQ(weft_dlclose(w, h_b), WEFT_OK,
              "loader.dlclose_ranges_oom.close_b");
    weft_unload(w);

    /* Capacity-change fail-closed: first range query under-reports capacity,
     * second query observes more ranges than capacity -> all global stubs
     * must be conservatively invalidated before commit. */
    w = weft_load(NULL);
    if (!w)
        return 1;
    h_a = weft_dlopen(w, path_a, RTLD_NOW | RTLD_GLOBAL);
    if (!h_a) {
        TEST_FAIL("loader.dlclose_ranges_mismatch", "dlopen failed");
        weft_unload(w);
        return 1;
    }
    s_global = weft_dlsym_with_signature(w, RTLD_DEFAULT, "dep_call_b",
                                         "iFv");
    ASSERT_NOT_NULL(s_global, "loader.dlclose_ranges_mismatch.global_stub");
    if (s_global != NULL) {
        memcpy(&call, &s_global, sizeof(call));
        ASSERT_EQ(call(), 42, "loader.dlclose_ranges_mismatch.call_before");
    }
    setenv("WEFT_TEST_FORCE_DLCLOSE_RANGES_MISMATCH", "1", 1);
    drc = weft_dlclose(w, h_a);
    unsetenv("WEFT_TEST_FORCE_DLCLOSE_RANGES_MISMATCH");
    ASSERT_EQ(drc, WEFT_OK, "loader.dlclose_ranges_mismatch.close_a");
    if (s_global != NULL) {
        memcpy(&call, &s_global, sizeof(call));
        ASSERT_TRUE(call() != 42,
                    "loader.dlclose_ranges_mismatch.global_invalidated");
    }
    weft_unload(w);
    return weft_test_failures == before ? 0 : 1;
}

static int case_hostdata_runtime_mappings(void)
{
    char path_b[PATH_MAX];
    weft_ctx *w;
    void *h, *g;
    void *s_static, *s_mmap, *s_heap, *s_mmap_p, *s_heap_p;
    void *s_prot, *s_unmapped;
    static int static_data = 11;
    size_t sz = 1 << 20;
    size_t psz = 2 * 4096;
    void *mapping = MAP_FAILED;
    void *heap = NULL;
    void *prot_none = MAP_FAILED;
    void *unmapped = MAP_FAILED;
    int before = weft_test_failures;

    if (fixture_path(path_b, sizeof(path_b), "libguest_dep_b.so") != 0) {
        TEST_FAIL("loader.hostdata_runtime.fixture", "fixture missing");
        return 1;
    }
    w = weft_load(NULL);
    if (!w)
        return 1;
    h = weft_dlopen(w, path_b, RTLD_NOW);
    if (!h) {
        TEST_FAIL("loader.hostdata_runtime", "dlopen failed");
        weft_unload(w);
        return 1;
    }
    mapping = mmap(NULL, sz, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    heap = malloc(sz);
    prot_none = mmap(NULL, psz, PROT_NONE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    unmapped = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mapping == MAP_FAILED || !heap || prot_none == MAP_FAILED ||
        unmapped == MAP_FAILED) {
        TEST_FAIL("loader.hostdata_runtime", "host mapping setup failed");
        if (mapping != MAP_FAILED)
            munmap(mapping, sz);
        if (prot_none != MAP_FAILED)
            munmap(prot_none, psz);
        if (unmapped != MAP_FAILED)
            munmap(unmapped, 4096);
        free(heap);
        weft_unload(w);
        return 1;
    }
    memset(mapping, 0, 64);
    memset(heap, 0, 64);
    if (unmapped != MAP_FAILED) {
        munmap(unmapped, 4096);
        unmapped = MAP_FAILED;
    }
    ASSERT_EQ(weft_register_hostdata(w, &static_data, "r7_static_data"),
              WEFT_OK, "loader.hostdata_runtime.reg_static");
    ASSERT_EQ(weft_register_hostdata(w, mapping, "r7_mmap_data"),
              WEFT_OK, "loader.hostdata_runtime.reg_mmap");
    ASSERT_EQ(weft_register_hostdata(w, heap, "r7_heap_data"),
              WEFT_OK, "loader.hostdata_runtime.reg_heap");
    ASSERT_EQ(weft_register_hostdata(w, prot_none, "r7_prot_none_data"),
              WEFT_OK, "loader.hostdata_runtime.reg_prot");
    g = weft_dlopen(w, NULL, RTLD_NOW);
    ASSERT_NOT_NULL(g, "loader.hostdata_runtime.pseudo");
    s_static = weft_dlsym_with_signature(w, RTLD_DEFAULT, "r7_static_data",
                                         "iFv");
    s_mmap = weft_dlsym_with_signature(w, RTLD_DEFAULT, "r7_mmap_data",
                                       "iFv");
    s_heap = weft_dlsym_with_signature(w, RTLD_DEFAULT, "r7_heap_data",
                                       "iFv");
    s_mmap_p = weft_dlsym_with_signature(w, g, "r7_mmap_data", "iFv");
    s_heap_p = weft_dlsym_with_signature(w, g, "r7_heap_data", "iFv");
    s_prot = weft_dlsym_with_signature(w, RTLD_DEFAULT, "r7_prot_none_data",
                                       "iFv");
    /* Unmap a fresh page immediately before the negative lookup so no later
     * mapping can reuse the address unnoticed. */
    void *dead = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (dead != MAP_FAILED) {
        (void)munmap(dead, 4096);
    }
    ASSERT_EQ(weft_register_hostdata(w, dead, "r7_unmapped_data"),
              WEFT_OK, "loader.hostdata_runtime.reg_unmapped");
    s_unmapped = weft_dlsym_with_signature(w, RTLD_DEFAULT,
                                           "r7_unmapped_data", "iFv");
    ASSERT_NOT_NULL(s_static, "loader.hostdata_runtime.static");
    ASSERT_NOT_NULL(s_mmap, "loader.hostdata_runtime.mmap");
    ASSERT_NOT_NULL(s_heap, "loader.hostdata_runtime.heap");
    ASSERT_NOT_NULL(s_mmap_p, "loader.hostdata_runtime.mmap_pseudo");
    ASSERT_NOT_NULL(s_heap_p, "loader.hostdata_runtime.heap_pseudo");
    ASSERT_NULL(s_prot, "loader.hostdata_runtime.prot_none_rejected");
    ASSERT_NULL(s_unmapped, "loader.hostdata_runtime.unmapped_rejected");
    ASSERT_EQ(weft_dlclose(w, g), WEFT_OK, "loader.hostdata_runtime.close_p");
    ASSERT_EQ(weft_dlclose(w, h), WEFT_OK, "loader.hostdata_runtime.close_h");
    weft_unload(w);
    munmap(mapping, sz);
    munmap(prot_none, psz);
    free(heap);
    (void)unmapped;
    return weft_test_failures == before ? 0 : 1;
}

struct wrapped_block_arg {
    int (*fn)(int, int, const void *, void *);
    struct timespec ts;
    int ret;
    volatile int entered;
};

static void *wrapped_block_worker(void *opaque)
{
    struct wrapped_block_arg *a = (struct wrapped_block_arg *)opaque;
    a->entered = 1;
    /* CLOCK_MONOTONIC=1, flags=0; blocks inside the wrapped librt bridge. */
    a->ret = a->fn(1, 0, &a->ts, NULL);
    return NULL;
}

struct wrapped_close_arg {
    weft_ctx *w;
    void *h;
    int rc;
    volatile int done;
};

static void *wrapped_close_worker(void *opaque)
{
    struct wrapped_close_arg *a = (struct wrapped_close_arg *)opaque;
    a->rc = weft_dlclose(a->w, a->h);
    a->done = 1;
    return NULL;
}

static int case_wrapped_final_close_quiesce(void)
{
    weft_ctx *w;
    void *h, *s_exp, *s_glob, *s_sleep;
    int (*mq_unlink_fn)(const char *) = NULL;
    int (*clock_sleep_fn)(int, int, const void *, void *) = NULL;
    pthread_t block_tid, close_tid;
    struct wrapped_block_arg ba;
    struct wrapped_close_arg ca;
    int before = weft_test_failures;

    w = weft_load(NULL);
    if (!w)
        return 1;
    h = weft_dlopen(w, "librt.so.1", RTLD_NOW | RTLD_GLOBAL);
    if (!h) {
        loader_case_skip("wrapped librt.so.1 unavailable on host");
        weft_unload(w);
        return 0;
    }
    s_exp = weft_dlsym_with_signature(w, h, "mq_unlink", "iFp");
    s_glob = weft_dlsym_with_signature(w, RTLD_DEFAULT, "mq_unlink", "iFp");
    s_sleep = weft_dlsym_with_signature(w, h, "clock_nanosleep", "iFiipp");
    ASSERT_NOT_NULL(s_exp, "loader.wrapped_quiesce.explicit_stub");
    ASSERT_NOT_NULL(s_glob, "loader.wrapped_quiesce.global_stub");
    ASSERT_NOT_NULL(s_sleep, "loader.wrapped_quiesce.sleep_stub");
    if (s_exp != NULL) {
        memcpy(&mq_unlink_fn, &s_exp, sizeof(mq_unlink_fn));
        ASSERT_TRUE(mq_unlink_fn("/weft-no-such-mqueue") != 0,
                    "loader.wrapped_quiesce.call_before");
    }
    if (s_glob != NULL) {
        int (*glob_fn)(const char *) = NULL;
        memcpy(&glob_fn, &s_glob, sizeof(glob_fn));
        ASSERT_TRUE(glob_fn("/weft-no-such-mqueue") != 0,
                    "loader.wrapped_quiesce.global_call_before");
    }
    if (s_sleep != NULL)
        memcpy(&clock_sleep_fn, &s_sleep, sizeof(clock_sleep_fn));

    memset(&ba, 0, sizeof(ba));
    ba.fn = clock_sleep_fn;
    ba.ts.tv_sec = 0;
    ba.ts.tv_nsec = 400 * 1000 * 1000L;
    if (pthread_create(&block_tid, NULL, wrapped_block_worker, &ba) != 0) {
        TEST_FAIL("loader.wrapped_quiesce", "pthread_create block failed");
        weft_unload(w);
        return 1;
    }
    for (int i = 0; i < 300 && !ba.entered; ++i)
        usleep(1000);
    usleep(100000); /* let the wrapped sleep enter its host call */
    memset(&ca, 0, sizeof(ca));
    ca.w = w;
    ca.h = h;
    ca.rc = -999;
    if (pthread_create(&close_tid, NULL, wrapped_close_worker, &ca) != 0) {
        TEST_FAIL("loader.wrapped_quiesce", "pthread_create close failed");
        pthread_join(block_tid, NULL);
        weft_unload(w);
        return 1;
    }
    usleep(100000);
    /* While the wrapped call is active, final close must wait (not unmap the
     * bridge); once the call completes close commits and stubs invalidate. */
    ASSERT_TRUE(ca.done == 0, "loader.wrapped_quiesce.close_waits_active");
    pthread_join(block_tid, NULL);
    pthread_join(close_tid, NULL);
    if (ca.rc == WEFT_ERR_BUSY)
        ca.rc = weft_dlclose(w, h);
    ASSERT_EQ(ca.rc, WEFT_OK, "loader.wrapped_quiesce.close_a");
    if (s_exp != NULL) {
        memcpy(&mq_unlink_fn, &s_exp, sizeof(mq_unlink_fn));
        ASSERT_EQ(mq_unlink_fn("/weft-no-such-mqueue"), 0,
                  "loader.wrapped_quiesce.explicit_invalidated");
    }
    if (s_glob != NULL) {
        int (*glob_fn)(const char *) = NULL;
        memcpy(&glob_fn, &s_glob, sizeof(glob_fn));
        ASSERT_EQ(glob_fn("/weft-no-such-mqueue"), 0,
                  "loader.wrapped_quiesce.global_invalidated");
    }
    weft_unload(w);
    return weft_test_failures == before ? 0 : 1;
}

/* r8 path alias canonicalization: a bare soname resolved through
 * library_paths while the full-path handle is closing must be treated as the
 * same pending open and make close return BUSY without tombstoning stubs. */
static weft_ctx *g_alias_w;
static pthread_mutex_t g_alias_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_alias_cv = PTHREAD_COND_INITIALIZER;
static int g_alias_calls;
static int g_alias_entered;
static int g_alias_release;
static int g_alias_block;

static int alias_block_host(int x)
{
    pthread_mutex_lock(&g_alias_mu);
    g_alias_calls++;
    if (g_alias_block) {
        g_alias_entered = 1;
        pthread_cond_broadcast(&g_alias_cv);
        while (!g_alias_release)
            pthread_cond_wait(&g_alias_cv, &g_alias_mu);
    }
    pthread_mutex_unlock(&g_alias_mu);
    return x + 1;
}

struct alias_open_arg {
    weft_ctx *w;
    const char *name;
    void *handle;
};

static void *alias_open_worker(void *opaque)
{
    struct alias_open_arg *a = (struct alias_open_arg *)opaque;
    a->handle = weft_dlopen(a->w, a->name, RTLD_NOW);
    return NULL;
}

static int case_path_alias_close_busy(void)
{
#if !WEFT_HAVE_IFUNC
    loader_case_skip("toolchain lacks IFUNC support");
    return 0;
#else
    char path[PATH_MAX];
    char dir[PATH_MAX];
    char link_path[PATH_MAX];
    char *slash;
    weft_ctx *w;
    weft_config cfg;
    void *h, *h2;
    pthread_t th;
    struct alias_open_arg arg;
    int before = weft_test_failures;

    if (fixture_path(path, sizeof(path), "libguest_alias.so") != 0 ||
        access(path, R_OK) != 0) {
        loader_case_skip("alias IFUNC fixture unavailable");
        return 0;
    }
    snprintf(dir, sizeof(dir), "%s", path);
    slash = strrchr(dir, '/');
    if (!slash) {
        TEST_FAIL("loader.path_alias_close_busy", "fixture has no directory");
        return 1;
    }
    *slash = '\0';

    memset(&cfg, 0, sizeof(cfg));
    cfg.struct_size = sizeof(cfg);
    cfg.abi_version = WEFT_ABI_VERSION;
    cfg.dynarec = -1;
    cfg.library_paths = dir;
    w = weft_load(&cfg);
    if (!w)
        return 1;
    g_alias_w = w;
    pthread_mutex_lock(&g_alias_mu);
    g_alias_calls = 0;
    g_alias_entered = 0;
    g_alias_release = 1;
    g_alias_block = 0;
    pthread_mutex_unlock(&g_alias_mu);
    ASSERT_EQ(weft_register_hostfunc(w, (const void *)&alias_block_host,
                                     "weft_alias_block", "iFi"),
              WEFT_OK, "loader.path_alias_close_busy.register");
    h = weft_dlopen(w, path, RTLD_NOW);
    ASSERT_NOT_NULL(h, "loader.path_alias_close_busy.open_full");
    if (h) {
        ASSERT_EQ(call_i0(w, h, "alias_call"), 321,
                  "loader.path_alias_close_busy.call_before");
        pthread_mutex_lock(&g_alias_mu);
        g_alias_entered = 0;
        g_alias_release = 0;
        g_alias_block = 1;
        pthread_mutex_unlock(&g_alias_mu);
        memset(&arg, 0, sizeof(arg));
        arg.w = w;
        arg.name = "libguest_alias.so";
        ASSERT_EQ(pthread_create(&th, NULL, alias_open_worker, &arg), 0,
                  "loader.path_alias_close_busy.thread");
        for (int i = 0; i < 5000; ++i) {
            pthread_mutex_lock(&g_alias_mu);
            int entered = g_alias_entered;
            pthread_mutex_unlock(&g_alias_mu);
            if (entered)
                break;
            usleep(1000);
        }
        ASSERT_TRUE(g_alias_entered,
                    "loader.path_alias_close_busy.helper_entered");
        ASSERT_EQ(weft_dlclose(w, h), WEFT_ERR_BUSY,
                  "loader.path_alias_close_busy.close_busy");
        ASSERT_EQ(call_i0(w, h, "alias_call"), 321,
                  "loader.path_alias_close_busy.stub_kept");
        pthread_mutex_lock(&g_alias_mu);
        g_alias_block = 0;
        g_alias_release = 1;
        pthread_cond_broadcast(&g_alias_cv);
        pthread_mutex_unlock(&g_alias_mu);
        pthread_join(th, NULL);
        h2 = arg.handle;
        ASSERT_NOT_NULL(h2, "loader.path_alias_close_busy.helper_open");
        ASSERT_TRUE(h2 == h, "loader.path_alias_close_busy.same_handle");
        if (h2) {
            ASSERT_EQ(weft_dlclose(w, h2), WEFT_OK,
                      "loader.path_alias_close_busy.close_helper");
            ASSERT_EQ(weft_dlclose(w, h), WEFT_OK,
                      "loader.path_alias_close_busy.close_owner");
        }
    }
    (void)weft_unregister_hostfunc(w, (const void *)&alias_block_host,
                                   "weft_alias_block");
    g_alias_w = NULL;
    weft_unload(w);

    /* Symlink spellings must resolve to the same handle and close path as the
     * canonical file. */
    if (snprintf(link_path, sizeof(link_path), "%s/alias_link.so",
                 g_run_tmpdir) < (int)sizeof(link_path)) {
        unlink(link_path);
        if (symlink(path, link_path) != 0) {
            TEST_FAIL("loader.path_alias_close_busy.symlink", "symlink failed");
        } else {
            w = weft_load(&cfg);
            if (w) {
                g_alias_w = w;
                pthread_mutex_lock(&g_alias_mu);
                g_alias_calls = 0;
                g_alias_entered = 0;
                g_alias_release = 1;
                g_alias_block = 0;
                pthread_mutex_unlock(&g_alias_mu);
                ASSERT_EQ(weft_register_hostfunc(
                              w, (const void *)&alias_block_host,
                              "weft_alias_block", "iFi"),
                          WEFT_OK, "loader.path_alias_close_busy.sym_register");
                h = weft_dlopen(w, path, RTLD_NOW);
                h2 = weft_dlopen(w, link_path, RTLD_NOW);
                ASSERT_NOT_NULL(h, "loader.path_alias_close_busy.sym_full");
                ASSERT_NOT_NULL(h2, "loader.path_alias_close_busy.sym_link");
                ASSERT_TRUE(h2 == h, "loader.path_alias_close_busy.sym_same");
                if (h && h2) {
                    ASSERT_EQ(weft_dlclose(w, h2), WEFT_OK,
                              "loader.path_alias_close_busy.sym_close2");
                    ASSERT_EQ(call_i0(w, h, "alias_call"), 321,
                              "loader.path_alias_close_busy.sym_alive");
                    ASSERT_EQ(weft_dlclose(w, h), WEFT_OK,
                              "loader.path_alias_close_busy.sym_close1");
                }
                (void)weft_unregister_hostfunc(
                    w, (const void *)&alias_block_host, "weft_alias_block");
                g_alias_w = NULL;
                weft_unload(w);
            }
            unlink(link_path);
        }
    }
    return weft_test_failures == before ? 0 : 1;
#endif
}

static int run_dup_alias_pair(weft_ctx *w, const char *a_path,
                              const char *b_path, const char *tag)
{
    char label[256];
    void *hA, *hB, *stub;
    fn_v call;
    pthread_t th;
    struct alias_open_arg arg;

    pthread_mutex_lock(&g_alias_mu);
    g_alias_calls = 0;
    g_alias_entered = 0;
    g_alias_release = 1;
    g_alias_block = 0;
    pthread_mutex_unlock(&g_alias_mu);
    hA = weft_dlopen(w, a_path, RTLD_NOW);
    snprintf(label, sizeof(label), "%s.open_a", tag);
    ASSERT_NOT_NULL(hA, label);
    if (!hA)
        return 1;
    stub = weft_dlsym_with_signature(w, hA, "alias_call", "iFv");
    snprintf(label, sizeof(label), "%s.stub_a", tag);
    ASSERT_NOT_NULL(stub, label);
    if (!stub)
        return 1;
    memcpy(&call, &stub, sizeof(call));
    ASSERT_EQ(call(), 321, label);
    pthread_mutex_lock(&g_alias_mu);
    g_alias_entered = 0;
    g_alias_release = 0;
    g_alias_block = 1;
    pthread_mutex_unlock(&g_alias_mu);
    memset(&arg, 0, sizeof(arg));
    arg.w = w;
    arg.name = b_path;
    snprintf(label, sizeof(label), "%s.thread", tag);
    ASSERT_EQ(pthread_create(&th, NULL, alias_open_worker, &arg), 0, label);
    for (int i = 0; i < 5000; ++i) {
        pthread_mutex_lock(&g_alias_mu);
        int entered = g_alias_entered;
        pthread_mutex_unlock(&g_alias_mu);
        if (entered)
            break;
        usleep(1000);
    }
    snprintf(label, sizeof(label), "%s.helper_entered", tag);
    ASSERT_TRUE(g_alias_entered, label);
    snprintf(label, sizeof(label), "%s.close_unrelated_a", tag);
    ASSERT_EQ(weft_dlclose(w, hA), WEFT_OK, label);
    if (label[0] && hA) {
        memcpy(&call, &stub, sizeof(call));
        snprintf(label, sizeof(label), "%s.stub_a_invalidated", tag);
        ASSERT_TRUE(call() != 321, label);
    }
    pthread_mutex_lock(&g_alias_mu);
    g_alias_block = 0;
    g_alias_release = 1;
    pthread_cond_broadcast(&g_alias_cv);
    pthread_mutex_unlock(&g_alias_mu);
    pthread_join(th, NULL);
    hB = arg.handle;
    snprintf(label, sizeof(label), "%s.open_b", tag);
    ASSERT_NOT_NULL(hB, label);
    if (hB) {
        snprintf(label, sizeof(label), "%s.distinct_handle", tag);
        ASSERT_TRUE(hB != hA, label);
        snprintf(label, sizeof(label), "%s.call_b", tag);
        ASSERT_EQ(call_i0(w, hB, "alias_call"), 321, label);
        snprintf(label, sizeof(label), "%s.close_b", tag);
        ASSERT_EQ(weft_dlclose(w, hB), WEFT_OK, label);
    }
    return 0;
}

static int case_path_alias_independent_duplicates(void)
{
#if !WEFT_HAVE_IFUNC
    loader_case_skip("toolchain lacks IFUNC support");
    return 0;
#else
    char a[PATH_MAX], b[PATH_MAX], other_name[PATH_MAX], other_soname[PATH_MAX];
    weft_ctx *w;
    int before = weft_test_failures;

    if (fixture_path(a, sizeof(a), "dupA/libguest_alias.so") != 0 ||
        fixture_path(b, sizeof(b), "dupB/libguest_alias.so") != 0 ||
        fixture_path(other_name, sizeof(other_name),
                     "dupA/other_alias.so") != 0 ||
        fixture_path(other_soname, sizeof(other_soname),
                     "dupB_other_soname/libguest_alias.so") != 0 ||
        access(a, R_OK) != 0 || access(b, R_OK) != 0 ||
        access(other_name, R_OK) != 0 || access(other_soname, R_OK) != 0) {
        loader_case_skip("duplicate alias fixtures unavailable");
        return 0;
    }
    w = weft_load(NULL);
    if (!w)
        return 1;
    g_alias_w = w;
    ASSERT_EQ(weft_register_hostfunc(w, (const void *)&alias_block_host,
                                     "weft_alias_block", "iFi"),
              WEFT_OK, "loader.path_alias_independent.register");
    run_dup_alias_pair(w, a, b, "loader.path_alias_independent.same_base_same_soname");
    run_dup_alias_pair(w, a, other_name,
                       "loader.path_alias_independent.other_base_same_soname");
    run_dup_alias_pair(w, a, other_soname,
                       "loader.path_alias_independent.same_base_other_soname");
    (void)weft_unregister_hostfunc(w, (const void *)&alias_block_host,
                                   "weft_alias_block");
    g_alias_w = NULL;
    weft_unload(w);
    return weft_test_failures == before ? 0 : 1;
#endif
}

/* r9 fini reentry realloc: A's destructor opens B through a host callback
 * while dllibs is at capacity; the array moves and A's stale slot must not
 * corrupt B or the reopened handle. */
static weft_ctx *g_realloc_w;
static const char *g_realloc_b_path;
static void *g_realloc_b_handle;
static int g_realloc_calls;

static int realloc_open_b_host(void)
{
    g_realloc_calls++;
    if (!g_realloc_b_handle)
        g_realloc_b_handle = weft_dlopen(g_realloc_w, g_realloc_b_path,
                                         RTLD_NOW);
    return g_realloc_b_handle ? 0 : -1;
}

static int case_realloc_fini_reentry(void)
{
    char path_a[PATH_MAX], path_b[PATH_MAX], path_c[PATH_MAX];
    weft_ctx *w;
    void *h_a, *h_b, *h_c, *s;
    fn_v call;
    int before = weft_test_failures;

    if (fixture_path(path_a, sizeof(path_a), "libguest_realloc_a.so") != 0 ||
        fixture_path(path_b, sizeof(path_b), "libguest_realloc_b.so") != 0 ||
        fixture_path(path_c, sizeof(path_c), "libguest_dep_b.so") != 0 ||
        access(path_a, R_OK) != 0 || access(path_b, R_OK) != 0 ||
        access(path_c, R_OK) != 0) {
        loader_case_skip("realloc fini fixtures unavailable");
        return 0;
    }
    w = weft_load(NULL);
    if (!w)
        return 1;
    g_realloc_w = w;
    g_realloc_b_path = path_b;
    g_realloc_b_handle = NULL;
    g_realloc_calls = 0;
    ASSERT_EQ(weft_register_hostfunc(w, (const void *)&realloc_open_b_host,
                                     "weft_realloc_open_b", "iFv"),
              WEFT_OK, "loader.realloc_fini.register");
    /* Unrelated pre-existing handle C must survive A's libc/libdl dependency
     * teardown. */
    h_c = weft_dlopen(w, path_c, RTLD_NOW);
    ASSERT_NOT_NULL(h_c, "loader.realloc_fini.open_c");
    h_a = weft_dlopen(w, path_a, RTLD_NOW);
    ASSERT_NOT_NULL(h_a, "loader.realloc_fini.open_a");
    if (h_a) {
        void *len_stub = weft_dlsym_with_signature(w, h_a, "realloc_a_len",
                                                   "iFp");
        int (*call_len)(const char *) = NULL;
        ASSERT_NOT_NULL(len_stub, "loader.realloc_fini.a_libc_stub");
        if (len_stub) {
            memcpy(&call_len, &len_stub, sizeof(call_len));
            ASSERT_EQ(call_len("abc"), 3,
                      "loader.realloc_fini.a_libc_call");
        }
        ASSERT_EQ(weft_dlclose(w, h_a), WEFT_OK,
                  "loader.realloc_fini.close_a");
    }
    ASSERT_TRUE(g_realloc_calls >= 1, "loader.realloc_fini.callback");
    h_b = g_realloc_b_handle;
    ASSERT_NOT_NULL(h_b, "loader.realloc_fini.open_b_in_fini");
    if (h_b) {
        s = weft_dlsym_with_signature(w, h_b, "realloc_b_value", "iFv");
        ASSERT_NOT_NULL(s, "loader.realloc_fini.b_symbol");
        if (s) {
            memcpy(&call, &s, sizeof(call));
            ASSERT_EQ(call(), 4242, "loader.realloc_fini.b_call");
        }
        ASSERT_EQ(weft_dlclose(w, h_b), WEFT_OK,
                  "loader.realloc_fini.close_b");
    }
    g_realloc_b_handle = NULL;
    h_b = weft_dlopen(w, path_b, RTLD_NOW);
    ASSERT_NOT_NULL(h_b, "loader.realloc_fini.reopen_b");
    if (h_b) {
        ASSERT_EQ(call_i0(w, h_b, "realloc_b_value"), 4242,
                  "loader.realloc_fini.reopen_call");
        ASSERT_EQ(weft_dlclose(w, h_b), WEFT_OK,
                  "loader.realloc_fini.close_reopen_b");
    }
    if (h_c) {
        ASSERT_EQ(call_i0(w, h_c, "dep_b_value"), 41,
                  "loader.realloc_fini.c_survives");
        ASSERT_EQ(weft_dlclose(w, h_c), WEFT_OK,
                  "loader.realloc_fini.close_c");
    }
    (void)weft_unregister_hostfunc(w, (const void *)&realloc_open_b_host,
                                   "weft_realloc_open_b");
    g_realloc_w = NULL;
    g_realloc_b_path = NULL;
    weft_unload(w);
    return weft_test_failures == before ? 0 : 1;
}

/* r10 cross-ELF indirect active call: A calls B via dlsym/function pointer
 * without a new engine_call entry; closing B must conservatively wait/BUSY
 * rather than unmapping B while its code is executing. */
static pthread_mutex_t g_cross_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cross_cv = PTHREAD_COND_INITIALIZER;
static int g_cross_entered;
static int g_cross_release;
static int g_cross_done;

static int cross_block_host(int x)
{
    pthread_mutex_lock(&g_cross_mu);
    g_cross_entered = 1;
    pthread_cond_broadcast(&g_cross_cv);
    while (!g_cross_release)
        pthread_cond_wait(&g_cross_cv, &g_cross_mu);
    pthread_mutex_unlock(&g_cross_mu);
    return x + 10;
}

struct cross_call_arg {
    void *stub;
    int ret;
};

static void *cross_call_worker(void *opaque)
{
    struct cross_call_arg *a = (struct cross_call_arg *)opaque;
    fn_v fn = NULL;
    memcpy(&fn, &a->stub, sizeof(fn));
    a->ret = fn ? fn() : -999;
    pthread_mutex_lock(&g_cross_mu);
    g_cross_done = 1;
    pthread_mutex_unlock(&g_cross_mu);
    return NULL;
}

static int case_active_indirect_cross_elf(void)
{
    char path_a[PATH_MAX], path_b[PATH_MAX];
    weft_ctx *w;
    void *h_a, *h_b, *stub;
    pthread_t th;
    struct cross_call_arg arg;
    int before = weft_test_failures;

    if (fixture_path(path_a, sizeof(path_a), "libguest_cross_a.so") != 0 ||
        fixture_path(path_b, sizeof(path_b), "libguest_cross_b.so") != 0 ||
        access(path_a, R_OK) != 0 || access(path_b, R_OK) != 0) {
        loader_case_skip("cross-ELF active-call fixtures unavailable");
        return 0;
    }
    w = weft_load(NULL);
    if (!w)
        return 1;
    pthread_mutex_lock(&g_cross_mu);
    g_cross_entered = 0;
    g_cross_release = 0;
    g_cross_done = 0;
    pthread_mutex_unlock(&g_cross_mu);
    ASSERT_EQ(weft_register_hostfunc(w, (const void *)&cross_block_host,
                                     "weft_cross_block", "iFi"),
              WEFT_OK, "loader.active_indirect.register");
    h_b = weft_dlopen(w, path_b, RTLD_NOW | RTLD_GLOBAL);
    h_a = weft_dlopen(w, path_a, RTLD_NOW);
    ASSERT_NOT_NULL(h_b, "loader.active_indirect.open_b");
    ASSERT_NOT_NULL(h_a, "loader.active_indirect.open_a");
    if (!h_b || !h_a) {
        weft_unload(w);
        return 1;
    }
    stub = weft_dlsym_with_signature(w, h_a, "cross_a_call_b", "iFv");
    ASSERT_NOT_NULL(stub, "loader.active_indirect.a_stub");
    if (!stub) {
        weft_unload(w);
        return 1;
    }
    memset(&arg, 0, sizeof(arg));
    arg.stub = stub;
    arg.ret = -1;
    ASSERT_EQ(pthread_create(&th, NULL, cross_call_worker, &arg), 0,
              "loader.active_indirect.thread");
    for (int i = 0; i < 5000; ++i) {
        pthread_mutex_lock(&g_cross_mu);
        int entered = g_cross_entered;
        pthread_mutex_unlock(&g_cross_mu);
        if (entered)
            break;
        usleep(1000);
    }
    ASSERT_TRUE(g_cross_entered, "loader.active_indirect.entered");
    ASSERT_EQ(weft_dlclose(w, h_b), WEFT_ERR_BUSY,
              "loader.active_indirect.close_b_busy");
    pthread_mutex_lock(&g_cross_mu);
    int done_before = g_cross_done;
    pthread_mutex_unlock(&g_cross_mu);
    ASSERT_EQ(done_before, 0, "loader.active_indirect.not_unloaded");
    pthread_mutex_lock(&g_cross_mu);
    g_cross_release = 1;
    pthread_cond_broadcast(&g_cross_cv);
    pthread_mutex_unlock(&g_cross_mu);
    pthread_join(th, NULL);
    ASSERT_EQ(arg.ret, 18, "loader.active_indirect.worker_ret");
    ASSERT_EQ(weft_dlclose(w, h_b), WEFT_OK,
              "loader.active_indirect.close_b_retry");
    ASSERT_EQ(weft_dlclose(w, h_a), WEFT_OK,
              "loader.active_indirect.close_a");
    (void)weft_unregister_hostfunc(w, (const void *)&cross_block_host,
                                   "weft_cross_block");
    weft_unload(w);
    return weft_test_failures == before ? 0 : 1;
}

/* r11 rollback from inside a host callback must not self-wait on the current
 * thread's active callback/call, while another thread's non-exempt active
 * call/callback must still make rollback wait/BUSY. */
static weft_ctx *g_r11_w;
static const char *g_r11_bad_path;
static int g_r11_probe_calls;
static long g_r11_ms;
static int g_r11_ok;
static char g_r11_err[512];

static long r11_elapsed_ms(const struct timespec *a, const struct timespec *b)
{
    return (b->tv_sec - a->tv_sec) * 1000L +
           (b->tv_nsec - a->tv_nsec) / 1000000L;
}

static int r11_rollback_probe(void)
{
    g_r11_probe_calls++;
    return 1;
}

static int r11_outer_open_bad(void)
{
    struct timespec a, b;
    void *h;
    const char *err;
    clock_gettime(CLOCK_MONOTONIC, &a);
    h = weft_dlopen(g_r11_w, g_r11_bad_path, RTLD_NOW);
    clock_gettime(CLOCK_MONOTONIC, &b);
    g_r11_ms = r11_elapsed_ms(&a, &b);
    err = weft_dlerror(g_r11_w);
    snprintf(g_r11_err, sizeof(g_r11_err), "%s", err ? err : "");
    g_r11_ok = (h == NULL && strstr(g_r11_err, "rollback failed") == NULL &&
                g_r11_ms < 1000)
                   ? 1
                   : 0;
    if (h)
        weft_dlclose(g_r11_w, h);
    return 0;
}

static int case_rollback_callback_scope(void)
{
#if !WEFT_HAVE_IFUNC
    loader_case_skip("toolchain lacks IFUNC support");
    return 0;
#else
    char path_trigger[PATH_MAX], path_bad[PATH_MAX], path_cross[PATH_MAX];
    char path_dep[PATH_MAX];
    weft_ctx *w;
    void *h_trigger, *h_cross, *stub;
    fn_v trigger_fn;
    struct cross_call_arg arg;
    pthread_t th;
    int before = weft_test_failures;

    if (fixture_path(path_trigger, sizeof(path_trigger),
                     "libguest_trigger_open.so") != 0 ||
        fixture_path(path_bad, sizeof(path_bad),
                     "libguest_rollback_ifunc.so") != 0 ||
        fixture_path(path_cross, sizeof(path_cross),
                     "libguest_cross_b.so") != 0 ||
        fixture_path(path_dep, sizeof(path_dep), "libguest_dep_b.so") != 0 ||
        access(path_trigger, R_OK) != 0 || access(path_bad, R_OK) != 0 ||
        access(path_cross, R_OK) != 0 || access(path_dep, R_OK) != 0) {
        loader_case_skip("rollback callback-scope fixtures unavailable");
        return 0;
    }
    w = weft_load(NULL);
    if (!w)
        return 1;
    g_r11_w = w;
    g_r11_bad_path = path_bad;
    ASSERT_EQ(weft_register_hostfunc(w, (const void *)&r11_rollback_probe,
                                     "weft_rollback_probe", "iFv"),
              WEFT_OK, "loader.rollback_callback.probe_reg");
    ASSERT_EQ(weft_register_hostfunc(w, (const void *)&r11_outer_open_bad,
                                     "weft_outer_open_bad", "iFv"),
              WEFT_OK, "loader.rollback_callback.outer_reg");
    pthread_mutex_lock(&g_cross_mu);
    g_cross_entered = 0;
    g_cross_release = 1;
    g_cross_done = 0;
    pthread_mutex_unlock(&g_cross_mu);
    ASSERT_EQ(weft_register_hostfunc(w, (const void *)&cross_block_host,
                                     "weft_cross_block", "iFi"),
              WEFT_OK, "loader.rollback_callback.cross_reg");
    h_trigger = weft_dlopen(w, path_trigger, RTLD_NOW);
    ASSERT_NOT_NULL(h_trigger, "loader.rollback_callback.trigger_open");
    stub = weft_dlsym_with_signature(w, h_trigger, "trigger_open_bad",
                                     "iFv");
    ASSERT_NOT_NULL(stub, "loader.rollback_callback.trigger_stub");
    if (stub) {
        memcpy(&trigger_fn, &stub, sizeof(trigger_fn));
        for (int i = 0; i < 5; ++i) {
            g_r11_ok = -1;
            g_r11_ms = -1;
            g_r11_probe_calls = 0;
            g_r11_err[0] = '\0';
            ASSERT_EQ(trigger_fn(), 0, "loader.rollback_callback.trigger_ret");
            ASSERT_EQ(g_r11_ok, 1, "loader.rollback_callback.fast_rollback");
            ASSERT_TRUE(g_r11_probe_calls >= 1,
                        "loader.rollback_callback.resolver_ran");
        }
    }
    if (h_trigger)
        ASSERT_EQ(weft_dlclose(w, h_trigger), WEFT_OK,
                  "loader.rollback_callback.trigger_close");

    /* Another thread holding a non-exempt active call/callback must make
     * rollback wait and return BUSY; retry after release succeeds. */
    h_cross = weft_dlopen(w, path_cross, RTLD_NOW);
    ASSERT_NOT_NULL(h_cross, "loader.rollback_callback.cross_open");
    stub = h_cross ? weft_dlsym_with_signature(w, h_cross, "cross_b_work",
                                               "iFv")
                   : NULL;
    ASSERT_NOT_NULL(stub, "loader.rollback_callback.cross_stub");
    if (stub) {
        pthread_mutex_lock(&g_cross_mu);
        g_cross_entered = 0;
        g_cross_release = 0;
        g_cross_done = 0;
        pthread_mutex_unlock(&g_cross_mu);
        memset(&arg, 0, sizeof(arg));
        arg.stub = stub;
        arg.ret = -1;
        ASSERT_EQ(pthread_create(&th, NULL, cross_call_worker, &arg), 0,
                  "loader.rollback_callback.worker_thread");
        for (int i = 0; i < 5000; ++i) {
            pthread_mutex_lock(&g_cross_mu);
            int entered = g_cross_entered;
            pthread_mutex_unlock(&g_cross_mu);
            if (entered)
                break;
            usleep(1000);
        }
        ASSERT_TRUE(g_cross_entered, "loader.rollback_callback.worker_entered");
        {
            struct timespec a, b;
            clock_gettime(CLOCK_MONOTONIC, &a);
            void *bad = weft_dlopen(w, path_bad, RTLD_NOW);
            clock_gettime(CLOCK_MONOTONIC, &b);
            const char *err = weft_dlerror(w);
            ASSERT_NULL(bad, "loader.rollback_callback.other_busy_open_null");
            ASSERT_TRUE(err && strstr(err, "rollback failed") != NULL,
                        "loader.rollback_callback.other_busy_rollback_fail");
            g_r11_ms = r11_elapsed_ms(&a, &b);
            ASSERT_TRUE(g_r11_ms >= 1500L,
                        "loader.rollback_callback.other_busy_waited");
        }
        pthread_mutex_lock(&g_cross_mu);
        g_cross_release = 1;
        pthread_cond_broadcast(&g_cross_cv);
        pthread_mutex_unlock(&g_cross_mu);
        pthread_join(th, NULL);
        ASSERT_EQ(arg.ret, 18, "loader.rollback_callback.worker_ret");
        {
            struct timespec a, b;
            clock_gettime(CLOCK_MONOTONIC, &a);
            void *bad = weft_dlopen(w, path_bad, RTLD_NOW);
            clock_gettime(CLOCK_MONOTONIC, &b);
            const char *err = weft_dlerror(w);
            ASSERT_NULL(bad, "loader.rollback_callback.retry_still_fails");
            ASSERT_TRUE(err && strstr(err, "rollback failed") == NULL,
                        "loader.rollback_callback.retry_rollback_ok");
            g_r11_ms = r11_elapsed_ms(&a, &b);
            ASSERT_TRUE(g_r11_ms < 1000L,
                        "loader.rollback_callback.retry_fast");
        }
    }
    if (h_cross)
        ASSERT_EQ(weft_dlclose(w, h_cross), WEFT_OK,
                  "loader.rollback_callback.cross_close");
    (void)weft_unregister_hostfunc(w, (const void *)&r11_rollback_probe,
                                   "weft_rollback_probe");
    (void)weft_unregister_hostfunc(w, (const void *)&r11_outer_open_bad,
                                   "weft_outer_open_bad");
    (void)weft_unregister_hostfunc(w, (const void *)&cross_block_host,
                                   "weft_cross_block");
    g_r11_w = NULL;
    g_r11_bad_path = NULL;
    weft_unload(w);
    return weft_test_failures == before ? 0 : 1;
#endif
}

/* r11 CALL_FIXUP exemption must not escape into nested guest calls/callbacks:
 * resolver host callback calls loaded A stub which blocks in host callback;
 * concurrent final close A must BUSY/wait, never unmap A. */
static pthread_mutex_t g_esc_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_esc_cv = PTHREAD_COND_INITIALIZER;
static int g_esc_entered;
static int g_esc_release;
static void *g_esc_a_stub;
static void *g_esc_b_handle;

static int escape_block_host(void)
{
    pthread_mutex_lock(&g_esc_mu);
    g_esc_entered = 1;
    pthread_cond_broadcast(&g_esc_cv);
    while (!g_esc_release)
        pthread_cond_wait(&g_esc_cv, &g_esc_mu);
    pthread_mutex_unlock(&g_esc_mu);
    return 10;
}

static int escape_fixup_host(void)
{
    fn_v fn = NULL;
    memcpy(&fn, &g_esc_a_stub, sizeof(fn));
    if (fn)
        (void)fn();
    return 1;
}

struct escape_open_arg {
    weft_ctx *w;
    const char *path;
};

static void *escape_open_worker(void *opaque)
{
    struct escape_open_arg *a = (struct escape_open_arg *)opaque;
    g_esc_b_handle = weft_dlopen(a->w, a->path, RTLD_NOW);
    return NULL;
}

static int case_fixup_exemption_no_escape(void)
{
#if !WEFT_HAVE_IFUNC
    loader_case_skip("toolchain lacks IFUNC support");
    return 0;
#else
    char path_a[PATH_MAX], path_b[PATH_MAX];
    weft_ctx *w;
    void *h_a, *stub;
    pthread_t th;
    struct escape_open_arg arg;
    fn_v call = NULL;
    int before = weft_test_failures;

    if (fixture_path(path_a, sizeof(path_a), "libguest_escape_a.so") != 0 ||
        fixture_path(path_b, sizeof(path_b), "libguest_escape_b.so") != 0 ||
        access(path_a, R_OK) != 0 || access(path_b, R_OK) != 0) {
        loader_case_skip("fixup escape fixtures unavailable");
        return 0;
    }
    w = weft_load(NULL);
    if (!w)
        return 1;
    pthread_mutex_lock(&g_esc_mu);
    g_esc_entered = 0;
    g_esc_release = 0;
    pthread_mutex_unlock(&g_esc_mu);
    g_esc_b_handle = NULL;
    ASSERT_EQ(weft_register_hostfunc(w, (const void *)&escape_block_host,
                                     "weft_escape_block", "iFv"),
              WEFT_OK, "loader.fixup_escape.block_reg");
    ASSERT_EQ(weft_register_hostfunc(w, (const void *)&escape_fixup_host,
                                     "weft_escape_fixup", "iFv"),
              WEFT_OK, "loader.fixup_escape.fixup_reg");
    h_a = weft_dlopen(w, path_a, RTLD_NOW);
    ASSERT_NOT_NULL(h_a, "loader.fixup_escape.open_a");
    stub = h_a ? weft_dlsym_with_signature(w, h_a, "escape_a_work", "iFv")
               : NULL;
    ASSERT_NOT_NULL(stub, "loader.fixup_escape.a_stub");
    g_esc_a_stub = stub;
    if (!h_a || !stub) {
        weft_unload(w);
        return 1;
    }
    memset(&arg, 0, sizeof(arg));
    arg.w = w;
    arg.path = path_b;
    ASSERT_EQ(pthread_create(&th, NULL, escape_open_worker, &arg), 0,
              "loader.fixup_escape.thread");
    for (int i = 0; i < 5000; ++i) {
        pthread_mutex_lock(&g_esc_mu);
        int entered = g_esc_entered;
        pthread_mutex_unlock(&g_esc_mu);
        if (entered)
            break;
        usleep(1000);
    }
    ASSERT_TRUE(g_esc_entered, "loader.fixup_escape.nested_entered");
    ASSERT_EQ(weft_dlclose(w, h_a), WEFT_ERR_BUSY,
              "loader.fixup_escape.close_a_busy");
    pthread_mutex_lock(&g_esc_mu);
    g_esc_release = 1;
    pthread_cond_broadcast(&g_esc_cv);
    pthread_mutex_unlock(&g_esc_mu);
    pthread_join(th, NULL);
    ASSERT_NOT_NULL(g_esc_b_handle, "loader.fixup_escape.open_b");
    ASSERT_EQ(weft_dlclose(w, h_a), WEFT_OK,
              "loader.fixup_escape.close_a_retry");
    memcpy(&call, &stub, sizeof(call));
    ASSERT_TRUE(call() != 11, "loader.fixup_escape.a_stub_invalidated");
    if (g_esc_b_handle)
        ASSERT_EQ(weft_dlclose(w, g_esc_b_handle), WEFT_OK,
                  "loader.fixup_escape.close_b");
    (void)weft_unregister_hostfunc(w, (const void *)&escape_block_host,
                                   "weft_escape_block");
    (void)weft_unregister_hostfunc(w, (const void *)&escape_fixup_host,
                                   "weft_escape_fixup");
    g_esc_a_stub = NULL;
    g_esc_b_handle = NULL;
    weft_unload(w);
    return weft_test_failures == before ? 0 : 1;
#endif
}

/* r10 OOM snapshot fail-closed: if the commit-scoped wrapped bridge range
 * snapshot cannot be allocated, final close must fail with NOMEM, keep the
 * handle/stub alive, and succeed on retry. */
static int case_unloading_snapshot_oom(void)
{
    weft_ctx *w;
    void *h, *stub;
    int (*unlink_fn)(const char *) = NULL;
    int before = weft_test_failures;

    if (!host_native_library_available("librt.so.1")) {
        loader_case_skip("host wrapped librt.so.1 unavailable");
        return 0;
    }
    w = weft_load(NULL);
    if (!w)
        return 1;
    h = weft_dlopen(w, "librt.so.1", RTLD_NOW);
    ASSERT_NOT_NULL(h, "loader.unloading_oom.open");
    if (!h) {
        weft_unload(w);
        return 1;
    }
    stub = weft_dlsym_with_signature(w, h, "mq_unlink", "iFp");
    ASSERT_NOT_NULL(stub, "loader.unloading_oom.stub");
    if (stub)
        memcpy(&unlink_fn, &stub, sizeof(unlink_fn));
    if (unlink_fn)
        ASSERT_EQ(unlink_fn("/weft-no-such-mqueue"), -1,
                  "loader.unloading_oom.call_before");
    setenv("WEFT_TEST_FORCE_OOM_UNLOADING_TRACK", "1", 1);
    int oom_rc = weft_dlclose(w, h);
    unsetenv("WEFT_TEST_FORCE_OOM_UNLOADING_TRACK");
    ASSERT_EQ(oom_rc, WEFT_ERR_NOMEM, "loader.unloading_oom.close_nomem");
    if (unlink_fn)
        ASSERT_EQ(unlink_fn("/weft-no-such-mqueue"), -1,
                  "loader.unloading_oom.stub_preserved");
    ASSERT_EQ(weft_dlclose(w, h), WEFT_OK,
              "loader.unloading_oom.retry_close");
    if (unlink_fn)
        ASSERT_EQ(unlink_fn("/weft-no-such-mqueue"), 0,
                  "loader.unloading_oom.stub_invalidated");
    weft_unload(w);
    return weft_test_failures == before ? 0 : 1;
}

/* r12 snapshot ownership isolation through public API: failed snapshot OOM
 * must not leave a stale owner, and a concurrent unrelated close/invalid
 * close must never clear the active final-close snapshot or affect h_m. */
struct r12_public_close_arg {
    weft_ctx *w;
    void *h;
    int rc;
};

static void *r12_public_close_worker(void *opaque)
{
    struct r12_public_close_arg *a = (struct r12_public_close_arg *)opaque;
    a->rc = weft_dlclose(a->w, a->h);
    return NULL;
}

static int case_snapshot_owner_isolation(void)
{
    weft_ctx *w;
    void *h_rt = NULL, *h_m = NULL;
    void *s_rt, *s_m;
    int (*mq_unlink_fn)(const char *) = NULL;
    double (*cos_fn)(double) = NULL;
    pthread_t th;
    struct r12_public_close_arg arg;
    int before = weft_test_failures;

    if (!host_native_library_available("librt.so.1") ||
        !host_native_library_available("libm.so.6")) {
        loader_case_skip("host wrapped librt/libm unavailable");
        return 0;
    }
    w = weft_load(NULL);
    if (!w)
        return 1;
    h_rt = weft_dlopen(w, "librt.so.1", RTLD_NOW | RTLD_GLOBAL);
    h_m = weft_dlopen(w, "libm.so.6", RTLD_NOW | RTLD_GLOBAL);
    ASSERT_NOT_NULL(h_rt, "loader.snapshot_owner.open_rt");
    ASSERT_NOT_NULL(h_m, "loader.snapshot_owner.open_m");
    if (!h_rt || !h_m) {
        weft_unload(w);
        return 1;
    }
    s_rt = weft_dlsym_with_signature(w, h_rt, "mq_unlink", "iFp");
    s_m = weft_dlsym_with_signature(w, h_m, "cos", "dFd");
    ASSERT_NOT_NULL(s_rt, "loader.snapshot_owner.stub_rt");
    ASSERT_NOT_NULL(s_m, "loader.snapshot_owner.stub_m");
    if (s_rt)
        memcpy(&mq_unlink_fn, &s_rt, sizeof(mq_unlink_fn));
    if (s_m)
        memcpy(&cos_fn, &s_m, sizeof(cos_fn));
    if (mq_unlink_fn)
        ASSERT_EQ(mq_unlink_fn("/weft-no-such-mqueue"), -1,
                  "loader.snapshot_owner.rt_before");
    if (cos_fn)
        ASSERT_TRUE(cos_fn(0.0) == 1.0, "loader.snapshot_owner.m_before");

    setenv("WEFT_TEST_FORCE_OOM_UNLOADING_TRACK", "1", 1);
    int oom_rc = weft_dlclose(w, h_rt);
    unsetenv("WEFT_TEST_FORCE_OOM_UNLOADING_TRACK");
    ASSERT_EQ(oom_rc, WEFT_ERR_NOMEM, "loader.snapshot_owner.oom_nomem");
    if (mq_unlink_fn)
        ASSERT_EQ(mq_unlink_fn("/weft-no-such-mqueue"), -1,
                  "loader.snapshot_owner.rt_after_oom");
    if (cos_fn)
        ASSERT_TRUE(cos_fn(0.0) == 1.0,
                    "loader.snapshot_owner.m_after_oom");

    memset(&arg, 0, sizeof(arg));
    arg.w = w;
    arg.h = h_rt;
    arg.rc = -999;
    setenv("WEFT_TEST_WRAPPED_POST_FREE_DELAY_MS", "700", 1);
    ASSERT_EQ(pthread_create(&th, NULL, r12_public_close_worker, &arg), 0,
              "loader.snapshot_owner.close_thread");
    usleep(150 * 1000);
    ASSERT_EQ(weft_dlclose(w, (void *)(uintptr_t)0xdead),
              WEFT_ERR_NOT_FOUND, "loader.snapshot_owner.invalid_close");
    ASSERT_EQ(weft_dlclose(w, h_m), WEFT_ERR_BUSY,
              "loader.snapshot_owner.other_close_busy");
    if (cos_fn)
        ASSERT_TRUE(cos_fn(0.0) == 1.0,
                    "loader.snapshot_owner.m_during_close");
    pthread_join(th, NULL);
    unsetenv("WEFT_TEST_WRAPPED_POST_FREE_DELAY_MS");
    ASSERT_EQ(arg.rc, WEFT_OK, "loader.snapshot_owner.close_rt");
    if (mq_unlink_fn)
        ASSERT_EQ(mq_unlink_fn("/weft-no-such-mqueue"), 0,
                  "loader.snapshot_owner.rt_invalidated");
    if (cos_fn)
        ASSERT_TRUE(cos_fn(0.0) == 1.0,
                    "loader.snapshot_owner.m_after_close");
    ASSERT_EQ(weft_dlclose(w, h_m), WEFT_OK,
              "loader.snapshot_owner.close_m");
    weft_unload(w);
    return weft_test_failures == before ? 0 : 1;
}

/* r8 rollback: IFUNC fixup failure must invalidate a global stub for a
 * shared dependency that the rollback actually unloads. */
static pthread_mutex_t g_rb_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_rb_cv = PTHREAD_COND_INITIALIZER;
static int g_rb_entered;
static int g_rb_release;
static int g_rb_calls;

static int rollback_probe_host(void)
{
    pthread_mutex_lock(&g_rb_mu);
    g_rb_calls++;
    g_rb_entered = 1;
    pthread_cond_broadcast(&g_rb_cv);
    while (!g_rb_release)
        pthread_cond_wait(&g_rb_cv, &g_rb_mu);
    pthread_mutex_unlock(&g_rb_mu);
    return 1;
}

struct rollback_open_arg {
    weft_ctx *w;
    const char *path;
    void *handle;
};

static void *rollback_open_worker(void *opaque)
{
    struct rollback_open_arg *a = (struct rollback_open_arg *)opaque;
    a->handle = weft_dlopen(a->w, a->path, RTLD_NOW | RTLD_GLOBAL);
    return NULL;
}

static int case_rollback_shared_dependency(void)
{
#if !WEFT_HAVE_IFUNC
    loader_case_skip("toolchain lacks IFUNC support");
    return 0;
#else
    char path[PATH_MAX];
    char dep_path[PATH_MAX];
    weft_ctx *w;
    void *h_dep, *h;
    void *stub;
    fn_v call;
    pthread_t th;
    struct rollback_open_arg arg;
    int before = weft_test_failures;

    if (fixture_path(path, sizeof(path), "libguest_rollback_ifunc.so") != 0 ||
        fixture_path(dep_path, sizeof(dep_path), "libguest_dep_b.so") != 0 ||
        access(path, R_OK) != 0) {
        loader_case_skip("rollback IFUNC fixture unavailable");
        return 0;
    }
    w = weft_load(NULL);
    if (!w)
        return 1;
    pthread_mutex_lock(&g_rb_mu);
    g_rb_entered = 0;
    g_rb_release = 0;
    g_rb_calls = 0;
    pthread_mutex_unlock(&g_rb_mu);
    ASSERT_EQ(weft_register_hostfunc(w, (const void *)&rollback_probe_host,
                                     "weft_rollback_probe", "iFv"),
              WEFT_OK, "loader.rollback_shared.register");
    h_dep = weft_dlopen(w, dep_path, RTLD_NOW | RTLD_GLOBAL);
    ASSERT_NOT_NULL(h_dep, "loader.rollback_shared.open_dep");
    stub = weft_dlsym_with_signature(w, RTLD_DEFAULT, "dep_b_value", "iFv");
    ASSERT_NOT_NULL(stub, "loader.rollback_shared.dep_stub");
    if (!h_dep || !stub) {
        weft_unload(w);
        return 1;
    }
    memcpy(&call, &stub, sizeof(call));
    ASSERT_EQ(call(), 41, "loader.rollback_shared.stub_call_before");

    memset(&arg, 0, sizeof(arg));
    arg.w = w;
    arg.path = path;
    ASSERT_EQ(pthread_create(&th, NULL, rollback_open_worker, &arg), 0,
              "loader.rollback_shared.thread");
    for (int i = 0; i < 5000; ++i) {
        pthread_mutex_lock(&g_rb_mu);
        int entered = g_rb_entered;
        pthread_mutex_unlock(&g_rb_mu);
        if (entered)
            break;
        usleep(1000);
    }
    ASSERT_TRUE(g_rb_entered, "loader.rollback_shared.probe_entered");
    /* Drop the explicit dependency handle while H still references D: the
     * global stub must survive this non-final close. */
    ASSERT_EQ(weft_dlclose(w, h_dep), WEFT_OK,
              "loader.rollback_shared.close_dep_handle");
    ASSERT_EQ(call(), 41, "loader.rollback_shared.stub_survives_dep_close");
    pthread_mutex_lock(&g_rb_mu);
    g_rb_release = 1;
    pthread_cond_broadcast(&g_rb_cv);
    pthread_mutex_unlock(&g_rb_mu);
    pthread_join(th, NULL);
    h = arg.handle;
    ASSERT_NULL(h, "loader.rollback_shared.open_fails");
    ASSERT_TRUE(g_rb_calls >= 1, "loader.rollback_shared.probe_called");
    ASSERT_EQ(call(), 0, "loader.rollback_shared.stub_invalidated");
    /* The rolled-back dependency must be reloadable/reusable afterwards. */
    h = weft_dlopen(w, dep_path, RTLD_NOW);
    ASSERT_NOT_NULL(h, "loader.rollback_shared.reload_dep");
    if (h) {
        ASSERT_EQ(call_i0(w, h, "dep_b_value"), 41,
                  "loader.rollback_shared.reload_call");
        ASSERT_EQ(weft_dlclose(w, h), WEFT_OK,
                  "loader.rollback_shared.close_dep");
    }
    (void)weft_unregister_hostfunc(w, (const void *)&rollback_probe_host,
                                   "weft_rollback_probe");
    weft_unload(w);
    return weft_test_failures == before ? 0 : 1;
#endif
}

static long loader_rwxp_bytes(int *lines_out)
{
    FILE *f = fopen("/proc/self/maps", "r");
    char line[512];
    int n = 0;
    long total = 0;

    while (f && fgets(line, sizeof(line), f)) {
        if (strstr(line, "rwxp")) {
            unsigned long a = 0, b = 0;
            if (sscanf(line, "%lx-%lx", &a, &b) == 2 && b >= a)
                total += (long)(b - a);
            n++;
        }
    }
    if (f)
        fclose(f);
    if (lines_out)
        *lines_out = n;
    return total;
}

static int case_wrapped_libc_resource_cycle(void)
{
    char path[PATH_MAX];
    weft_ctx *w;
    int before_failures = weft_test_failures;
    int lines_before = 0, lines_after = 0;
    long bytes_before, bytes_after;

    if (fixture_path(path, sizeof(path), "libguest_wrapped_libc.so") != 0 ||
        access(path, R_OK) != 0) {
        loader_case_skip("wrapped libc resource fixture unavailable");
        return 0;
    }
    {
        weft_config cfg;
        memset(&cfg, 0, sizeof(cfg));
        cfg.struct_size = sizeof(cfg);
        cfg.abi_version = WEFT_ABI_VERSION;
        cfg.dynarec = 0;
        w = weft_load(&cfg);
    }
    if (!w)
        return 1;
    /* Warm up one cycle: signature thunk pool / one-time libffi mappings are
     * process-lifetime allocations and are not part of wrapped resources. */
    {
        void *h = weft_dlopen(w, path, RTLD_NOW);
        void *s;
        int (*call_len)(const char *) = NULL;
        if (h) {
            s = weft_dlsym_with_signature(w, h, "wrapped_libc_len", "iFp");
            if (s) {
                memcpy(&call_len, &s, sizeof(call_len));
                ASSERT_EQ(call_len("abcd"), 4, "loader.wrapped_resource.warm");
            }
            ASSERT_EQ(weft_dlclose(w, h), WEFT_OK,
                      "loader.wrapped_resource.warm_close");
        }
    }
    bytes_before = loader_rwxp_bytes(&lines_before);
    for (int i = 0; i < 50; ++i) {
        void *h = weft_dlopen(w, path, RTLD_NOW);
        void *s;
        int (*call_len)(const char *) = NULL;
        if (!h) {
            TEST_FAIL("loader.wrapped_resource.open",
                      "dlopen failed at cycle %d", i);
            break;
        }
        s = weft_dlsym_with_signature(w, h, "wrapped_libc_len", "iFp");
        if (!s) {
            TEST_FAIL("loader.wrapped_resource.sym",
                      "dlsym failed at cycle %d", i);
        } else {
            memcpy(&call_len, &s, sizeof(call_len));
            ASSERT_EQ(call_len("abcd"), 4, "loader.wrapped_resource.call");
        }
        ASSERT_EQ(weft_dlclose(w, h), WEFT_OK,
                  "loader.wrapped_resource.close");
    }
    bytes_after = loader_rwxp_bytes(&lines_after);
    ASSERT_TRUE(lines_after <= lines_before,
                "loader.wrapped_resource.rwxp_lines_stable");
    ASSERT_TRUE(bytes_after <= bytes_before,
                "loader.wrapped_resource.rwxp_bytes_stable");
    weft_unload(w);
    return weft_test_failures == before_failures ? 0 : 1;
}

static int case_atfork_release_on_unload(void)
{
    char evt[512];
    char path_atfork[PATH_MAX];
    char path_driver[PATH_MAX];
    char logbuf[512];
    weft_ctx *w;
    void *h_at = NULL;
    void *h_drv = NULL;
    size_t before_len;
    int before = weft_test_failures;

    if (event_log_begin(evt, sizeof(evt)) != 0) {
        TEST_FAIL("loader.atfork_release", "cannot create event log");
        return 1;
    }
    snprintf(path_atfork, sizeof(path_atfork), "%s/libguest_atfork.so",
             g_fixture_dir);
    snprintf(path_driver, sizeof(path_driver), "%s/libguest_fork_driver.so",
             g_fixture_dir);
    if (!file_readable(path_atfork) || !file_readable(path_driver)) {
        TEST_FAIL("loader.atfork_release.fixture", "fixtures missing");
        event_log_end(evt);
        return 1;
    }
    w = weft_load(NULL);
    if (w == NULL) {
        event_log_end(evt);
        return 1;
    }
    h_drv = weft_dlopen(w, path_driver, RTLD_NOW);
    h_at = weft_dlopen(w, path_atfork, RTLD_NOW);
    ASSERT_NOT_NULL(h_drv, "loader.atfork_release.driver");
    ASSERT_NOT_NULL(h_at, "loader.atfork_release.atfork");
    if (h_drv != NULL && h_at != NULL) {
        ASSERT_EQ(call_i0(w, h_at, "atfork_register"), 0,
                  "loader.atfork_release.register");
        ASSERT_EQ(call_i0(w, h_drv, "driver_fork"), 1,
                  "loader.atfork_release.first_fork");
        ASSERT_TRUE(log_has_atfork_events(evt, logbuf, sizeof(logbuf)),
                    "loader.atfork_release.callbacks_ran_before_unload");
        if (event_log_read(evt, logbuf, sizeof(logbuf)) < 0)
            logbuf[0] = '\0';
        before_len = strlen(logbuf);
        ASSERT_EQ(weft_dlclose(w, h_at), 0,
                  "loader.atfork_release.dlclose");
        h_at = NULL;
        ASSERT_EQ(call_i0(w, h_drv, "driver_fork"), 1,
                  "loader.atfork_release.second_fork");
        event_log_read(evt, logbuf, sizeof(logbuf));
        ASSERT_EQ(strlen(logbuf), before_len,
                  "loader.atfork_release.stale_callbacks_not_invoked");
        weft_dlclose(w, h_drv);
        h_drv = NULL;
    } else {
        if (h_at != NULL)
            weft_dlclose(w, h_at);
        if (h_drv != NULL)
            weft_dlclose(w, h_drv);
    }
    weft_unload(w);
    event_log_end(evt);
    return weft_test_failures == before ? 0 : 1;
}

static int case_atfork_nodelete_retention(void)
{
    char evt[512];
    char path_atfork[PATH_MAX];
    char path_driver[PATH_MAX];
    char logbuf[512];
    weft_ctx *w;
    void *h_at = NULL;
    void *h_drv = NULL;
    int before = weft_test_failures;

    if (event_log_begin(evt, sizeof(evt)) != 0) {
        TEST_FAIL("loader.atfork_nodelete", "cannot create event log");
        return 1;
    }
    snprintf(path_atfork, sizeof(path_atfork), "%s/libguest_atfork.so",
             g_fixture_dir);
    snprintf(path_driver, sizeof(path_driver), "%s/libguest_fork_driver.so",
             g_fixture_dir);
    if (!file_readable(path_atfork) || !file_readable(path_driver)) {
        TEST_FAIL("loader.atfork_nodelete.fixture", "fixtures missing");
        event_log_end(evt);
        return 1;
    }
    w = weft_load(NULL);
    if (w == NULL) {
        event_log_end(evt);
        return 1;
    }
    h_drv = weft_dlopen(w, path_driver, RTLD_NOW);
    h_at = weft_dlopen(w, path_atfork, RTLD_NOW | RTLD_NODELETE);
    ASSERT_NOT_NULL(h_drv, "loader.atfork_nodelete.driver");
    ASSERT_NOT_NULL(h_at, "loader.atfork_nodelete.atfork");
    if (h_drv != NULL && h_at != NULL) {
        ASSERT_EQ(call_i0(w, h_at, "atfork_register"), 0,
                  "loader.atfork_nodelete.register");
        ASSERT_EQ(weft_dlclose(w, h_at), 0,
                  "loader.atfork_nodelete.close");
        h_at = NULL;
        ASSERT_EQ(call_i0(w, h_drv, "driver_fork"), 1,
                  "loader.atfork_nodelete.fork_after_close");
        ASSERT_TRUE(log_has_atfork_events(evt, logbuf, sizeof(logbuf)),
                    "loader.atfork_nodelete.callbacks_retained");
        weft_dlclose(w, h_drv);
        h_drv = NULL;
    } else {
        if (h_at != NULL)
            weft_dlclose(w, h_at);
        if (h_drv != NULL)
            weft_dlclose(w, h_drv);
    }
    weft_unload(w);
    event_log_end(evt);
    return weft_test_failures == before ? 0 : 1;
}

static int case_atfork_multi_ref_retention(void)
{
    char evt[512];
    char path_atfork[PATH_MAX];
    char path_driver[PATH_MAX];
    char logbuf[512];
    weft_ctx *w;
    void *h_at1 = NULL;
    void *h_at2 = NULL;
    void *h_drv = NULL;
    int before = weft_test_failures;

    if (event_log_begin(evt, sizeof(evt)) != 0) {
        TEST_FAIL("loader.atfork_refs", "cannot create event log");
        return 1;
    }
    snprintf(path_atfork, sizeof(path_atfork), "%s/libguest_atfork.so",
             g_fixture_dir);
    snprintf(path_driver, sizeof(path_driver), "%s/libguest_fork_driver.so",
             g_fixture_dir);
    if (!file_readable(path_atfork) || !file_readable(path_driver)) {
        TEST_FAIL("loader.atfork_refs.fixture", "fixtures missing");
        event_log_end(evt);
        return 1;
    }
    w = weft_load(NULL);
    if (w == NULL) {
        event_log_end(evt);
        return 1;
    }
    h_drv = weft_dlopen(w, path_driver, RTLD_NOW);
    h_at1 = weft_dlopen(w, path_atfork, RTLD_NOW);
    h_at2 = weft_dlopen(w, path_atfork, RTLD_NOW);
    ASSERT_NOT_NULL(h_drv, "loader.atfork_refs.driver");
    ASSERT_NOT_NULL(h_at1, "loader.atfork_refs.atfork1");
    ASSERT_NOT_NULL(h_at2, "loader.atfork_refs.atfork2");
    if (h_drv != NULL && h_at1 != NULL && h_at2 != NULL) {
        ASSERT_EQ(call_i0(w, h_at1, "atfork_register"), 0,
                  "loader.atfork_refs.register");
        ASSERT_EQ(weft_dlclose(w, h_at1), 0, "loader.atfork_refs.close1");
        h_at1 = NULL;
        ASSERT_EQ(call_i0(w, h_drv, "driver_fork"), 1,
                  "loader.atfork_refs.fork_after_one_close");
        ASSERT_TRUE(log_has_atfork_events(evt, logbuf, sizeof(logbuf)),
                    "loader.atfork_refs.callbacks_retained_while_refs");
        ASSERT_EQ(weft_dlclose(w, h_at2), 0, "loader.atfork_refs.close2");
        h_at2 = NULL;
        weft_dlclose(w, h_drv);
        h_drv = NULL;
    } else {
        if (h_at1 != NULL)
            weft_dlclose(w, h_at1);
        if (h_at2 != NULL)
            weft_dlclose(w, h_at2);
        if (h_drv != NULL)
            weft_dlclose(w, h_drv);
    }
    weft_unload(w);
    event_log_end(evt);
    return weft_test_failures == before ? 0 : 1;
}

struct irelative_visit_state {
    int count;
    int64_t last_addend;
    uint64_t last_offset;
};

static void irelative_slot_cb(const char *name, uint64_t r_offset,
                              int64_t addend, int reloc_type, void *user)
{
    struct irelative_visit_state *st = (struct irelative_visit_state *)user;
    (void)name;
    if (reloc_type != R_X86_64_IRELATIVE)
        return;
    st->count++;
    st->last_addend = addend;
    st->last_offset = r_offset;
}

static int case_ifunc_irelative_local_hidden(void)
{
#if !WEFT_HAVE_IFUNC
    loader_case_skip("toolchain lacks IFUNC support");
    return 0;
#else
    weft_ctx *w;
    void *h;
    char path[PATH_MAX];
    struct irelative_visit_state st;
    int vrc;
    int before = weft_test_failures;

    snprintf(path, sizeof(path), "%s/ifunc/libguest_ifunc_irelative.so",
             g_fixture_dir);
    if (!file_readable(path)) {
        TEST_FAIL("loader.ifunc_irelative_local.fixture",
                  "fixture missing: %s", path);
        return 1;
    }
    memset(&st, 0, sizeof(st));
    vrc = weft_loader_elf_visit_reloc_slots(path, irelative_slot_cb, &st);
    ASSERT_EQ(vrc, 1, "loader.ifunc_irelative_local.visitor_rc");
    ASSERT_TRUE(st.count >= 1 && st.last_addend > 0,
                "loader.ifunc_irelative_local.parser_sees_irelative");
    {
        uint64_t old_v = 0, new_v = 0;
        weft_loader_ifunc_patch_values(1, 0x1000, 0x2000, 0x300,
                                       &old_v, &new_v);
        ASSERT_TRUE(old_v == 0x1000 && new_v == 0x2000,
                    "loader.ifunc_irelative_local.patch_math_irelative");
        weft_loader_ifunc_patch_values(0, 0x1000, 0x2000, 0x300,
                                       &old_v, &new_v);
        ASSERT_TRUE(old_v == 0x1300 && new_v == 0x2300,
                    "loader.ifunc_irelative_local.patch_math_symbol");
    }

    w = weft_load(NULL);
    if (w == NULL)
        return 1;
    h = weft_dlopen(w, path, RTLD_NOW);
    if (h == NULL) {
        const char *derr = weft_dlerror(w);
        TEST_FAIL("loader.ifunc_irelative_local.dlopen", "dlopen failed: %s",
                  derr ? derr : "(no dlerror)");
    } else {
        ASSERT_EQ(call_i0(w, h, "irelative_call"), 66,
                  "loader.ifunc_irelative_local.call");
        ASSERT_EQ(call_i0(w, h, "irelative_resolver_count"), 1,
                  "loader.ifunc_irelative_local.resolver_called_once");
        weft_dlclose(w, h);
    }
    weft_unload(w);
    return weft_test_failures == before ? 0 : 1;
#endif
}

static int find_once(const unsigned char *buf, size_t len,
                     const unsigned char *needle, size_t nlen,
                     size_t *out_off)
{
    size_t i;
    if (nlen == 0 || len < nlen)
        return 0;
    for (i = 0; i + nlen <= len; i++) {
        if (memcmp(buf + i, needle, nlen) == 0) {
            *out_off = i;
            return 1;
        }
    }
    return 0;
}

static int create_synthetic_graph(const char *template_path, const char *dir,
                                  int count, int visited_mode)
{
    FILE *f;
    long sz;
    unsigned char *tmpl = NULL;
    unsigned char *copy = NULL;
    size_t offs[9];
    int k;
    int rc = -1;

    if (mkdir(dir, 0700) != 0 && errno != EEXIST)
        return -1;
    f = fopen(template_path, "rb");
    if (f == NULL)
        return -1;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return -1;
    }
    sz = ftell(f);
    if (sz <= 0 || fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return -1;
    }
    tmpl = malloc((size_t)sz);
    copy = malloc((size_t)sz);
    if (tmpl == NULL || copy == NULL)
        goto out;
    if (fread(tmpl, 1, (size_t)sz, f) != (size_t)sz)
        goto out;
    fclose(f);
    f = NULL;
    for (k = 0; k < 9; k++) {
        char needle[32];
        snprintf(needle, sizeof(needle), "libgf_%07d.so", k);
        if (!find_once(tmpl, (size_t)sz, (const unsigned char *)needle,
                       strlen(needle), &offs[k]))
            goto out;
    }
    for (int i = 0; i < count; i++) {
        char path[PATH_MAX];
        char names[9][32];
        FILE *out;
        memcpy(copy, tmpl, (size_t)sz);
        for (k = 0; k < 9; k++) {
            int target;
            if (visited_mode) {
                target = i * 9 + 1 + k;
                if (target >= count)
                    target = 0;
            } else {
                target = (i + 1 < count) ? i + 1 : i;
            }
            snprintf(names[k], sizeof(names[k]), "libgf_%07d.so", target);
            memcpy(copy + offs[k], names[k], 16);
        }
        snprintf(path, sizeof(path), "%s/libgf_%07d.so", dir, i);
        out = fopen(path, "wb");
        if (out == NULL)
            goto out;
        if (fwrite(copy, 1, (size_t)sz, out) != (size_t)sz) {
            fclose(out);
            goto out;
        }
        if (fclose(out) != 0)
            goto out;
    }
    rc = 0;
out:
    if (f != NULL)
        fclose(f);
    free(tmpl);
    free(copy);
    return rc;
}

static int case_elf_graph_iffunc_and_limits(void)
{
    char path[PATH_MAX];
    char ifunc_dir[PATH_MAX];
    char parent[PATH_MAX];
    char bad_path[PATH_MAX];
    char template_path[PATH_MAX];
    char depth_dir[PATH_MAX];
    char depth_root[PATH_MAX];
    char visited_dir[PATH_MAX];
    char visited_root[PATH_MAX];
    FILE *f;
    unsigned char bad_hdr[64];
    int rc;
    int before = weft_test_failures;

    snprintf(ifunc_dir, sizeof(ifunc_dir), "%s/ifunc", g_fixture_dir);
    snprintf(path, sizeof(path), "%s/libguest_ifunc_dep.so", ifunc_dir);
    if (!file_readable(path)) {
        TEST_FAIL("loader.elf_graph.fixture", "fixture missing: %s", path);
        return 1;
    }
    ASSERT_EQ(weft_loader_elf_graph_has_ifunc(path, ifunc_dir), 1,
              "loader.elf_graph.direct_ifunc");
    snprintf(parent, sizeof(parent), "%s/libguest_ifunc_parent.so",
             ifunc_dir);
    ASSERT_EQ(weft_loader_elf_graph_has_ifunc(parent, ifunc_dir), 1,
              "loader.elf_graph.dependency_ifunc");

    snprintf(bad_path, sizeof(bad_path), "%s/graph_bad_elf.so", g_run_tmpdir);
    memset(bad_hdr, 0, sizeof(bad_hdr));
    if (copy_file_raw(path, bad_path)) {
        f = fopen(bad_path, "r+b");
        if (f != NULL) {
            /* Corrupt e_phoff of a valid x86_64 ET_DYN ELF. */
            (void)fseek(f, offsetof(Elf64_Ehdr, e_phoff), SEEK_SET);
            (void)fwrite(bad_hdr, 1, sizeof(((Elf64_Ehdr *)0)->e_phoff), f);
            fclose(f);
        }
    }
    rc = weft_loader_elf_graph_has_ifunc(bad_path, NULL);
    ASSERT_TRUE(rc < 0, "loader.elf_graph.malformed_elf_negative");

    snprintf(template_path, sizeof(template_path),
             "%s/graph/libgf_chain_template.so", g_fixture_dir);
    if (!file_readable(template_path)) {
        TEST_FAIL("loader.elf_graph.template", "template missing: %s",
                  template_path);
        return weft_test_failures == before ? 0 : 1;
    }
    snprintf(depth_dir, sizeof(depth_dir), "%s/graph_depth", g_run_tmpdir);
    if (create_synthetic_graph(template_path, depth_dir, 514, 0) != 0) {
        TEST_FAIL("loader.elf_graph.depth_tree", "failed to create depth tree");
    } else {
        snprintf(depth_root, sizeof(depth_root), "%s/libgf_%07d.so", depth_dir,
                 0);
        rc = weft_loader_elf_graph_has_ifunc(depth_root, NULL);
        ASSERT_TRUE(rc < 0, "loader.elf_graph.depth_limit_negative");
    }
    snprintf(visited_dir, sizeof(visited_dir), "%s/graph_visited",
             g_run_tmpdir);
    if (create_synthetic_graph(template_path, visited_dir, 4097, 1) != 0) {
        TEST_FAIL("loader.elf_graph.visited_tree",
                  "failed to create visited tree");
    } else {
        snprintf(visited_root, sizeof(visited_root), "%s/libgf_%07d.so",
                 visited_dir, 0);
        rc = weft_loader_elf_graph_has_ifunc(visited_root, NULL);
        ASSERT_TRUE(rc < 0, "loader.elf_graph.visited_limit_negative");
    }
    return weft_test_failures == before ? 0 : 1;
}

static char *make_overlong_library_path(size_t len)
{
    char *buf = malloc(len + 1);
    if (buf == NULL)
        return NULL;
    buf[0] = '/';
    memset(buf + 1, 'a', len - 1);
    buf[len] = '\0';
    return buf;
}

static int case_explicit_paths_overlong_entry(void)
{
    weft_ctx *w;
    void *h;
    weft_config cfg;
    char evil_dir[PATH_MAX];
    char host_ffi[PATH_MAX];
    char *long_paths;
    int before = weft_test_failures;
    hostile_env_snapshot env;

    if (g_fixture_dir == NULL || g_fixture_dir[0] == '\0') {
        TEST_FAIL("loader.explicit_paths_overlong", "fixture dir not set");
        return 1;
    }
    if (!host_default_libffi_path(host_ffi, sizeof(host_ffi))) {
        loader_case_skip("no host-default x86 libffi.so.6 available to "
                         "detect default-directory fallback");
        return 0;
    }
    snprintf(evil_dir, sizeof(evil_dir), "%s/policy/evil", g_fixture_dir);
    long_paths = make_overlong_library_path(5000);
    if (long_paths == NULL) {
        TEST_FAIL("loader.explicit_paths_overlong", "out of memory");
        return 1;
    }

    /* 5.2 boundary: an over-long explicit entry must be skipped without
     * overflowing AddPath's 4096-byte stack buffer, and an explicit config
     * with no usable entries must stay isolated (empty search path, no
     * fallback to host defaults or hostile env). */
    save_hostile_loader_env(&env);
    install_hostile_loader_env(evil_dir);
    init_config_with_paths(&cfg, long_paths);
    w = weft_load(&cfg);
    ASSERT_NOT_NULL(w, "loader.explicit_paths_overlong.load");
    if (w != NULL) {
        h = weft_dlopen(w, "libffi.so.6", RTLD_NOW);
        if (h != NULL) {
            TEST_FAIL("loader.explicit_paths_overlong.host_default_fallback",
                      "over-long explicit library_paths fell back to host "
                      "default %s", host_ffi);
            weft_dlclose(w, h);
        } else {
            const char *err = weft_dlerror(w);
            ASSERT_TRUE(err != NULL && err[0] != '\0',
                        "loader.explicit_paths_overlong.error_diagnostic");
        }
        weft_unload(w);
    }
    restore_hostile_loader_env(&env);
    free(long_paths);
    return weft_test_failures == before ? 0 : 1;
}

static int case_explicit_paths_overlong_plus_valid(void)
{
    weft_ctx *w;
    void *h;
    weft_config cfg;
    char origin_dir[PATH_MAX];
    char parent[PATH_MAX];
    char *long_paths;
    char *combined;
    size_t combined_len;
    int before = weft_test_failures;

    if (g_fixture_dir == NULL || g_fixture_dir[0] == '\0') {
        TEST_FAIL("loader.explicit_paths_overlong_valid",
                  "fixture dir not set");
        return 1;
    }
    snprintf(origin_dir, sizeof(origin_dir), "%s/policy/origin",
             g_fixture_dir);
    if (policy_fixture_path(parent, sizeof(parent), "origin",
                            "libpolicy_origin_parent.so") != 0 ||
        !file_readable(parent)) {
        TEST_FAIL("loader.explicit_paths_overlong_valid",
                  "fixture missing: %s", parent);
        return 1;
    }
    long_paths = make_overlong_library_path(5000);
    if (long_paths == NULL) {
        TEST_FAIL("loader.explicit_paths_overlong_valid", "out of memory");
        return 1;
    }
    combined_len = strlen(origin_dir) + 1 + strlen(long_paths) + 1;
    combined = malloc(combined_len);
    if (combined == NULL) {
        free(long_paths);
        TEST_FAIL("loader.explicit_paths_overlong_valid", "out of memory");
        return 1;
    }
    snprintf(combined, combined_len, "%s:%s", origin_dir, long_paths);

    /* Valid entries remain usable alongside a skipped over-long entry. */
    init_config_with_paths(&cfg, combined);
    w = weft_load(&cfg);
    ASSERT_NOT_NULL(w, "loader.explicit_paths_overlong_valid.load");
    if (w != NULL) {
        h = weft_dlopen(w, "libpolicy_origin_parent.so", RTLD_NOW);
        ASSERT_NOT_NULL(h, "loader.explicit_paths_overlong_valid.dlopen");
        if (h != NULL) {
            ASSERT_EQ(call_i0(w, h, "policy_origin_parent_call"), 42,
                      "loader.explicit_paths_overlong_valid.call_origin_dep");
            weft_dlclose(w, h);
        }
        weft_unload(w);
    }
    free(combined);
    free(long_paths);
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

static int case_timeout_ms(void)
{
    const char *v = getenv("WEFT_CASE_TIMEOUT");
    if (v != NULL && v[0] != '\0') {
        char *end = NULL;
        long sec = strtol(v, &end, 10);
        if (end != NULL && *end == '\0' && sec > 0)
            return (int)(sec * 1000);
    }
    return 10000;
}

static int wait_child_timeout(pid_t pid, int *status, int timeout_ms,
                              int *timed_out)
{
    int elapsed = 0;
    *timed_out = 0;
    for (;;) {
        pid_t r = waitpid(pid, status, WNOHANG);
        if (r == pid) {
            if (WIFSIGNALED(*status))
                (void)kill(-pid, SIGKILL);
            return 0;
        }
        if (r < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (elapsed >= timeout_ms) {
            *timed_out = 1;
            (void)kill(-pid, SIGKILL);
            (void)kill(pid, SIGKILL);
            while (waitpid(pid, status, 0) < 0 && errno == EINTR)
                ;
            (void)kill(-pid, SIGKILL);
            return 0;
        }
        usleep(10000);
        elapsed += 10;
    }
}

static int run_one_case(const struct case_entry *c, int no_fork)
{
    g_current_case = c->name;
    g_case_skip = 0;
    g_case_skip_reason[0] = '\0';
    if (no_fork) {
        int before = weft_test_failures;
        int rc = c->fn();
        if (g_case_skip)
            return 0;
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
            (void)setpgid(0, 0);
            int before = weft_test_failures;
            int rc = c->fn();
            fflush(stdout);
            if (g_case_skip)
                _exit(77);
            _exit((rc == 0 && weft_test_failures == before) ? 0 : 1);
        }
        (void)setpgid(pid, pid);
        {
            int timed_out = 0;
            int timeout_ms = case_timeout_ms();
            if (wait_child_timeout(pid, &status, timeout_ms, &timed_out) < 0) {
                TEST_FAIL(c->name, "waitpid failed: %s", strerror(errno));
                return 1;
            }
            if (timed_out) {
                TEST_FAIL(c->name, "child timed out after %dms", timeout_ms);
                return 1;
            }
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
        if (WEXITSTATUS(status) == 77) {
            /* Child already printed an auditable [SKIP] line; do not count
             * a skipped dependency check as a passed case. */
            return 0;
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
        { "loader.explicit_paths_isolation", case_explicit_paths_isolation },
        { "loader.explicit_paths_origin_rpath",
          case_explicit_paths_origin_rpath },
        { "loader.env_not_searched", case_env_not_searched_for_explicit_paths },
        { "loader.explicit_path_libc_wrapped",
          case_explicit_path_libc_wrapped },
        { "loader.runtime_category_libstdcxx",
          case_runtime_category_libstdcxx },
        { "loader.runtime_category_libgcc",
          case_runtime_category_libgcc },
        { "loader.default_search_regression", case_default_search_regression },
        { "loader.explicit_paths_whitespace",
          case_explicit_paths_whitespace_trimmed },
        { "loader.blank_paths_use_default", case_blank_paths_use_default },
        { "loader.default_env_not_searched", case_default_env_not_searched },
        { "loader.explicit_paths_overlong",
          case_explicit_paths_overlong_entry },
        { "loader.explicit_paths_overlong_valid",
          case_explicit_paths_overlong_plus_valid },
        { "loader.direct_engine_policy",
          case_direct_engine_default_policy_matches_oracle },
        { "loader.ifunc_relative_soname_now",
          case_ifunc_relative_soname_now },
        { "loader.ifunc_relative_soname_lazy_bindnow",
          case_ifunc_relative_soname_lazy_bindnow },
        { "loader.ifunc_default_search", case_ifunc_default_search_path },
        { "loader.ifunc_same_name", case_ifunc_same_name_two_libs },
        { "loader.ifunc_many_over_64", case_ifunc_many_over_64 },
        { "loader.ifunc_chain_over_32", case_ifunc_chain_over_32 },
        { "loader.ifunc_cross_page", case_ifunc_cross_page_slot },
        { "loader.ifunc_resolver_reentry", case_ifunc_resolver_reentry },
        { "loader.ifunc_irelative_local", case_ifunc_irelative_local_hidden },
        { "loader.elf_graph", case_elf_graph_iffunc_and_limits },
        { "loader.elf_sstrip", case_elf_sstrip_ifunc_and_version },
        { "loader.dlclose_dependency", case_dlclose_dependency_and_stub_ownership },
        { "loader.global_stub_shared_dependency",
          case_global_stub_shared_dependency },
        { "loader.global_hostfunc_pseudo",
          case_global_hostfunc_and_pseudo_stub },
        { "loader.unload_stub_lifetime", case_unload_stub_lifetime },
        { "loader.dlclose_ranges_oom", case_dlclose_ranges_oom_failclosed },
        { "loader.hostdata_runtime", case_hostdata_runtime_mappings },
        { "loader.wrapped_quiesce", case_wrapped_final_close_quiesce },
        { "loader.path_alias_close_busy", case_path_alias_close_busy },
        { "loader.path_alias_independent",
          case_path_alias_independent_duplicates },
        { "loader.realloc_fini_reentry", case_realloc_fini_reentry },
        { "loader.active_indirect", case_active_indirect_cross_elf },
        { "loader.rollback_callback", case_rollback_callback_scope },
        { "loader.fixup_escape", case_fixup_exemption_no_escape },
        { "loader.unloading_snapshot_oom", case_unloading_snapshot_oom },
        { "loader.snapshot_owner_isolation", case_snapshot_owner_isolation },
        { "loader.rollback_shared_dependency",
          case_rollback_shared_dependency },
        { "loader.wrapped_resource_cycle",
          case_wrapped_libc_resource_cycle },
        { "loader.atfork_release", case_atfork_release_on_unload },
        { "loader.atfork_nodelete", case_atfork_nodelete_retention },
        { "loader.atfork_refs", case_atfork_multi_ref_retention },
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
    if (loader_init_tmpdir() != 0) {
        TEST_FAIL("loader.setup",
                  "cannot create controlled temp root under TMPDIR: %s",
                  strerror(errno));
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
                loader_cleanup_tmpdir();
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
            /* Parent-side cleanup after every case, including crash/timeout:
             * child processes may have left event-log mkstemp files. */
            loader_clear_tmp_contents();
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
    loader_cleanup_tmpdir();
    if (failed != 0) {
        printf("[FAIL] loader.suite: %d/%zu cases failed\n", failed, ncases);
        return 1;
    }
    return 0;
}
