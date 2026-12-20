/*
 * Unit tests for the Weft runtime context / error / log module (task 6.1).
 *
 * The test binary provides strong mock definitions of the weak engine hooks
 * used by src/runtime/context.c (weft_engine_init/cleanup/dlerror), so the
 * root weft_core target does not need to link libweft-engine.so.
 */
#define _GNU_SOURCE

#include <dirent.h>
#include <dlfcn.h>
#include <malloc.h>
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "loader/dl_api.h"
#include "runtime/weft_runtime.h"

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(cond)                                                            \
    do {                                                                       \
        g_checks++;                                                            \
        if (!(cond)) {                                                         \
            g_failures++;                                                      \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__,  \
                    #cond);                                                    \
        }                                                                      \
    } while (0)

#define CHECK_STR_CONTAINS(haystack, needle)                                   \
    do {                                                                       \
        const char *_hs = (haystack);                                          \
        const char *_nd = (needle);                                            \
        g_checks++;                                                            \
        if (_hs == NULL || strstr(_hs, _nd) == NULL) {                         \
            g_failures++;                                                      \
            fprintf(stderr, "%s:%d: expected '%s' to contain '%s' (got: %s)\n",\
                    __FILE__, __LINE__, _hs ? _hs : "<null>", _nd,             \
                    _hs ? _hs : "<null>");                                     \
        }                                                                      \
    } while (0)

/* Temp directories follow TMPDIR, are unique, and are removed on normal exit,
 * failure returns, and atexit cleanup. */
static char g_test_tmpdirs[16][512];
static int g_test_tmpdirs_count = 0;
static int g_test_tmpdirs_atexit = 0;

static void remove_tree(const char *path)
{
    DIR *d = opendir(path);
    if (d != NULL) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            char child[1024];
            struct stat st;
            if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
                continue;
            if (snprintf(child, sizeof(child), "%s/%s", path, e->d_name) >=
                (int)sizeof(child))
                continue;
            if (lstat(child, &st) == 0 && S_ISDIR(st.st_mode))
                remove_tree(child);
            else
                unlink(child);
        }
        closedir(d);
    }
    rmdir(path);
}

static void cleanup_test_tmpdirs(void);

static void cleanup_tmpdir_signal(int sig)
{
    cleanup_test_tmpdirs();
    signal(sig, SIG_DFL);
    raise(sig);
}

static void cleanup_test_tmpdirs(void)
{
    int i;
    for (i = 0; i < g_test_tmpdirs_count; i++) {
        if (g_test_tmpdirs[i][0] != '\0') {
            remove_tree(g_test_tmpdirs[i]);
            g_test_tmpdirs[i][0] = '\0';
        }
    }
    g_test_tmpdirs_count = 0;
}

static int make_test_tmpdir(char *out, size_t cap, const char *prefix)
{
    const char *base = getenv("TMPDIR");
    int n;
    if (base == NULL || base[0] == '\0')
        base = "/tmp";
    n = snprintf(out, cap, "%s/%s.XXXXXX", base, prefix);
    if (n <= 0 || (size_t)n >= cap)
        return 0;
    if (mkdtemp(out) == NULL)
        return 0;
    if (!g_test_tmpdirs_atexit) {
        atexit(cleanup_test_tmpdirs);
        signal(SIGINT, cleanup_tmpdir_signal);
        signal(SIGTERM, cleanup_tmpdir_signal);
        signal(SIGABRT, cleanup_tmpdir_signal);
        g_test_tmpdirs_atexit = 1;
    }
    if (g_test_tmpdirs_count < (int)(sizeof(g_test_tmpdirs) /
                                     sizeof(g_test_tmpdirs[0]))) {
        snprintf(g_test_tmpdirs[g_test_tmpdirs_count],
                 sizeof(g_test_tmpdirs[0]), "%s", out);
        g_test_tmpdirs_count++;
    }
    return 1;
}

/* ------------------------------------------------------------------------- */
/* Mock engine (strong definitions satisfy weak references in context.c)     */
/* ------------------------------------------------------------------------- */

static pthread_mutex_t g_mock_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_mock_token = 0x5EED;
static int g_init_calls = 0;
static int g_cleanup_calls = 0;
static int g_live_engines = 0;
static int g_last_cleanup_was_null = 0;
static weft_engine *g_last_cleanup_engine = NULL;

static weft_engine_config g_last_cfg;
static int g_last_cfg_valid = 0;
static int g_last_lib_was_null = 0;
static int g_last_log_was_null = 0;
static char g_last_library_paths[512];
static char g_last_log_path[512];

/* Failure injection controls. */
static int g_mock_init_status = WEFT_OK;
static int g_mock_init_fail_with_out = 0;
static int g_mock_init_out_null = 0;
static const char *g_mock_error_text = NULL;

/* Task 2.5 controls: deterministic blocking inside mock engine hooks,
 * captured callback dispatcher/token, cleanup reentry and lock-order probe. */
enum {
    MOCK_BLOCK_NONE = 0,
    MOCK_BLOCK_DLOPEN = 1,
    MOCK_BLOCK_DLSYM = 2,
    MOCK_BLOCK_DLCLOSE = 3,
    MOCK_BLOCK_CALL = 4,
    MOCK_BLOCK_SIGNAL = 5,
    MOCK_BLOCK_CALLBACK = 6
};
static pthread_mutex_t g_block_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_block_cv = PTHREAD_COND_INITIALIZER;
static int g_block_op = MOCK_BLOCK_NONE;
static int g_block_entered = 0;
static int g_block_release = 0;

static weft_engine_callback_dispatch_fn g_mock_dispatch_fn = NULL;
static void *g_mock_dispatch_user = NULL;
static const void *g_mock_bridge_entry = NULL;
static char g_mock_bridge_sig[64];
static uint32_t g_mock_bridge_token = 0;

static int g_mock_cleanup_action = 0;
static int g_mock_cleanup_reentered = 0;
static int g_mock_dlclose_calls = 0;

static pthread_mutex_t g_cleanup_reentry_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cleanup_reentry_cv = PTHREAD_COND_INITIALIZER;
static int g_cleanup_reentry_entered = 0;
static int g_cleanup_reentry_allow = 0;
static int g_cleanup_reentry_done = 0;
static int g_cleanup_reentry_nested_nonnull = -1;

static int g_mock_hook_reenter = 0;
static int g_mock_hook_reenter_done = 0;
static int g_mock_hook_reenter_rc = -999;
static weft_ctx *g_mock_hook_ctx = NULL;
static int g_mock_hook_data = 0x1234;

static void mock_block_set(int op)
{
    pthread_mutex_lock(&g_block_mu);
    g_block_op = op;
    g_block_entered = 0;
    g_block_release = 0;
    pthread_mutex_unlock(&g_block_mu);
}

static void mock_block_release(void)
{
    pthread_mutex_lock(&g_block_mu);
    g_block_release = 1;
    pthread_cond_broadcast(&g_block_cv);
    pthread_mutex_unlock(&g_block_mu);
}

static void mock_block_wait_entered(void)
{
    pthread_mutex_lock(&g_block_mu);
    while (!g_block_entered)
        pthread_cond_wait(&g_block_cv, &g_block_mu);
    pthread_mutex_unlock(&g_block_mu);
}

static void mock_block_maybe(int op)
{
    pthread_mutex_lock(&g_block_mu);
    if (g_block_op == op) {
        g_block_entered = 1;
        pthread_cond_broadcast(&g_block_cv);
        while (!g_block_release)
            pthread_cond_wait(&g_block_cv, &g_block_mu);
    }
    pthread_mutex_unlock(&g_block_mu);
}

static void mock_block_reset(void)
{
    pthread_mutex_lock(&g_block_mu);
    g_block_op = MOCK_BLOCK_NONE;
    g_block_entered = 0;
    g_block_release = 0;
    pthread_mutex_unlock(&g_block_mu);
}

static void mock_reset(void)
{
    pthread_mutex_lock(&g_mock_mu);
    g_init_calls = 0;
    g_cleanup_calls = 0;
    g_live_engines = 0;
    g_last_cleanup_was_null = 0;
    g_last_cleanup_engine = NULL;
    memset(&g_last_cfg, 0, sizeof(g_last_cfg));
    g_last_cfg_valid = 0;
    g_last_lib_was_null = 0;
    g_last_log_was_null = 0;
    g_last_library_paths[0] = '\0';
    g_last_log_path[0] = '\0';
    g_mock_init_status = WEFT_OK;
    g_mock_init_fail_with_out = 0;
    g_mock_init_out_null = 0;
    g_mock_error_text = NULL;
    g_mock_dispatch_fn = NULL;
    g_mock_dispatch_user = NULL;
    g_mock_bridge_entry = NULL;
    g_mock_bridge_sig[0] = '\0';
    g_mock_bridge_token = 0;
    g_mock_cleanup_action = 0;
    g_mock_cleanup_reentered = 0;
    g_mock_dlclose_calls = 0;
    pthread_mutex_lock(&g_cleanup_reentry_mu);
    g_cleanup_reentry_entered = 0;
    g_cleanup_reentry_allow = 0;
    g_cleanup_reentry_done = 0;
    g_cleanup_reentry_nested_nonnull = -1;
    pthread_mutex_unlock(&g_cleanup_reentry_mu);
    g_mock_hook_reenter = 0;
    g_mock_hook_reenter_done = 0;
    g_mock_hook_reenter_rc = -999;
    g_mock_hook_ctx = NULL;
    pthread_mutex_unlock(&g_mock_mu);
    mock_block_reset();
}

static void mock_snapshot_cfg_locked(const weft_engine_config *cfg)
{
    if (!cfg) {
        g_last_cfg_valid = 0;
        g_last_lib_was_null = 1;
        g_last_log_was_null = 1;
        return;
    }
    g_last_cfg = *cfg;
    g_last_cfg_valid = 1;
    g_last_lib_was_null = (cfg->library_paths == NULL);
    g_last_log_was_null = (cfg->log_path == NULL);
    if (cfg->library_paths)
        snprintf(g_last_library_paths, sizeof(g_last_library_paths), "%s",
                 cfg->library_paths);
    else
        g_last_library_paths[0] = '\0';
    if (cfg->log_path)
        snprintf(g_last_log_path, sizeof(g_last_log_path), "%s",
                 cfg->log_path);
    else
        g_last_log_path[0] = '\0';
}

int weft_engine_init(const weft_engine_config *cfg, weft_engine **out)
{
    int status;

    pthread_mutex_lock(&g_mock_mu);
    g_init_calls++;
    mock_snapshot_cfg_locked(cfg);
    status = g_mock_init_status;
    if (out)
        *out = NULL;
    if (status != WEFT_OK) {
        if (out && g_mock_init_fail_with_out)
            *out = (weft_engine *)(void *)&g_mock_token;
        pthread_mutex_unlock(&g_mock_mu);
        return status;
    }
    if (g_mock_init_out_null) {
        pthread_mutex_unlock(&g_mock_mu);
        return WEFT_OK;
    }
    if (!out) {
        pthread_mutex_unlock(&g_mock_mu);
        return WEFT_ERR_INVALID;
    }
    g_live_engines++;
    *out = (weft_engine *)(void *)&g_mock_token;
    pthread_mutex_unlock(&g_mock_mu);
    return WEFT_OK;
}

void weft_engine_cleanup(weft_engine *e)
{
    int action;

    pthread_mutex_lock(&g_mock_mu);
    g_cleanup_calls++;
    g_last_cleanup_engine = e;
    if (!e) {
        g_last_cleanup_was_null = 1;
    } else if (e == (weft_engine *)(void *)&g_mock_token) {
        if (g_live_engines > 0)
            g_live_engines--;
    }
    action = g_mock_cleanup_action;
    if (action)
        g_mock_cleanup_action = 0;
    pthread_mutex_unlock(&g_mock_mu);

    if (action == 1) {
        const char *err;
        weft_ctx *nested;
        g_mock_cleanup_reentered = 1;
        /* fini/cleanup reentry: both calls must not deadlock. */
        err = weft_dlerror(NULL);
        (void)err;
        nested = weft_load(NULL);
        if (nested != NULL) {
            /* Do not tear down recursively from inside cleanup; child exits
             * immediately after the outer unload completes. */
        }
    }
    if (action == 2) {
        weft_ctx *nested;
        pthread_mutex_lock(&g_cleanup_reentry_mu);
        g_cleanup_reentry_entered = 1;
        pthread_cond_broadcast(&g_cleanup_reentry_cv);
        while (!g_cleanup_reentry_allow)
            pthread_cond_wait(&g_cleanup_reentry_cv, &g_cleanup_reentry_mu);
        pthread_mutex_unlock(&g_cleanup_reentry_mu);
        nested = weft_load(NULL);
        pthread_mutex_lock(&g_cleanup_reentry_mu);
        g_cleanup_reentry_done = 1;
        g_cleanup_reentry_nested_nonnull = nested != NULL;
        pthread_cond_broadcast(&g_cleanup_reentry_cv);
        pthread_mutex_unlock(&g_cleanup_reentry_mu);
    }
}

const char *weft_engine_dlerror(weft_engine *e)
{
    (void)e;
    return g_mock_error_text ? g_mock_error_text : "mock engine error";
}

/* Remaining 10 engine entry points so the centralized full-table bridge
 * resolves entirely from strong mock symbols in this unit-test binary. */
static int s_mock_token;
void *weft_engine_dlopen(weft_engine *e, const char *path, int mode)
{
    (void)e; (void)path; (void)mode;
    mock_block_maybe(MOCK_BLOCK_DLOPEN);
    return (void *)&s_mock_token;
}
void *weft_engine_dlsym(weft_engine *e, void *handle, const char *name)
{
    (void)e; (void)handle; (void)name;
    mock_block_maybe(MOCK_BLOCK_DLSYM);
    return (void *)&s_mock_token;
}
int weft_engine_dlclose(weft_engine *e, void *handle)
{
    (void)e; (void)handle;
    pthread_mutex_lock(&g_mock_mu);
    g_mock_dlclose_calls++;
    pthread_mutex_unlock(&g_mock_mu);
    mock_block_maybe(MOCK_BLOCK_DLCLOSE);
    return WEFT_OK;
}
int weft_engine_dlinfo(weft_engine *e, void *handle, int req, void *arg)
{
    (void)e; (void)handle; (void)req; (void)arg;
    return WEFT_OK;
}
int weft_engine_call(weft_engine *e, void *entry, weft_guest_regs *regs)
{
    (void)e; (void)entry;
    mock_block_maybe(MOCK_BLOCK_CALL);
    if (regs) regs->rax = 42;
    return WEFT_OK;
}
void *weft_engine_make_callback_bridge(weft_engine *e, const void *host_entry,
                                       const char *signature, uint32_t token)
{
    (void)e;
    pthread_mutex_lock(&g_mock_mu);
    g_mock_bridge_entry = host_entry;
    if (signature)
        snprintf(g_mock_bridge_sig, sizeof(g_mock_bridge_sig), "%s",
                 signature);
    else
        g_mock_bridge_sig[0] = '\0';
    g_mock_bridge_token = token;
    pthread_mutex_unlock(&g_mock_mu);
    return (void *)&s_mock_token;
}
int weft_engine_set_symbol_resolver(weft_engine *e, void *fn, void *user)
{
    (void)e; (void)fn; (void)user;
    if (g_mock_hook_reenter && !g_mock_hook_reenter_done &&
        g_mock_hook_ctx != NULL) {
        g_mock_hook_reenter_done = 1;
        /* Re-enter a callback API that normally takes g_cb_lock. If the
         * module calls this hook while holding g_cb_lock, this self-deadlocks
         * (must be invoked outside internal locks per D3). */
        g_mock_hook_reenter_rc = weft_register_hostdata(
            g_mock_hook_ctx, &g_mock_hook_data, "hook_reentry_data");
    }
    return WEFT_OK;
}
int weft_engine_handle_signal(weft_engine *e, int sig, siginfo_t *info,
                              ucontext_t *uc)
{
    (void)e; (void)sig; (void)info; (void)uc;
    mock_block_maybe(MOCK_BLOCK_SIGNAL);
    return WEFT_SIGNAL_HANDLED;
}
int weft_engine_set_callback_dispatcher(
    weft_engine *e, weft_engine_callback_dispatch_fn fn, void *user)
{
    (void)e;
    pthread_mutex_lock(&g_mock_mu);
    g_mock_dispatch_fn = fn;
    g_mock_dispatch_user = user;
    pthread_mutex_unlock(&g_mock_mu);
    return WEFT_OK;
}
int weft_engine_invalidate_callback_bridge(weft_engine *e,
                                           const void *host_entry,
                                           const char *signature)
{
    (void)e; (void)host_entry; (void)signature;
    return WEFT_OK;
}

static int mock_get_init_calls(void)
{
    int v;
    pthread_mutex_lock(&g_mock_mu);
    v = g_init_calls;
    pthread_mutex_unlock(&g_mock_mu);
    return v;
}

static int mock_get_cleanup_calls(void)
{
    int v;
    pthread_mutex_lock(&g_mock_mu);
    v = g_cleanup_calls;
    pthread_mutex_unlock(&g_mock_mu);
    return v;
}

static int mock_get_live_engines(void)
{
    int v;
    pthread_mutex_lock(&g_mock_mu);
    v = g_live_engines;
    pthread_mutex_unlock(&g_mock_mu);
    return v;
}

static int mock_get_dlclose_calls(void)
{
    int v;
    pthread_mutex_lock(&g_mock_mu);
    v = g_mock_dlclose_calls;
    pthread_mutex_unlock(&g_mock_mu);
    return v;
}

/* ------------------------------------------------------------------------- */
/* File helpers                                                              */
/* ------------------------------------------------------------------------- */

static char *read_file_text(const char *path, size_t *out_len)
{
    FILE *f = fopen(path, "rb");
    long sz;
    char *buf;

    if (!f)
        return NULL;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    sz = ftell(f);
    if (sz < 0) {
        fclose(f);
        return NULL;
    }
    rewind(f);
    buf = (char *)malloc((size_t)sz + 1);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    if (fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
        free(buf);
        fclose(f);
        return NULL;
    }
    buf[sz] = '\0';
    fclose(f);
    if (out_len)
        *out_len = (size_t)sz;
    return buf;
}

static int count_lines(const char *text)
{
    int lines = 0;
    const char *p;

    if (!text)
        return 0;
    for (p = text; *p; p++) {
        if (*p == '\n')
            lines++;
    }
    return lines;
}

/* ------------------------------------------------------------------------- */
/* Configuration and lifecycle tests                                         */
/* ------------------------------------------------------------------------- */

static void test_default_config_and_forwarding(void)
{
    weft_ctx *w;

    mock_reset();
    w = weft_load(NULL);
    CHECK(w != NULL);
    if (!w)
        return;
    CHECK(w->engine == (weft_engine *)(void *)&g_mock_token);
    CHECK(mock_get_init_calls() == 1);
    CHECK(mock_get_cleanup_calls() == 0);
    CHECK(mock_get_live_engines() == 1);

    pthread_mutex_lock(&g_mock_mu);
    CHECK(g_last_cfg_valid == 1);
    CHECK(g_last_cfg.dynarec == -1);
    CHECK(g_last_cfg.trace == 0);
    CHECK(g_last_cfg.exit_policy == WEFT_EXIT_LINUX);
    CHECK(g_last_cfg.host_dispatch_signal == 0);
    CHECK(g_last_cfg.guest_stack_size == 0);
    CHECK(g_last_lib_was_null == 1);
    CHECK(g_last_log_was_null == 1);
    CHECK(g_last_cfg.library_paths == NULL);
    CHECK(g_last_cfg.log_path == NULL);
    pthread_mutex_unlock(&g_mock_mu);

    /* Successful weft_load clears any previous global error. */
    CHECK(weft_error_set(NULL, "stale-global-error") == WEFT_OK);
    CHECK(weft_dlerror(NULL) != NULL);

    CHECK(weft_unload(w) == WEFT_OK);
    CHECK(mock_get_cleanup_calls() == 1);
    CHECK(mock_get_live_engines() == 0);
    CHECK(weft_dlerror(NULL) == NULL);

    /* Explicit configuration forwarding, dynarec=0 and dynarec=1. */
    {
        char dir[512];
        char logpath[512];
        char libbuf[256] = "/opt/weft/libA:/opt/weft/libB";
        char expected_lib[256];
        int dyn;

        if (!make_test_tmpdir(dir, sizeof(dir), "weft_ctx")) {
            CHECK(0);
            return;
        }
        snprintf(logpath, sizeof(logpath), "%s/engine.log", dir);
        snprintf(expected_lib, sizeof(expected_lib), "%s", libbuf);

        for (dyn = 0; dyn <= 1; dyn++) {
            weft_config cfg;
            int i;
            memset(&cfg, 0, sizeof(cfg));
            cfg.struct_size = sizeof(cfg);
            cfg.abi_version = WEFT_ABI_VERSION;
            cfg.library_paths = libbuf;
            cfg.dynarec = dyn;
            cfg.trace = 1;
            cfg.log_path = logpath;
            cfg.exit_policy =
                dyn == 0 ? WEFT_EXIT_PARK : WEFT_EXIT_RETURN_ERROR;
            cfg.host_dispatch_signal = 1;
            cfg.guest_stack_size = 128u * 1024u;

            mock_reset();
            /* Let weft_load clear the stale global error set above. */
            CHECK(weft_error_set(NULL, "should-be-cleared") == WEFT_OK);
            w = weft_load(&cfg);
            CHECK(w != NULL);
            if (!w)
                continue;
            CHECK(weft_dlerror(NULL) == NULL);
            CHECK(w->engine == (weft_engine *)(void *)&g_mock_token);
            CHECK(mock_get_init_calls() == 1);

            pthread_mutex_lock(&g_mock_mu);
            CHECK(g_last_cfg_valid == 1);
            CHECK(g_last_cfg.dynarec == dyn);
            CHECK(g_last_cfg.trace == 1);
            CHECK(g_last_cfg.exit_policy ==
                  (dyn == 0 ? WEFT_EXIT_PARK : WEFT_EXIT_RETURN_ERROR));
            CHECK(g_last_cfg.host_dispatch_signal == 1);
            CHECK(g_last_cfg.guest_stack_size == 128u * 1024u);
            CHECK(g_last_lib_was_null == 0);
            CHECK(g_last_log_was_null == 0);
            CHECK(strcmp(g_last_library_paths, expected_lib) == 0);
            CHECK(strcmp(g_last_log_path, logpath) == 0);
            pthread_mutex_unlock(&g_mock_mu);

            /* Context owns copies of config strings. */
            CHECK(w->library_paths != NULL);
            CHECK(w->log_path != NULL);
            CHECK(w->library_paths != libbuf);
            CHECK(strcmp(w->library_paths, expected_lib) == 0);
            CHECK(strcmp(w->log_path, logpath) == 0);
            for (i = 0; libbuf[i]; i++)
                libbuf[i] = 'X';
            CHECK(strcmp(w->library_paths, expected_lib) == 0);
            snprintf(libbuf, sizeof(libbuf), "%s", expected_lib);

            CHECK(weft_unload(w) == WEFT_OK);
            CHECK(mock_get_cleanup_calls() == 1);
        }
        unlink(logpath);
        rmdir(dir);
    }
}

static void check_invalid_config(const weft_config *cfg, const char *needle)
{
    weft_ctx *w;
    const char *err;

    mock_reset();
    w = weft_load(cfg);
    CHECK(w == NULL);
    if (w)
        weft_unload(w);
    CHECK(mock_get_init_calls() == 0);
    CHECK(mock_get_cleanup_calls() == 0);
    err = weft_dlerror(NULL);
    CHECK(err != NULL);
    if (err) {
        CHECK(err[0] != '\0');
        if (needle)
            CHECK_STR_CONTAINS(err, needle);
    }
    /* POSIX dlerror semantics: consumed on read. */
    CHECK(weft_dlerror(NULL) == NULL);
}

static void test_invalid_configs(void)
{
    weft_config cfg;

    memset(&cfg, 0, sizeof(cfg));

    cfg.struct_size = sizeof(cfg);

    cfg.abi_version = WEFT_ABI_VERSION;
    cfg.exit_policy = (weft_exit_policy)123;
    check_invalid_config(&cfg, "exit_policy");

    memset(&cfg, 0, sizeof(cfg));

    cfg.struct_size = sizeof(cfg);

    cfg.abi_version = WEFT_ABI_VERSION;
    cfg.exit_policy = (weft_exit_policy)-1;
    check_invalid_config(&cfg, "exit_policy");

    memset(&cfg, 0, sizeof(cfg));

    cfg.struct_size = sizeof(cfg);

    cfg.abi_version = WEFT_ABI_VERSION;
    cfg.dynarec = 2;
    check_invalid_config(&cfg, "dynarec");

    memset(&cfg, 0, sizeof(cfg));

    cfg.struct_size = sizeof(cfg);

    cfg.abi_version = WEFT_ABI_VERSION;
    cfg.dynarec = -2;
    check_invalid_config(&cfg, "dynarec");

    memset(&cfg, 0, sizeof(cfg));

    cfg.struct_size = sizeof(cfg);

    cfg.abi_version = WEFT_ABI_VERSION;
    cfg.trace = 2;
    check_invalid_config(&cfg, "trace");

    memset(&cfg, 0, sizeof(cfg));

    cfg.struct_size = sizeof(cfg);

    cfg.abi_version = WEFT_ABI_VERSION;
    cfg.trace = -1;
    check_invalid_config(&cfg, "trace");

    memset(&cfg, 0, sizeof(cfg));

    cfg.struct_size = sizeof(cfg);

    cfg.abi_version = WEFT_ABI_VERSION;
    cfg.host_dispatch_signal = 2;
    check_invalid_config(&cfg, "host_dispatch_signal");

    memset(&cfg, 0, sizeof(cfg));

    cfg.struct_size = sizeof(cfg);

    cfg.abi_version = WEFT_ABI_VERSION;
    cfg.host_dispatch_signal = -1;
    check_invalid_config(&cfg, "host_dispatch_signal");

    memset(&cfg, 0, sizeof(cfg));

    cfg.struct_size = sizeof(cfg);

    cfg.abi_version = WEFT_ABI_VERSION;
    cfg.guest_stack_size = 1;
    check_invalid_config(&cfg, "guest_stack_size");

    memset(&cfg, 0, sizeof(cfg));

    cfg.struct_size = sizeof(cfg);

    cfg.abi_version = WEFT_ABI_VERSION;
    cfg.guest_stack_size = 4096;
    check_invalid_config(&cfg, "guest_stack_size");

    memset(&cfg, 0, sizeof(cfg));

    cfg.struct_size = sizeof(cfg);

    cfg.abi_version = WEFT_ABI_VERSION;
    cfg.guest_stack_size = (size_t)2 * 1024u * 1024u * 1024u;
    check_invalid_config(&cfg, "guest_stack_size");

    memset(&cfg, 0, sizeof(cfg));

    cfg.struct_size = sizeof(cfg);

    cfg.abi_version = WEFT_ABI_VERSION;
    cfg.guest_stack_size = (size_t)-1;
    check_invalid_config(&cfg, "guest_stack_size");

    /* Valid boundary values pass validation and reach the engine. */
    memset(&cfg, 0, sizeof(cfg));
    cfg.struct_size = sizeof(cfg);
    cfg.abi_version = WEFT_ABI_VERSION;
    cfg.guest_stack_size = 64u * 1024u;
    mock_reset();
    {
        weft_ctx *w = weft_load(&cfg);
        CHECK(w != NULL);
        if (w) {
            CHECK(mock_get_init_calls() == 1);
            pthread_mutex_lock(&g_mock_mu);
            CHECK(g_last_cfg.guest_stack_size == 64u * 1024u);
            pthread_mutex_unlock(&g_mock_mu);
            CHECK(weft_unload(w) == WEFT_OK);
        }
    }

    memset(&cfg, 0, sizeof(cfg));

    cfg.struct_size = sizeof(cfg);

    cfg.abi_version = WEFT_ABI_VERSION;
    cfg.guest_stack_size = (size_t)1024u * 1024u * 1024u;
    mock_reset();
    {
        weft_ctx *w = weft_load(&cfg);
        CHECK(w != NULL);
        if (w) {
            pthread_mutex_lock(&g_mock_mu);
            CHECK(g_last_cfg.guest_stack_size ==
                  (size_t)1024u * 1024u * 1024u);
            pthread_mutex_unlock(&g_mock_mu);
            CHECK(weft_unload(w) == WEFT_OK);
        }
    }
}

static void test_reference_counting_and_stale_handles(void)
{
    weft_ctx *w1;
    weft_ctx *w2;
    int i;

    mock_reset();
    w1 = weft_load(NULL);
    CHECK(w1 != NULL);
    if (!w1)
        return;
    CHECK(mock_get_init_calls() == 1);
    CHECK(mock_get_cleanup_calls() == 0);

    /* D1 singleton contract: repeated load with the same configuration returns
     * the same active handle and increments its reference count. Current
     * implementation returns a distinct pointer (red evidence). */
    w2 = weft_load(NULL);
    CHECK(w2 != NULL);
    CHECK(w2 == w1);
    CHECK(mock_get_init_calls() == 1);
    CHECK(mock_get_cleanup_calls() == 0);
    if (w2) {
        CHECK(w2->engine == (weft_engine *)(void *)&g_mock_token);
        CHECK(weft_error_set(w2, "still-usable") == WEFT_OK);
        CHECK_STR_CONTAINS(weft_error_peek(w2), "still-usable");
    }

    /* First unload only drops one reference; the singleton handle stays live
     * and usable. */
    CHECK(weft_unload(w1) == WEFT_OK);
    CHECK(mock_get_cleanup_calls() == 0);
    CHECK(mock_get_live_engines() == 1);
    CHECK(weft_ctx_is_live(w2) == 1);

    CHECK(weft_error_set(w2, "post-unload-w1") == WEFT_OK);
    CHECK_STR_CONTAINS(weft_error_get(w2), "post-unload-w1");

    /* Second unload releases the last reference and destroys the engine. */
    CHECK(weft_unload(w2) == WEFT_OK);
    CHECK(mock_get_cleanup_calls() == 1);
    CHECK(mock_get_live_engines() == 0);
    CHECK(weft_ctx_is_live(w1) == 0);
    CHECK(weft_ctx_is_live(w2) == 0);

    /* Reusing the retired handle before reload fails safely. */
    CHECK(weft_unload(w2) != WEFT_OK);
    CHECK_STR_CONTAINS(weft_dlerror(w2), "unknown or already unloaded");
    CHECK(weft_dlerror(w2) == NULL);
    CHECK(mock_get_cleanup_calls() == 1);
    CHECK(mock_get_live_engines() == 0);

    /* NULL unload returns WEFT_ERR_INVALID and is observable via dlerror. */
    CHECK(weft_unload(NULL) == WEFT_ERR_INVALID);
    CHECK(weft_dlerror(NULL) != NULL);
    CHECK(weft_dlerror(NULL) == NULL);

    /* Cleanup(NULL) is safe for the engine contract. */
    weft_engine_cleanup(NULL);
    CHECK(mock_get_cleanup_calls() == 2);
    /* The runtime never calls cleanup(NULL) itself. */
    CHECK(g_last_cleanup_was_null == 1);
    mock_reset();

    /* Repeated load/unload cycles remain stable. */
    for (i = 0; i < 100; i++) {
        weft_ctx *w = weft_load(NULL);
        CHECK(w != NULL);
        if (!w)
            break;
        CHECK(weft_ctx_is_live(w) == 1);
        CHECK(weft_unload(w) == WEFT_OK);
    }
    CHECK(mock_get_init_calls() == 100);
    CHECK(mock_get_cleanup_calls() == 100);
    CHECK(mock_get_live_engines() == 0);
}

static void test_engine_init_failures(void)
{
    weft_config cfg;
    weft_ctx *w;
    const char *err;

    memset(&cfg, 0, sizeof(cfg));

    cfg.struct_size = sizeof(cfg);

    cfg.abi_version = WEFT_ABI_VERSION;

    /* Engine reports an error status and leaves out NULL. */
    mock_reset();
    g_mock_init_status = WEFT_ERR_IO;
    g_mock_error_text = "mock engine cannot open log";
    w = weft_load(&cfg);
    CHECK(w == NULL);
    CHECK(mock_get_init_calls() == 1);
    CHECK(mock_get_cleanup_calls() == 0);
    err = weft_dlerror(NULL);
    CHECK(err != NULL);
    if (err) {
        CHECK(err[0] != '\0');
        CHECK_STR_CONTAINS(err, "engine");
    }
    CHECK(weft_dlerror(NULL) == NULL);

    /* Engine reports an error and also returns a non-NULL engine: include
     * the engine's diagnostic text when available. */
    mock_reset();
    g_mock_init_status = WEFT_ERR_IO;
    g_mock_init_fail_with_out = 1;
    g_mock_error_text = "mock log_path open failed: /bad/log";
    w = weft_load(&cfg);
    CHECK(w == NULL);
    CHECK(mock_get_init_calls() == 1);
    err = weft_dlerror(NULL);
    CHECK(err != NULL);
    if (err) {
        CHECK_STR_CONTAINS(err, "mock log_path open failed");
        CHECK_STR_CONTAINS(err, "/bad/log");
    }
    CHECK(weft_dlerror(NULL) == NULL);

    /* Engine returns WEFT_OK but out == NULL: must be treated as failure. */
    mock_reset();
    g_mock_init_out_null = 1;
    w = weft_load(&cfg);
    CHECK(w == NULL);
    CHECK(mock_get_init_calls() == 1);
    CHECK(mock_get_cleanup_calls() == 0);
    err = weft_dlerror(NULL);
    CHECK(err != NULL);
    if (err)
        CHECK(err[0] != '\0');
    CHECK(weft_dlerror(NULL) == NULL);
    mock_reset();
}

/* ------------------------------------------------------------------------- */
/* Error module tests                                                        */
/* ------------------------------------------------------------------------- */

static void test_error_module(void)
{
    weft_ctx *w1;
    weft_ctx *w2;
    char *long_text;
    size_t long_len;
    const char *msg;
    int i;

    mock_reset();
    w1 = weft_load(NULL);
    w2 = weft_load(NULL);
    CHECK(w1 != NULL);
    CHECK(w2 != NULL);
    if (!w1 || !w2) {
        if (w1)
            weft_unload(w1);
        if (w2)
            weft_unload(w2);
        return;
    }

    /* NULL context (global) error via weft_dlapi internals. */
    weft_error_clear(NULL);
    CHECK(weft_error_peek(NULL) == NULL);
    CHECK(weft_dlerror(NULL) == NULL);
    CHECK(weft_error_set(NULL, "default error %d", 7) == WEFT_OK);
    CHECK_STR_CONTAINS(weft_error_peek(NULL), "default error 7");
    CHECK_STR_CONTAINS(weft_dlerror(NULL), "default error 7");
    CHECK(weft_dlerror(NULL) == NULL);

    /* Singleton context error is isolated from the global NULL-key error. */
    CHECK(weft_error_set(NULL, "global-iso-%d", 1) == WEFT_OK);
    CHECK(weft_error_set(w1, "ctx-one-%d", 1) == WEFT_OK);
    CHECK_STR_CONTAINS(weft_error_peek(NULL), "global-iso-1");
    CHECK_STR_CONTAINS(weft_error_peek(w1), "ctx-one-1");
    CHECK_STR_CONTAINS(weft_dlerror(NULL), "global-iso-1");
    CHECK(weft_dlerror(NULL) == NULL);
    CHECK_STR_CONTAINS(weft_dlerror(w1), "ctx-one-1");
    CHECK(weft_dlerror(w1) == NULL);

    /* Explicit clear. */
    CHECK(weft_error_set(w1, "to-clear") == WEFT_OK);
    weft_error_clear(w1);
    CHECK(weft_error_peek(w1) == NULL);
    CHECK(weft_dlerror(w1) == NULL);

    /* Invalid arguments. */
    CHECK(weft_error_set(w1, NULL) == WEFT_ERR_INVALID);
    CHECK(weft_error_set_text(w1, NULL) == WEFT_ERR_INVALID);
    CHECK(weft_error_set_text(NULL, NULL) == WEFT_ERR_INVALID);

    /* Formatting and truncation. */
    long_len = (size_t)WEFT_DLAPI_ERROR_MAX * 4;
    long_text = (char *)malloc(long_len + 1);
    CHECK(long_text != NULL);
    if (long_text) {
        for (i = 0; i < (int)long_len; i++)
            long_text[i] = (char)('a' + (i % 26));
        long_text[long_len] = '\0';
        CHECK(weft_error_set(w1, "prefix:%s:suffix", long_text) == WEFT_OK);
        msg = weft_error_get(w1);
        CHECK(msg != NULL);
        if (msg) {
            CHECK(strlen(msg) == (size_t)WEFT_DLAPI_ERROR_MAX - 1);
            CHECK(strncmp(msg, "prefix:", 7) == 0);
        }
        CHECK(weft_dlerror(w1) == NULL);
        CHECK(weft_error_set_text(NULL, long_text) == WEFT_OK);
        msg = weft_dlerror(NULL);
        CHECK(msg != NULL);
        if (msg)
            CHECK(strlen(msg) == (size_t)WEFT_DLAPI_ERROR_MAX - 1);
        CHECK(weft_dlerror(NULL) == NULL);
        free(long_text);
    }

    /* Successful weft_load clears the global error. */
    CHECK(weft_error_set(NULL, "clear-on-success") == WEFT_OK);
    {
        weft_ctx *w3 = weft_load(NULL);
        CHECK(w3 != NULL);
        CHECK(weft_dlerror(NULL) == NULL);
        if (w3)
            CHECK(weft_unload(w3) == WEFT_OK);
    }

    CHECK(weft_unload(w1) == WEFT_OK);
    CHECK(weft_unload(w2) == WEFT_OK);
    mock_reset();
}

typedef struct {
    int id;
    weft_ctx *shared_ctx;
    pthread_barrier_t *barrier;
    atomic_int failures;
} tls_arg;

static void *tls_error_thread(void *arg)
{
    tls_arg *a = (tls_arg *)arg;
    int i;

    pthread_barrier_wait(a->barrier);
    for (i = 0; i < 200; i++) {
        char expect_null[64];
        char expect_ctx[64];

        snprintf(expect_null, sizeof(expect_null), "global-t%d-i%d", a->id, i);
        snprintf(expect_ctx, sizeof(expect_ctx), "ctx-t%d-i%d", a->id, i);

        if (weft_error_set(NULL, "%s", expect_null) != WEFT_OK)
            atomic_fetch_add(&a->failures, 1);
        if (weft_error_set(a->shared_ctx, "%s", expect_ctx) != WEFT_OK)
            atomic_fetch_add(&a->failures, 1);

        sched_yield();

        {
            const char *g = weft_error_peek(NULL);
            const char *c = weft_error_peek(a->shared_ctx);
            if (!g || strcmp(g, expect_null) != 0)
                atomic_fetch_add(&a->failures, 1);
            if (!c || strcmp(c, expect_ctx) != 0)
                atomic_fetch_add(&a->failures, 1);
        }
        if (weft_error_get(a->shared_ctx) == NULL)
            atomic_fetch_add(&a->failures, 1);
        if (weft_error_peek(a->shared_ctx) != NULL)
            atomic_fetch_add(&a->failures, 1);
        weft_error_clear(NULL);
    }
    return NULL;
}

static void test_concurrent_error_tls_isolation(void)
{
    enum { NTHREADS = 8 };
    pthread_t tids[NTHREADS];
    tls_arg args[NTHREADS];
    pthread_barrier_t barrier;
    weft_ctx *w;
    int i;

    mock_reset();
    w = weft_load(NULL);
    CHECK(w != NULL);
    if (!w)
        return;

    pthread_barrier_init(&barrier, NULL, NTHREADS);
    for (i = 0; i < NTHREADS; i++) {
        args[i].id = i;
        args[i].shared_ctx = w;
        args[i].barrier = &barrier;
        atomic_init(&args[i].failures, 0);
        CHECK(pthread_create(&tids[i], NULL, tls_error_thread, &args[i]) == 0);
    }
    for (i = 0; i < NTHREADS; i++) {
        pthread_join(tids[i], NULL);
        CHECK(atomic_load(&args[i].failures) == 0);
    }
    pthread_barrier_destroy(&barrier);

    /* Main thread's error state was never touched by worker threads. */
    CHECK(weft_error_peek(w) == NULL);
    CHECK(weft_error_peek(NULL) == NULL);
    CHECK(weft_unload(w) == WEFT_OK);
    mock_reset();
}

/* ------------------------------------------------------------------------- */
/* Log module tests                                                          */
/* ------------------------------------------------------------------------- */

typedef struct {
    weft_log *log;
    int id;
    atomic_int failures;
} log_arg;

static void *log_writer_thread(void *arg)
{
    log_arg *a = (log_arg *)arg;
    int i;

    for (i = 0; i < 25; i++) {
        if (weft_log_write(a->log, "thread-%d-line-%d", a->id, i) != WEFT_OK)
            atomic_fetch_add(&a->failures, 1);
    }
    return NULL;
}

static void test_log_module(void)
{
    char dir[512];
    char path[512];
    char badpath[512];
    char errbuf[256];
    weft_log *log = NULL;
    enum { NTHREADS = 8 };
    pthread_t tids[NTHREADS];
    log_arg args[NTHREADS];
    char *text;
    size_t text_len = 0;
    int i;

    if (!make_test_tmpdir(dir, sizeof(dir), "weft_log")) {
        CHECK(0);
        return;
    }
    snprintf(path, sizeof(path), "%s/weft.log", dir);
    snprintf(badpath, sizeof(badpath), "%s/no_such_dir/weft.log", dir);

    /* Invalid arguments / invalid path. */
    errbuf[0] = '\0';
    CHECK(weft_log_open(NULL, path, errbuf, sizeof(errbuf)) ==
          WEFT_ERR_INVALID);
    CHECK(weft_log_open(&log, badpath, errbuf, sizeof(errbuf)) ==
          WEFT_ERR_IO);
    CHECK(log == NULL);
    CHECK(errbuf[0] != '\0');

    /* A directory path cannot be opened for writing. */
    log = NULL;
    CHECK(weft_log_open(&log, dir, errbuf, sizeof(errbuf)) == WEFT_ERR_IO);
    CHECK(log == NULL);

    /* NULL/empty path selects the stderr sink (no file creation). */
    log = NULL;
    CHECK(weft_log_open(&log, NULL, NULL, 0) == WEFT_OK);
    CHECK(log != NULL);
    weft_log_close(log);
    log = NULL;
    CHECK(weft_log_open(&log, "", NULL, 0) == WEFT_OK);
    CHECK(log != NULL);
    weft_log_close(log);
    log = NULL;
    weft_log_close(NULL);

    /* Open a real file and write from multiple threads. */
    CHECK(weft_log_open(&log, path, errbuf, sizeof(errbuf)) == WEFT_OK);
    CHECK(log != NULL);
    if (!log)
        return;
    CHECK(weft_log_write(NULL, "ignored") == WEFT_ERR_INVALID);
    CHECK(weft_log_write(log, NULL) == WEFT_ERR_INVALID);
    CHECK(weft_log_write(log, "alpha %d %s", 1, "line") == WEFT_OK);

    for (i = 0; i < NTHREADS; i++) {
        args[i].log = log;
        args[i].id = i;
        atomic_init(&args[i].failures, 0);
        CHECK(pthread_create(&tids[i], NULL, log_writer_thread, &args[i]) ==
              0);
    }
    for (i = 0; i < NTHREADS; i++) {
        pthread_join(tids[i], NULL);
        CHECK(atomic_load(&args[i].failures) == 0);
    }
    weft_log_close(log);
    log = NULL;

    text = read_file_text(path, &text_len);
    CHECK(text != NULL);
    CHECK(text_len > 0);
    if (text) {
        CHECK_STR_CONTAINS(text, "alpha 1 line");
        CHECK_STR_CONTAINS(text, "thread-0-line-0");
        CHECK_STR_CONTAINS(text, "thread-7-line-24");
        CHECK(count_lines(text) == 1 + NTHREADS * 25);
        free(text);
    }
    unlink(path);
    rmdir(dir);
}

static void test_context_log_integration(void)
{
    char dir[512];
    char path[512];
    char badpath[512];
    weft_config cfg;
    weft_ctx *w;
    const char *err;
    char *text;
    size_t len = 0;

    if (!make_test_tmpdir(dir, sizeof(dir), "weft_ctxlog")) {
        CHECK(0);
        return;
    }
    snprintf(path, sizeof(path), "%s/weft.log", dir);
    snprintf(badpath, sizeof(badpath), "%s/missing/weft.log", dir);

    /* Invalid log_path fails weft_load with a readable error and does not
     * reach engine_init. */
    memset(&cfg, 0, sizeof(cfg));
    cfg.struct_size = sizeof(cfg);
    cfg.abi_version = WEFT_ABI_VERSION;
    cfg.log_path = badpath;
    mock_reset();
    w = weft_load(&cfg);
    CHECK(w == NULL);
    CHECK(mock_get_init_calls() == 0);
    err = weft_dlerror(NULL);
    CHECK(err != NULL);
    if (err) {
        CHECK(err[0] != '\0');
        CHECK_STR_CONTAINS(err, "log");
    }
    CHECK(weft_dlerror(NULL) == NULL);

    /* Valid log_path records diagnostics at runtime. */
    memset(&cfg, 0, sizeof(cfg));
    cfg.struct_size = sizeof(cfg);
    cfg.abi_version = WEFT_ABI_VERSION;
    cfg.log_path = path;
    mock_reset();
    w = weft_load(&cfg);
    CHECK(w != NULL);
    if (w) {
        CHECK(weft_unload(w) == WEFT_OK);
    }
    text = read_file_text(path, &len);
    CHECK(text != NULL);
    CHECK(len > 0);
    if (text) {
        CHECK_STR_CONTAINS(text, "weft_load");
        CHECK_STR_CONTAINS(text, "weft_unload");
        free(text);
    }
    unlink(path);

    /* Engine failure at init (e.g. engine log_path handling) is propagated. */
    memset(&cfg, 0, sizeof(cfg));
    cfg.struct_size = sizeof(cfg);
    cfg.abi_version = WEFT_ABI_VERSION;
    cfg.log_path = path;
    mock_reset();
    g_mock_init_status = WEFT_ERR_IO;
    g_mock_init_fail_with_out = 1;
    g_mock_error_text = "engine failed to open configured log";
    w = weft_load(&cfg);
    CHECK(w == NULL);
    CHECK(mock_get_init_calls() == 1);
    err = weft_dlerror(NULL);
    CHECK(err != NULL);
    if (err)
        CHECK_STR_CONTAINS(err, "engine failed to open configured log");
    CHECK(weft_dlerror(NULL) == NULL);
    unlink(path);
    rmdir(dir);
    mock_reset();
}

/* ------------------------------------------------------------------------- */
/* Thread-safety / reference counting tests                                  */
/* ------------------------------------------------------------------------- */

typedef struct {
    int id;
    int iterations;
    pthread_barrier_t *barrier;
    atomic_int failures;
} ref_arg;

static void *ref_hold_outer_thread(void *arg)
{
    ref_arg *a = (ref_arg *)arg;
    int i;

    pthread_barrier_wait(a->barrier);
    for (i = 0; i < a->iterations; i++) {
        weft_ctx *w = weft_load(NULL);
        if (!w) {
            atomic_fetch_add(&a->failures, 1);
            continue;
        }
        if (w->engine != (weft_engine *)(void *)&g_mock_token)
            atomic_fetch_add(&a->failures, 1);
        sched_yield();
        if (weft_unload(w) != WEFT_OK)
            atomic_fetch_add(&a->failures, 1);
    }
    return NULL;
}

static void *ref_cycle_thread(void *arg)
{
    ref_arg *a = (ref_arg *)arg;
    int i;

    pthread_barrier_wait(a->barrier);
    for (i = 0; i < a->iterations; i++) {
        weft_ctx *w = weft_load(NULL);
        if (!w) {
            atomic_fetch_add(&a->failures, 1);
            continue;
        }
        sched_yield();
        if (weft_unload(w) != WEFT_OK)
            atomic_fetch_add(&a->failures, 1);
    }
    return NULL;
}

static void test_concurrent_reference_counting(void)
{
    enum { NTHREADS = 8, ITERS = 100 };
    pthread_t tids[NTHREADS];
    ref_arg args[NTHREADS];
    pthread_barrier_t barrier;
    weft_ctx *outer;
    int i;

    /* With an outer reference held, engine init happens once and cleanup
     * happens only when the outer reference is released. */
    mock_reset();
    outer = weft_load(NULL);
    CHECK(outer != NULL);
    if (!outer)
        return;

    pthread_barrier_init(&barrier, NULL, NTHREADS);
    for (i = 0; i < NTHREADS; i++) {
        args[i].id = i;
        args[i].iterations = ITERS;
        args[i].barrier = &barrier;
        atomic_init(&args[i].failures, 0);
        CHECK(pthread_create(&tids[i], NULL, ref_hold_outer_thread,
                             &args[i]) == 0);
    }
    for (i = 0; i < NTHREADS; i++) {
        pthread_join(tids[i], NULL);
        CHECK(atomic_load(&args[i].failures) == 0);
    }
    pthread_barrier_destroy(&barrier);
    CHECK(mock_get_init_calls() == 1);
    CHECK(mock_get_cleanup_calls() == 0);
    CHECK(mock_get_live_engines() == 1);
    CHECK(weft_unload(outer) == WEFT_OK);
    CHECK(mock_get_cleanup_calls() == 1);
    CHECK(mock_get_live_engines() == 0);

    /* Without an outer reference, concurrent load/unload must remain
     * balanced and never crash. */
    mock_reset();
    pthread_barrier_init(&barrier, NULL, NTHREADS);
    for (i = 0; i < NTHREADS; i++) {
        args[i].id = i;
        args[i].iterations = ITERS;
        args[i].barrier = &barrier;
        atomic_init(&args[i].failures, 0);
        CHECK(pthread_create(&tids[i], NULL, ref_cycle_thread, &args[i]) ==
              0);
    }
    for (i = 0; i < NTHREADS; i++) {
        pthread_join(tids[i], NULL);
        CHECK(atomic_load(&args[i].failures) == 0);
    }
    pthread_barrier_destroy(&barrier);
    CHECK(mock_get_init_calls() > 0);
    CHECK(mock_get_init_calls() == mock_get_cleanup_calls());
    CHECK(mock_get_live_engines() == 0);
    mock_reset();
}

/* ------------------------------------------------------------------------- */
/* Task 2.3 red contract (design D1/D2): singleton config and stress cases   */
/* ------------------------------------------------------------------------- */

static void d1_init_cfg(weft_config *cfg, const char *libs, const char *log)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->struct_size = sizeof(*cfg);
    cfg->abi_version = WEFT_ABI_VERSION;
    cfg->dynarec = 0;
    cfg->trace = 0;
    cfg->exit_policy = WEFT_EXIT_LINUX;
    cfg->host_dispatch_signal = 0;
    cfg->guest_stack_size = 128u * 1024u;
    cfg->library_paths = libs;
    cfg->log_path = log;
}

static int d1_error_mentions_conflict(const char *err)
{
    if (err == NULL || err[0] == '\0')
        return 0;
    return strstr(err, "conflict") != NULL ||
           strstr(err, "mismatch") != NULL ||
           strstr(err, "config") != NULL ||
           strstr(err, "differ") != NULL ||
           strstr(err, "identical") != NULL ||
           strstr(err, "inconsistent") != NULL ||
           strstr(err, "\xe4\xb8\x8d\xe4\xb8\x80\xe8\x87\xb4") != NULL;
}

static void test_d1_singleton_config_conflict(void)
{
    char tmpdir[512];
    char log_path[1024];
    char log_path2[1024];
    char lib_a[256] = "/opt/weft/libA:/opt/weft/libB";
    char lib_a_copy[256];
    char lib_other[256] = "/opt/weft/libA:/opt/weft/libC";
    char log_copy[1024];
    weft_config cfg_a;
    weft_config cfg_b;
    weft_config bad;
    weft_ctx *w1;
    weft_ctx *w2;
    weft_ctx *w3;
    const char *err;

    if (!make_test_tmpdir(tmpdir, sizeof(tmpdir), "weft_ctx_d1")) {
        CHECK(0);
        return;
    }
    snprintf(log_path, sizeof(log_path), "%s/active.log", tmpdir);
    snprintf(log_path2, sizeof(log_path2), "%s/other.log", tmpdir);
    snprintf(lib_a_copy, sizeof(lib_a_copy), "%s", lib_a);
    snprintf(log_copy, sizeof(log_copy), "%s", log_path);

    d1_init_cfg(&cfg_a, lib_a, log_path);
    mock_reset();
    w1 = weft_load(&cfg_a);
    CHECK(w1 != NULL);
    if (!w1) {
        unlink(log_path);
        rmdir(tmpdir);
        return;
    }
    CHECK(mock_get_init_calls() == 1);

    /* Same configuration in different string buffers must deep-compare equal
     * and return the same active singleton handle with refcount incremented. */
    cfg_b = cfg_a;
    cfg_b.library_paths = lib_a_copy;
    cfg_b.log_path = log_copy;
    w2 = weft_load(&cfg_b);
    CHECK(w2 != NULL);
    CHECK(w2 == w1);
    CHECK(mock_get_init_calls() == 1);
    CHECK(mock_get_cleanup_calls() == 0);

    /* Every configuration field mismatch must be rejected with conflict
     * diagnostics while leaving the active context untouched. */
    {
        struct {
            const char *name;
            weft_config cfg;
        } variants[8];

        memset(variants, 0, sizeof(variants));
        variants[0].name = "dynarec";
        variants[0].cfg = cfg_a;
        variants[0].cfg.dynarec = 1;
        variants[1].name = "trace";
        variants[1].cfg = cfg_a;
        variants[1].cfg.trace = 1;
        variants[2].name = "exit_policy";
        variants[2].cfg = cfg_a;
        variants[2].cfg.exit_policy = WEFT_EXIT_RETURN_ERROR;
        variants[3].name = "host_dispatch_signal";
        variants[3].cfg = cfg_a;
        variants[3].cfg.host_dispatch_signal = 1;
        variants[4].name = "guest_stack_size";
        variants[4].cfg = cfg_a;
        variants[4].cfg.guest_stack_size = 256u * 1024u;
        variants[5].name = "library_paths";
        variants[5].cfg = cfg_a;
        variants[5].cfg.library_paths = lib_other;
        variants[6].name = "log_path";
        variants[6].cfg = cfg_a;
        variants[6].cfg.log_path = log_path2;
        variants[7].name = "log_path_null";
        variants[7].cfg = cfg_a;
        variants[7].cfg.log_path = NULL;

        for (size_t i = 0; i < sizeof(variants) / sizeof(variants[0]); i++) {
            weft_ctx *bad_ctx;
            weft_dlapi_error_clear(NULL);
            bad_ctx = weft_load(&variants[i].cfg);
            if (bad_ctx != NULL) {
                fprintf(stderr,
                        "runtime_context D1 RED: conflicting config (%s) was "
                        "accepted\n", variants[i].name);
                weft_unload(bad_ctx);
            }
            CHECK(bad_ctx == NULL);
            err = weft_dlerror(NULL);
            if (!d1_error_mentions_conflict(err)) {
                fprintf(stderr,
                        "runtime_context D1 RED: config conflict (%s) error "
                        "missing/readable: %s\n",
                        variants[i].name, err ? err : "<null>");
                g_failures++;
            }
            CHECK(weft_ctx_is_live(w1) == 1);
            CHECK(mock_get_init_calls() == 1);
            CHECK(mock_get_cleanup_calls() == 0);
        }
    }

    /* Release both references; final unload destroys the engine once and
     * allows reload with a different configuration. */
    CHECK(weft_unload(w1) == WEFT_OK);
    if (w2 && w2 != w1)
        CHECK(weft_unload(w2) == WEFT_OK);
    else
        CHECK(weft_unload(w2) == WEFT_OK);
    CHECK(mock_get_cleanup_calls() == 1);
    CHECK(mock_get_live_engines() == 0);

    {
        weft_config newcfg;
        d1_init_cfg(&newcfg, NULL, NULL);
        newcfg.dynarec = 1;
        mock_reset();
        w3 = weft_load(&newcfg);
        CHECK(w3 != NULL);
        if (w3) {
            CHECK(mock_get_init_calls() == 1);
            pthread_mutex_lock(&g_mock_mu);
            CHECK(g_last_cfg_valid == 1);
            CHECK(g_last_cfg.dynarec == 1);
            pthread_mutex_unlock(&g_mock_mu);
            CHECK(weft_unload(w3) == WEFT_OK);
            CHECK(mock_get_cleanup_calls() == 1);
            CHECK(mock_get_live_engines() == 0);
        }
    }

    unlink(log_path);
    unlink(log_path2);
    rmdir(tmpdir);
    mock_reset();
}

static void test_d1_reload_clears_stale_error(void)
{
    weft_ctx *w;
    weft_ctx *w2;
    weft_ctx *w3;

    mock_reset();
    w = weft_load(NULL);
    CHECK(w != NULL);
    if (!w)
        return;
    CHECK(weft_unload(w) == WEFT_OK);

    /* Stale operation after final unload leaves an unconsumed TLS error keyed
     * by the persistent handle address. */
    CHECK(weft_unload(w) != WEFT_OK);
    CHECK(weft_error_peek(w) != NULL);

    /* Successful reload of the same singleton handle address must clear that
     * stale error slot so it does not leak into the new instance. */
    w2 = weft_load(NULL);
    CHECK(w2 != NULL);
    if (w2) {
        CHECK(weft_ctx_is_live(w2) == 1);
        CHECK(weft_error_peek(w2) == NULL);
        CHECK(weft_dlerror(w2) == NULL);

        /* A successful attach load also clears a pending error on the
         * currently active singleton context (same key). */
        CHECK(weft_error_set(w2, "pending-active-error") == WEFT_OK);
        CHECK(weft_error_peek(w2) != NULL);
        w3 = weft_load(NULL);
        CHECK(w3 != NULL);
        if (w3) {
            CHECK(w3 == w2);
            CHECK(weft_dlerror(w2) == NULL);
            CHECK(weft_unload(w3) == WEFT_OK);
        }
        CHECK(weft_unload(w2) == WEFT_OK);
    }
    mock_reset();
}

static int d1_long_cycle_child(void)
{
    enum { CYCLES = 4200 };
    const size_t max_growth = 512u * 1024u;
    struct mallinfo2 m0, m1;
    int i;
    int bad_live = 0;
    int bad_unload = 0;
    int first_bad_live = -1;
    weft_ctx *handles[CYCLES];
    size_t delta;
    int rc = 0;

    alarm(40);

    /* 1. Sequential load/unload cycles: retired ctx payload must not grow
     * without bound. */
    m0 = mallinfo2();
    for (i = 0; i < CYCLES; i++) {
        weft_ctx *w = weft_load(NULL);
        if (!w) {
            fprintf(stderr,
                    "runtime_context D1 RED: weft_load failed at sequential "
                    "cycle %d\n", i);
            rc = 20;
            break;
        }
        if (!weft_ctx_is_live(w)) {
            if (first_bad_live < 0)
                first_bad_live = i;
            bad_live++;
        }
        if (weft_unload(w) != WEFT_OK)
            bad_unload++;
    }
    m1 = mallinfo2();
    delta = m1.uordblks >= m0.uordblks ? m1.uordblks - m0.uordblks : 0;
    if (first_bad_live >= 0) {
        fprintf(stderr,
                "runtime_context D1 RED: live-slot table exhausted / false "
                "success at sequential cycle %d (%d bad live checks)\n",
                first_bad_live, bad_live);
        rc = 21;
    }
    if (bad_unload) {
        fprintf(stderr,
                "runtime_context D1 RED: %d sequential unload failures\n",
                bad_unload);
        rc = 22;
    }
    if (delta > max_growth) {
        fprintf(stderr,
                "runtime_context D1 RED: %d sequential cycles grew heap by "
                "%zu bytes (g_retired_ctxs/per-cycle state leak)\n",
                CYCLES, delta);
        rc = 23;
    }

    /* 2. 4200 simultaneous singleton references exceed the old 4096 live-slot
     * table: every returned handle must be live and all unloads must succeed. */
    memset(handles, 0, sizeof(handles));
    bad_live = 0;
    bad_unload = 0;
    first_bad_live = -1;
    m0 = mallinfo2();
    for (i = 0; i < CYCLES; i++) {
        handles[i] = weft_load(NULL);
        if (!handles[i]) {
            fprintf(stderr,
                    "runtime_context D1 RED: weft_load returned NULL at "
                    "simultaneous load %d\n", i);
            rc = 24;
            break;
        }
        if (!weft_ctx_is_live(handles[i])) {
            if (first_bad_live < 0)
                first_bad_live = i;
            bad_live++;
        }
    }
    m1 = mallinfo2();
    delta = m1.uordblks >= m0.uordblks ? m1.uordblks - m0.uordblks : 0;
    if (first_bad_live >= 0) {
        fprintf(stderr,
                "runtime_context D1 RED: live-slot table exhausted at "
                "simultaneous load %d (%d handles not live / false success)\n",
                first_bad_live, bad_live);
        rc = 25;
    }
    if (delta > max_growth) {
        fprintf(stderr,
                "runtime_context D1 RED: 4200 singleton loads grew heap by "
                "%zu bytes instead of sharing one handle\n", delta);
        rc = 26;
    }
    for (i = 0; i < CYCLES; i++) {
        if (handles[i] && weft_unload(handles[i]) != WEFT_OK)
            bad_unload++;
    }
    if (bad_unload) {
        fprintf(stderr,
                "runtime_context D1 RED: %d simultaneous unload failures\n",
                bad_unload);
        rc = 27;
    }
    _exit(rc);
}

static void test_d1_singleton_long_cycles(void)
{
    pid_t pid;
    int status = 0;
    int rc;

    fflush(NULL);
    pid = fork();
    if (pid < 0) {
        CHECK(0);
        return;
    }
    if (pid == 0)
        d1_long_cycle_child();
    if (waitpid(pid, &status, 0) != pid) {
        CHECK(0);
        return;
    }
    rc = WIFEXITED(status) ? WEXITSTATUS(status)
                           : (WIFSIGNALED(status) ? 128 + WTERMSIG(status) : -1);
    if (!(WIFEXITED(status) && WEXITSTATUS(status) == 0)) {
        fprintf(stderr,
                "runtime_context D1 RED: singleton/live-slot stress child "
                "failed (status exit=%d signal=%d)\n",
                WIFEXITED(status) ? WEXITSTATUS(status) : -1,
                WIFSIGNALED(status) ? WTERMSIG(status) : 0);
    }
    (void)rc;
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

/* ------------------------------------------------------------------------- */
/* Task 2.5 red contract (design D3): active pins / BUSY / lock order / fini  */
/* ------------------------------------------------------------------------- */

static void d3_run_forked(const char *label, int (*fn)(void *), void *arg)
{
    pid_t pid;
    int status = 0;

    fflush(NULL);
    pid = fork();
    if (pid < 0) {
        fprintf(stderr, "runtime_context D3 RED: fork failed for %s\n", label);
        CHECK(0);
        return;
    }
    if (pid == 0) {
        alarm(2);
        _exit(fn(arg));
    }
    if (waitpid(pid, &status, 0) != pid) {
        fprintf(stderr, "runtime_context D3 RED: waitpid failed for %s\n",
                label);
        CHECK(0);
        return;
    }
    if (!(WIFEXITED(status) && WEXITSTATUS(status) == 0)) {
        fprintf(stderr,
                "runtime_context D3 RED: %s failed/hung "
                "(exit=%d signal=%d)\n",
                label,
                WIFEXITED(status) ? WEXITSTATUS(status) : -1,
                WIFSIGNALED(status) ? WTERMSIG(status) : 0);
        g_checks++;
        g_failures++;
        return;
    }
    CHECK(1);
}

struct d3_op_thread {
    int op;
    weft_ctx *w;
    void *handle;
    void *stub;
    void *result_ptr;
    int rc;
    int int_result;
};

static void *d3_op_thread_main(void *arg)
{
    struct d3_op_thread *t = (struct d3_op_thread *)arg;

    switch (t->op) {
    case MOCK_BLOCK_DLOPEN:
        t->result_ptr = weft_dlopen(t->w, "mocklib.so", RTLD_NOW);
        break;
    case MOCK_BLOCK_DLSYM:
        t->result_ptr = weft_dlsym(t->w, t->handle, "mock_symbol");
        break;
    case MOCK_BLOCK_DLCLOSE:
        t->rc = weft_dlclose(t->w, t->handle);
        break;
    case MOCK_BLOCK_CALL: {
        int (*fn)(int, int) = (int (*)(int, int))t->stub;
        t->int_result = fn(3, 4);
        break;
    }
    case MOCK_BLOCK_SIGNAL: {
        siginfo_t si;
        ucontext_t uc;
        memset(&si, 0, sizeof(si));
        memset(&uc, 0, sizeof(uc));
        si.si_signo = SIGSEGV;
        t->rc = weft_handle_signal(t->w, SIGSEGV, &si, &uc);
        break;
    }
    default:
        break;
    }
    return NULL;
}

struct d3_op_case {
    int op;
    const char *label;
};

static int d3_active_pin_child(void *arg)
{
    struct d3_op_case *c = (struct d3_op_case *)arg;
    struct d3_op_thread th;
    pthread_t tid;
    weft_ctx *w;
    int unload_rc;
    int cleanup_after_unload;
    int bad = 0;
    int expected_op_ok = 1;

    memset(&th, 0, sizeof(th));
    mock_reset();
    w = weft_load(NULL);
    if (w == NULL)
        return 2;
    th.w = w;
    th.op = c->op;

    if (c->op == MOCK_BLOCK_DLSYM || c->op == MOCK_BLOCK_DLCLOSE ||
        c->op == MOCK_BLOCK_CALL) {
        th.handle = weft_dlopen(w, "mocklib.so", RTLD_NOW);
        if (th.handle == NULL)
            return 3;
        if (c->op == MOCK_BLOCK_CALL) {
            th.stub = weft_dlsym_with_signature(w, th.handle, "mock_fn",
                                                "iFii");
            if (th.stub == NULL)
                return 4;
        }
    }

    mock_block_set(c->op);
    if (pthread_create(&tid, NULL, d3_op_thread_main, &th) != 0)
        return 5;
    mock_block_wait_entered();

    /* Last-reference unload while the engine API operation is in flight must
     * report BUSY and leave engine state intact. */
    unload_rc = weft_unload(w);
    cleanup_after_unload = mock_get_cleanup_calls();
    if (unload_rc != WEFT_ERR_BUSY) {
        fprintf(stderr,
                "runtime_context D3 RED: in-flight %s unload returned %d "
                "(expected WEFT_ERR_BUSY), cleanup_calls=%d\n",
                c->label, unload_rc, cleanup_after_unload);
        bad = 1;
    }
    if (cleanup_after_unload != 0) {
        fprintf(stderr,
                "runtime_context D3 RED: in-flight %s unload destroyed "
                "engine (cleanup_calls=%d)\n",
                c->label, cleanup_after_unload);
        bad = 1;
    }

    mock_block_release();
    pthread_join(tid, NULL);

    /* The in-flight operation must have completed successfully. */
    switch (c->op) {
    case MOCK_BLOCK_DLOPEN:
    case MOCK_BLOCK_DLSYM:
        expected_op_ok = th.result_ptr != NULL;
        break;
    case MOCK_BLOCK_DLCLOSE:
        expected_op_ok = (th.rc == WEFT_OK);
        break;
    case MOCK_BLOCK_CALL:
        expected_op_ok = (th.int_result == 42);
        break;
    case MOCK_BLOCK_SIGNAL:
        expected_op_ok = (th.rc == WEFT_SIGNAL_HANDLED);
        break;
    default:
        expected_op_ok = 0;
        break;
    }
    if (!expected_op_ok) {
        fprintf(stderr,
                "runtime_context D3 RED: in-flight %s operation failed after "
                "concurrent unload (ptr=%p rc=%d int=%d)\n",
                c->label, th.result_ptr, th.rc, th.int_result);
        bad = 1;
    }

    /* After the operation returns, the final unload should succeed. */
    unload_rc = weft_unload(w);
    if (unload_rc != WEFT_OK) {
        fprintf(stderr,
                "runtime_context D3 RED: post-operation unload for %s "
                "returned %d (expected WEFT_OK)\n",
                c->label, unload_rc);
        bad = 1;
    }
    if (mock_get_cleanup_calls() != 1) {
        fprintf(stderr,
                "runtime_context D3 RED: post-operation %s cleanup_calls=%d "
                "(expected 1)\n",
                c->label, mock_get_cleanup_calls());
        bad = 1;
    }
    return bad ? 20 : 0;
}

static void test_d3_active_operation_pins(void)
{
    static const struct d3_op_case cases[] = {
        { MOCK_BLOCK_DLOPEN, "loader dlopen" },
        { MOCK_BLOCK_DLSYM, "loader dlsym" },
        { MOCK_BLOCK_DLCLOSE, "loader dlclose" },
        { MOCK_BLOCK_CALL, "guest call" },
        { MOCK_BLOCK_SIGNAL, "signal forward" }
    };
    size_t i;

    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
        d3_run_forked(cases[i].label, d3_active_pin_child,
                      (void *)&cases[i]);
}

/* Captured callback dispatcher call helper. */
struct d3_cb_capture {
    weft_engine_callback_dispatch_fn fn;
    void *user;
    const void *entry;
    char sig[64];
    uint32_t token;
};

static int d3_cb_register_and_capture(weft_ctx *w, int (*host)(int),
                                      const char *name,
                                      struct d3_cb_capture *cap)
{
    const void *entry = (const void *)(uintptr_t)host;

    mock_block_set(MOCK_BLOCK_NONE);
    if (weft_register_hostfunc(w, entry, name, "iFi") != WEFT_OK)
        return -1;
    memset(cap, 0, sizeof(*cap));
    pthread_mutex_lock(&g_mock_mu);
    cap->fn = g_mock_dispatch_fn;
    cap->user = g_mock_dispatch_user;
    cap->entry = g_mock_bridge_entry;
    snprintf(cap->sig, sizeof(cap->sig), "%s", g_mock_bridge_sig);
    cap->token = g_mock_bridge_token;
    pthread_mutex_unlock(&g_mock_mu);
    if (cap->fn == NULL || cap->entry == NULL || cap->token == 0)
        return -2;
    return 0;
}

static int d3_cb_call(const struct d3_cb_capture *cap, int arg)
{
    weft_guest_regs in_regs;
    weft_guest_regs out_regs;
    unsigned char x87_ret[16];
    uint32_t flags = 0;
    char errbuf[256];
    int rc;

    memset(&in_regs, 0, sizeof(in_regs));
    memset(&out_regs, 0, sizeof(out_regs));
    memset(x87_ret, 0, sizeof(x87_ret));
    errbuf[0] = '\0';
    in_regs.rdi = (uint64_t)(int64_t)arg;
    rc = cap->fn(cap->user, cap->entry, cap->sig, cap->token, &in_regs,
                 &out_regs, x87_ret, &flags, errbuf, sizeof(errbuf));
    if (rc != WEFT_OK)
        fprintf(stderr,
                "runtime_context D3 note: callback dispatch rc=%d err=%s\n",
                rc, errbuf[0] ? errbuf : "(no error)");
    return rc;
}

static weft_ctx *g_d3_cb_ctx = NULL;
static int g_d3_cb_reenter_rc = -999;
static int g_d3_cb_reenter_done = 0;

static int d3_host_callback_block(int x)
{
    (void)x;
    mock_block_maybe(MOCK_BLOCK_CALLBACK);
    return 0;
}

static int d3_host_callback_reenter_unload(int x)
{
    (void)x;
    if (!g_d3_cb_reenter_done) {
        g_d3_cb_reenter_done = 1;
        g_d3_cb_reenter_rc = weft_unload(g_d3_cb_ctx);
    }
    return 0;
}

static int d3_cb_reenter_child(void *unused)
{
    weft_ctx *w;
    struct d3_cb_capture cap;
    int rc;
    int bad = 0;

    (void)unused;
    mock_reset();
    w = weft_load(NULL);
    if (w == NULL)
        return 2;
    g_d3_cb_ctx = w;
    g_d3_cb_reenter_done = 0;
    g_d3_cb_reenter_rc = -999;
    if (d3_cb_register_and_capture(w, d3_host_callback_reenter_unload,
                                   "d3_reenter_cb", &cap) != 0)
        return 3;
    rc = d3_cb_call(&cap, 7);
    if (rc != WEFT_OK) {
        fprintf(stderr,
                "runtime_context D3 RED: callback dispatch returned %d\n", rc);
        bad = 1;
    }
    if (!g_d3_cb_reenter_done || g_d3_cb_reenter_rc != WEFT_ERR_BUSY) {
        fprintf(stderr,
                "runtime_context D3 RED: callback reentrant weft_unload "
                "returned %d (done=%d; expected WEFT_ERR_BUSY)\n",
                g_d3_cb_reenter_rc, g_d3_cb_reenter_done);
        bad = 1;
    }
    if (weft_unload(w) != WEFT_OK) {
        fprintf(stderr,
                "runtime_context D3 RED: post-callback unload failed\n");
        bad = 1;
    }
    return bad ? 20 : 0;
}

struct d3_cb_thread_arg {
    const struct d3_cb_capture *cap;
    int rc;
};

static void *d3_cb_dispatch_thread(void *arg)
{
    struct d3_cb_thread_arg *a = (struct d3_cb_thread_arg *)arg;
    a->rc = d3_cb_call(a->cap, 9);
    return NULL;
}

static int d3_cb_active_pin_child(void *unused)
{
    weft_ctx *w;
    struct d3_cb_capture cap;
    struct d3_cb_thread_arg ta;
    pthread_t tid;
    int unload_rc;
    int cleanup_after;
    int bad = 0;

    (void)unused;
    mock_reset();
    w = weft_load(NULL);
    if (w == NULL)
        return 2;
    if (d3_cb_register_and_capture(w, d3_host_callback_block,
                                   "d3_active_cb", &cap) != 0)
        return 3;
    mock_block_set(MOCK_BLOCK_CALLBACK);
    ta.cap = &cap;
    ta.rc = -999;
    if (pthread_create(&tid, NULL, d3_cb_dispatch_thread, &ta) != 0)
        return 4;
    mock_block_wait_entered();
    unload_rc = weft_unload(w);
    cleanup_after = mock_get_cleanup_calls();
    if (unload_rc != WEFT_ERR_BUSY) {
        fprintf(stderr,
                "runtime_context D3 RED: in-flight callback unload returned "
                "%d (expected WEFT_ERR_BUSY)\n", unload_rc);
        bad = 1;
    }
    if (cleanup_after != 0) {
        fprintf(stderr,
                "runtime_context D3 RED: in-flight callback unload destroyed "
                "engine (cleanup_calls=%d)\n", cleanup_after);
        bad = 1;
    }
    mock_block_release();
    pthread_join(tid, NULL);
    if (ta.rc != WEFT_OK) {
        fprintf(stderr,
                "runtime_context D3 RED: in-flight callback dispatch failed "
                "after unload (rc=%d)\n", ta.rc);
        bad = 1;
    }
    if (weft_unload(w) != WEFT_OK || mock_get_cleanup_calls() != 1) {
        fprintf(stderr,
                "runtime_context D3 RED: post-callback unload/cleanup wrong "
                "(cleanup_calls=%d)\n", mock_get_cleanup_calls());
        bad = 1;
    }
    return bad ? 20 : 0;
}

static int d3_fini_reenter_child(void *unused)
{
    weft_ctx *w;
    int rc;

    (void)unused;
    mock_reset();
    g_mock_cleanup_action = 1;
    w = weft_load(NULL);
    if (w == NULL)
        return 2;
    rc = weft_unload(w);
    if (rc != WEFT_OK) {
        fprintf(stderr,
                "runtime_context D3 RED: unload with reentrant cleanup "
                "returned %d\n", rc);
        return 3;
    }
    if (!g_mock_cleanup_reentered) {
        fprintf(stderr,
                "runtime_context D3 RED: cleanup reentry hook did not run\n");
        return 4;
    }
    return 0;
}

static int d3_hook_reenter_child(void *unused)
{
    weft_ctx *w;
    int rc;

    (void)unused;
    mock_reset();
    g_mock_hook_reenter = 1;
    g_mock_hook_reenter_done = 0;
    g_mock_hook_reenter_rc = -999;
    w = weft_load(NULL);
    if (w == NULL)
        return 2;
    g_mock_hook_ctx = w;
    rc = weft_register_hostfunc(w, &d3_host_callback_block,
                                "hook_reentry_fn", "iFi");
    if (rc != WEFT_OK) {
        fprintf(stderr,
                "runtime_context D3 RED: register_hostfunc with reentrant "
                "engine hook returned %d\n", rc);
        return 3;
    }
    if (!g_mock_hook_reenter_done ||
        g_mock_hook_reenter_rc != WEFT_OK) {
        fprintf(stderr,
                "runtime_context D3 RED: engine hook called while holding "
                "callback lock (nested register_hostdata rc=%d done=%d)\n",
                g_mock_hook_reenter_rc, g_mock_hook_reenter_done);
        return 20;
    }
    if (weft_unload(w) != WEFT_OK) {
        fprintf(stderr,
                "runtime_context D3 RED: post-hook unload failed\n");
        return 4;
    }
    return 0;
}

struct d3_unload_arg {
    weft_ctx *w;
    int rc;
};

static void *d3_unload_thread_main(void *arg)
{
    struct d3_unload_arg *a = (struct d3_unload_arg *)arg;
    a->rc = weft_unload(a->w);
    return NULL;
}

struct d3_load_arg {
    weft_ctx *w;
};

static void *d3_load_thread_main(void *arg)
{
    struct d3_load_arg *a = (struct d3_load_arg *)arg;
    a->w = weft_load(NULL);
    return NULL;
}

static int d3_cleanup_wait_load_child(void *unused)
{
    weft_ctx *w;
    weft_ctx *new_w;
    struct d3_unload_arg ua;
    struct d3_load_arg la;
    pthread_t unload_tid;
    pthread_t load_tid;
    int done;
    int nested_nonnull;
    int bad = 0;

    (void)unused;
    mock_reset();
    g_mock_cleanup_action = 2;
    w = weft_load(NULL);
    if (w == NULL)
        return 2;

    ua.w = w;
    ua.rc = -999;
    if (pthread_create(&unload_tid, NULL, d3_unload_thread_main, &ua) != 0)
        return 3;

    pthread_mutex_lock(&g_cleanup_reentry_mu);
    while (!g_cleanup_reentry_entered)
        pthread_cond_wait(&g_cleanup_reentry_cv, &g_cleanup_reentry_mu);
    pthread_mutex_unlock(&g_cleanup_reentry_mu);

    la.w = NULL;
    if (pthread_create(&load_tid, NULL, d3_load_thread_main, &la) != 0)
        return 4;

    /* Give the concurrent weft_load time to observe closing and wait before
     * the unload thread re-enters weft_load from engine cleanup. */
    usleep(100000);
    pthread_mutex_lock(&g_cleanup_reentry_mu);
    g_cleanup_reentry_allow = 1;
    pthread_cond_broadcast(&g_cleanup_reentry_cv);
    pthread_mutex_unlock(&g_cleanup_reentry_mu);

    pthread_join(unload_tid, NULL);
    pthread_join(load_tid, NULL);
    new_w = la.w;

    pthread_mutex_lock(&g_cleanup_reentry_mu);
    done = g_cleanup_reentry_done;
    nested_nonnull = g_cleanup_reentry_nested_nonnull;
    pthread_mutex_unlock(&g_cleanup_reentry_mu);

    if (ua.rc != WEFT_OK) {
        fprintf(stderr,
                "runtime_context D3 RED: cleanup-unload returned %d\n",
                ua.rc);
        bad = 1;
    }
    if (!done || nested_nonnull != 0) {
        fprintf(stderr,
                "runtime_context D3 RED: cleanup reentry load done=%d "
                "nonnull=%d\n",
                done, nested_nonnull);
        bad = 1;
    }
    if (new_w == NULL) {
        fprintf(stderr,
                "runtime_context D3 RED: concurrent load waiter returned "
                "NULL\n");
        bad = 1;
    } else if (weft_unload(new_w) != WEFT_OK ||
               mock_get_cleanup_calls() != 2 ||
               mock_get_live_engines() != 0) {
        fprintf(stderr,
                "runtime_context D3 RED: post-wait unload/cleanup wrong "
                "(cleanup=%d live=%d)\n",
                mock_get_cleanup_calls(), mock_get_live_engines());
        bad = 1;
    }
    return bad ? 20 : 0;
}

static int d3_busy_closing_reject_child(void *unused)
{
    struct d3_op_thread th;
    pthread_t tid;
    weft_ctx *w;
    int unload_rc;
    int reg_rc;
    void *new_handle;
    const char *err;
    int bad = 0;

    (void)unused;
    mock_reset();
    w = weft_load(NULL);
    if (w == NULL)
        return 2;

    memset(&th, 0, sizeof(th));
    th.w = w;
    th.op = MOCK_BLOCK_DLOPEN;
    mock_block_set(MOCK_BLOCK_DLOPEN);
    if (pthread_create(&tid, NULL, d3_op_thread_main, &th) != 0)
        return 3;
    mock_block_wait_entered();

    unload_rc = weft_unload(w);
    if (unload_rc != WEFT_ERR_BUSY) {
        fprintf(stderr,
                "runtime_context D3 RED: busy unload returned %d\n",
                unload_rc);
        bad = 1;
    }

    /* A BUSY close sets CLOSING; new API calls must be rejected with BUSY
     * until active operations drain and a retry unload completes. */
    reg_rc = weft_register_hostdata(w, &g_mock_hook_data, "after_busy");
    if (reg_rc != WEFT_ERR_BUSY) {
        fprintf(stderr,
                "runtime_context D3 RED: register_hostdata during busy "
                "closing returned %d (expected WEFT_ERR_BUSY)\n",
                reg_rc);
        bad = 1;
    }
    new_handle = weft_dlopen(w, "mocklib.so", RTLD_NOW);
    err = weft_error_peek(w);
    if (new_handle != NULL || err == NULL ||
        (strstr(err, "closing") == NULL && strstr(err, "busy") == NULL)) {
        fprintf(stderr,
                "runtime_context D3 RED: dlopen during busy closing "
                "handle=%p err=%s\n",
                new_handle, err ? err : "(null)");
        bad = 1;
    }

    mock_block_release();
    pthread_join(tid, NULL);
    (void)weft_dlerror(w);
    if (th.result_ptr == NULL) {
        fprintf(stderr,
                "runtime_context D3 RED: in-flight dlopen failed after busy "
                "unload\n");
        bad = 1;
    }
    if (weft_unload(w) != WEFT_OK || mock_get_cleanup_calls() != 1) {
        fprintf(stderr,
                "runtime_context D3 RED: retry unload after active drain "
                "cleanup=%d\n",
                mock_get_cleanup_calls());
        bad = 1;
    }
    return bad ? 20 : 0;
}

static int d3_loader_claim_child(void *unused)
{
    struct d3_op_thread th;
    pthread_t tid;
    weft_ctx *w;
    void *handle;
    int rc;
    int bad = 0;

    (void)unused;
    mock_reset();
    w = weft_load(NULL);
    if (w == NULL)
        return 2;
    handle = weft_dlopen(w, "mocklib.so", RTLD_NOW);
    if (handle == NULL)
        return 3;

    /* In-flight dlsym owns a claim: dlclose must fail busy and must not
     * invoke the engine dlclose concurrently. */
    memset(&th, 0, sizeof(th));
    th.w = w;
    th.handle = handle;
    th.op = MOCK_BLOCK_DLSYM;
    mock_block_set(MOCK_BLOCK_DLSYM);
    if (pthread_create(&tid, NULL, d3_op_thread_main, &th) != 0)
        return 4;
    mock_block_wait_entered();
    rc = weft_dlclose(w, handle);
    if (rc != WEFT_ERR_BUSY || mock_get_dlclose_calls() != 0) {
        fprintf(stderr,
                "runtime_context D3 RED: dlclose during in-flight dlsym "
                "returned %d dlclose_calls=%d\n",
                rc, mock_get_dlclose_calls());
        bad = 1;
    }
    mock_block_release();
    pthread_join(tid, NULL);
    if (th.result_ptr == NULL) {
        fprintf(stderr,
                "runtime_context D3 RED: in-flight dlsym failed\n");
        bad = 1;
    }

    /* In-flight dlclose owns the closing claim: concurrent dlclose/dlsym must
     * fail safely and the engine dlclose must be issued exactly once. */
    memset(&th, 0, sizeof(th));
    th.w = w;
    th.handle = handle;
    th.op = MOCK_BLOCK_DLCLOSE;
    th.rc = -999;
    mock_block_set(MOCK_BLOCK_DLCLOSE);
    if (pthread_create(&tid, NULL, d3_op_thread_main, &th) != 0)
        return 5;
    mock_block_wait_entered();
    rc = weft_dlclose(w, handle);
    if (rc != WEFT_ERR_NOT_FOUND) {
        fprintf(stderr,
                "runtime_context D3 RED: duplicate concurrent dlclose "
                "returned %d\n",
                rc);
        bad = 1;
    }
    if (weft_dlsym(w, handle, "mock_symbol") != NULL) {
        fprintf(stderr,
                "runtime_context D3 RED: dlsym during closing handle "
                "succeeded\n");
        bad = 1;
    }
    if (mock_get_dlclose_calls() != 1) {
        fprintf(stderr,
                "runtime_context D3 RED: concurrent duplicate engine dlclose "
                "calls=%d\n",
                mock_get_dlclose_calls());
        bad = 1;
    }
    mock_block_release();
    pthread_join(tid, NULL);
    if (th.rc != WEFT_OK) {
        fprintf(stderr,
                "runtime_context D3 RED: in-flight dlclose returned %d\n",
                th.rc);
        bad = 1;
    }
    if (weft_dlsym(w, handle, "mock_symbol") != NULL ||
        weft_dlclose(w, handle) == WEFT_OK) {
        fprintf(stderr,
                "runtime_context D3 RED: closed handle remained usable\n");
        bad = 1;
    }
    if (weft_unload(w) != WEFT_OK || mock_get_cleanup_calls() != 1) {
        fprintf(stderr,
                "runtime_context D3 RED: loader claim test unload cleanup=%d\n",
                mock_get_cleanup_calls());
        bad = 1;
    }
    return bad ? 20 : 0;
}

static void test_d3_state_machine_and_loader_claims(void)
{
    d3_run_forked("cleanup reentry + concurrent load",
                  d3_cleanup_wait_load_child, NULL);
    d3_run_forked("busy closing rejects new API",
                  d3_busy_closing_reject_child, NULL);
    d3_run_forked("loader handle concurrent claims",
                  d3_loader_claim_child, NULL);
}

static void test_d3_busy_unload_and_lock_order(void)
{
    d3_run_forked("callback reentrant unload", d3_cb_reenter_child, NULL);
    d3_run_forked("callback active pin", d3_cb_active_pin_child, NULL);
    d3_run_forked("fini/cleanup weft_load reentry", d3_fini_reenter_child,
                  NULL);
    d3_run_forked("engine hook called under callback lock",
                  d3_hook_reenter_child, NULL);
}

/* ------------------------------------------------------------------------- */
/* Task 2.1 red contract (design D2): ABI version / struct_size handshake     */
/* ------------------------------------------------------------------------- */

static const char *d2_repo_root(void)
{
    static char root[1024];
    static int ready = 0;

    if (!ready) {
        const char *file = __FILE__;
        const char *marker = strstr(file, "/tests/unit/runtime/");
        if (file[0] == '/' && marker != NULL) {
            size_t len = (size_t)(marker - file);
            if (len >= sizeof(root))
                len = sizeof(root) - 1;
            memcpy(root, file, len);
            root[len] = '\0';
        } else {
            snprintf(root, sizeof(root), ".");
        }
        ready = 1;
    }
    return root;
}

static int d2_find_build_file(const char *name, char *out, size_t outcap)
{
    const char *env = getenv("WEFT_BUILD_DIR");
    const char *root = d2_repo_root();
    char candidates[5][1024];
    int i;

    if (env && env[0])
        snprintf(candidates[0], sizeof(candidates[0]), "%s/%s", env, name);
    else
        candidates[0][0] = '\0';
    snprintf(candidates[1], sizeof(candidates[1]), "./%s", name);
    snprintf(candidates[2], sizeof(candidates[2]), "build/%s", name);
    snprintf(candidates[3], sizeof(candidates[3]), "%s/build/%s", root, name);
    snprintf(candidates[4], sizeof(candidates[4]), "%s/build-clean/%s", root,
             name);
    for (i = 0; i < 5; i++) {
        if (candidates[i][0] && access(candidates[i], R_OK) == 0) {
            snprintf(out, outcap, "%s", candidates[i]);
            return 1;
        }
    }
    return 0;
}

static void test_d2_abi_version_handshake_contract(void)
{
    char tmpdir[512];
    char probe_src[1200];
    char engine_probe_src[1200];
    char probe_bin[1024];
    char engine_probe_bin[1024];
    char core_lib[1024];
    char engine_lib[1024];
    char cmd[4096];
    const char *root = d2_repo_root();
    const char *engine_env = getenv("WEFT_ENGINE_PATH");
    int rc;

    if (!make_test_tmpdir(tmpdir, sizeof(tmpdir), "weft_ctx_abi_d2")) {
        fprintf(stderr,
                "runtime_context FAIL(D2): cannot create temp dir under "
                "TMPDIR=%s\n",
                getenv("TMPDIR") ? getenv("TMPDIR") : "(unset)");
        g_failures++;
        return;
    }
    snprintf(probe_bin, sizeof(probe_bin), "%s/config_abi_probe", tmpdir);
    snprintf(engine_probe_bin, sizeof(engine_probe_bin),
             "%s/engine_config_probe", tmpdir);

    if (!d2_find_build_file("libweft_core.a", core_lib, sizeof(core_lib))) {
        fprintf(stderr,
                "runtime_context FAIL(D2): libweft_core.a not found for ABI "
                "handshake probe\n");
        g_failures++;
        return;
    }
    snprintf(probe_src, sizeof(probe_src),
             "%s/tests/fixtures/mock_engine/config_abi_probe.c", root);
    snprintf(engine_probe_src, sizeof(engine_probe_src),
             "%s/tests/fixtures/mock_engine/engine_config_probe.c", root);

    /* Red evidence for D2: before task 2.2 adds struct_size/abi_version to
     * weft_config/weft_engine_config, compiling this probe fails. */
    snprintf(cmd, sizeof(cmd),
             "cc -std=gnu11 -O0 -g -I'%s/include' -I'%s/src' "
             "'%s' '%s' -lffi -lpthread -ldl -lm -o '%s'",
             root, root, probe_src, core_lib, probe_bin);
    rc = system(cmd);
    if (rc != 0) {
        fprintf(stderr,
                "runtime_context D2 RED: config ABI probe failed to compile "
                "(weft_config/weft_engine_config lack struct_size/abi_version "
                "handshake fields)\n");
    }
    CHECK(rc == 0);
    {
        char capture_path[1200];
        char valid_size[64] = "";
        char valid_abi[64] = "";
        int have_capture = 0;
        snprintf(capture_path, sizeof(capture_path), "%s/engine_cfg_default.txt",
                 tmpdir);
        if (rc == 0) {
            snprintf(cmd, sizeof(cmd), "'%s' '%s'", probe_bin, capture_path);
            rc = system(cmd);
            if (rc != 0)
                fprintf(stderr,
                        "runtime_context D2 RED: libweft ABI "
                        "version/struct_size validation contract failed "
                        "(probe rc=%d)\n", rc);
            CHECK(rc == 0);
            if (rc == 0) {
                FILE *fp = fopen(capture_path, "r");
                if (fp != NULL) {
                    if (fscanf(fp, "%63s %63s", valid_size, valid_abi) == 2)
                        have_capture = 1;
                    fclose(fp);
                }
                if (!have_capture) {
                    fprintf(stderr,
                            "runtime_context FAIL(D2): config probe did not "
                            "export default engine config\n");
                    g_failures++;
                }
            }
        }

        if (engine_env && engine_env[0] &&
            access(engine_env, R_OK) == 0) {
            snprintf(engine_lib, sizeof(engine_lib), "%s", engine_env);
        } else if (!d2_find_build_file("libweft-engine.so", engine_lib,
                                       sizeof(engine_lib))) {
            fprintf(stderr,
                    "runtime_context FAIL(D2): libweft-engine.so not found for "
                    "engine-side ABI handshake probe\n");
            g_failures++;
            return;
        }

        snprintf(cmd, sizeof(cmd),
                 "cc -std=gnu11 -O0 -g -I'%s/include' -I'%s/src' "
                 "'%s' -ldl -o '%s'",
                 root, root, engine_probe_src, engine_probe_bin);
        rc = system(cmd);
        if (rc != 0) {
            fprintf(stderr,
                    "runtime_context D2 RED: engine ABI probe failed to "
                    "compile (weft_engine_config lacks struct_size/abi_version "
                    "fields)\n");
        }
        CHECK(rc == 0);
        if (rc == 0) {
            if (have_capture) {
                snprintf(cmd, sizeof(cmd), "'%s' '%s' '%s' '%s'",
                         engine_probe_bin, engine_lib, valid_size,
                         valid_abi);
            } else {
                snprintf(cmd, sizeof(cmd), "'%s' '%s'", engine_probe_bin,
                         engine_lib);
            }
            rc = system(cmd);
            if (rc != 0)
                fprintf(stderr,
                        "runtime_context D2 RED: libweft-engine did not "
                        "reject missing/mismatched struct_size/abi_version or "
                        "accept valid config (probe rc=%d)\n",
                        rc);
            CHECK(rc == 0);
        }
    }
}

int main(void)
{
    test_default_config_and_forwarding();
    test_invalid_configs();
    test_reference_counting_and_stale_handles();
    test_engine_init_failures();
    test_error_module();
    test_concurrent_error_tls_isolation();
    test_log_module();
    test_context_log_integration();
    test_concurrent_reference_counting();
    test_d1_singleton_config_conflict();
    test_d1_reload_clears_stale_error();
    test_d1_singleton_long_cycles();
    test_d3_active_operation_pins();
    test_d3_busy_unload_and_lock_order();
    test_d3_state_machine_and_loader_claims();
    test_d2_abi_version_handshake_contract();

    if (g_failures != 0) {
        fprintf(stderr, "runtime_context: %d/%d checks failed\n", g_failures,
                g_checks);
        return 1;
    }
    printf("runtime_context: %d checks passed\n", g_checks);
    return 0;
}
