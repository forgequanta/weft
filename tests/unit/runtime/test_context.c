/*
 * Unit tests for the Weft runtime context / error / log module (task 6.1).
 *
 * The test binary provides strong mock definitions of the weak engine hooks
 * used by src/runtime/context.c (weft_engine_init/cleanup/dlerror), so the
 * root weft_core target does not need to link libweft-engine.so.
 */
#define _GNU_SOURCE

#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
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
    pthread_mutex_unlock(&g_mock_mu);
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
    pthread_mutex_lock(&g_mock_mu);
    g_cleanup_calls++;
    g_last_cleanup_engine = e;
    if (!e) {
        g_last_cleanup_was_null = 1;
    } else if (e == (weft_engine *)(void *)&g_mock_token) {
        if (g_live_engines > 0)
            g_live_engines--;
    }
    pthread_mutex_unlock(&g_mock_mu);
}

const char *weft_engine_dlerror(weft_engine *e)
{
    (void)e;
    return g_mock_error_text ? g_mock_error_text : "mock engine error";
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
        char dir[] = "/tmp/opencode/weft_ctx_XXXXXX";
        char logpath[512];
        char libbuf[256] = "/opt/weft/libA:/opt/weft/libB";
        char expected_lib[256];
        int dyn;

        CHECK(mkdtemp(dir) != NULL);
        snprintf(logpath, sizeof(logpath), "%s/engine.log", dir);
        snprintf(expected_lib, sizeof(expected_lib), "%s", libbuf);

        for (dyn = 0; dyn <= 1; dyn++) {
            weft_config cfg;
            int i;
            memset(&cfg, 0, sizeof(cfg));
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
    cfg.exit_policy = (weft_exit_policy)123;
    check_invalid_config(&cfg, "exit_policy");

    memset(&cfg, 0, sizeof(cfg));
    cfg.exit_policy = (weft_exit_policy)-1;
    check_invalid_config(&cfg, "exit_policy");

    memset(&cfg, 0, sizeof(cfg));
    cfg.dynarec = 2;
    check_invalid_config(&cfg, "dynarec");

    memset(&cfg, 0, sizeof(cfg));
    cfg.dynarec = -2;
    check_invalid_config(&cfg, "dynarec");

    memset(&cfg, 0, sizeof(cfg));
    cfg.trace = 2;
    check_invalid_config(&cfg, "trace");

    memset(&cfg, 0, sizeof(cfg));
    cfg.trace = -1;
    check_invalid_config(&cfg, "trace");

    memset(&cfg, 0, sizeof(cfg));
    cfg.host_dispatch_signal = 2;
    check_invalid_config(&cfg, "host_dispatch_signal");

    memset(&cfg, 0, sizeof(cfg));
    cfg.host_dispatch_signal = -1;
    check_invalid_config(&cfg, "host_dispatch_signal");

    memset(&cfg, 0, sizeof(cfg));
    cfg.guest_stack_size = 1;
    check_invalid_config(&cfg, "guest_stack_size");

    memset(&cfg, 0, sizeof(cfg));
    cfg.guest_stack_size = 4096;
    check_invalid_config(&cfg, "guest_stack_size");

    memset(&cfg, 0, sizeof(cfg));
    cfg.guest_stack_size = (size_t)2 * 1024u * 1024u * 1024u;
    check_invalid_config(&cfg, "guest_stack_size");

    memset(&cfg, 0, sizeof(cfg));
    cfg.guest_stack_size = (size_t)-1;
    check_invalid_config(&cfg, "guest_stack_size");

    /* Valid boundary values pass validation and reach the engine. */
    memset(&cfg, 0, sizeof(cfg));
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

    w2 = weft_load(NULL);
    CHECK(w2 != NULL);
    CHECK(w2 != w1);
    CHECK(mock_get_init_calls() == 1);
    CHECK(mock_get_cleanup_calls() == 0);
    if (w2) {
        CHECK(w2->engine == (weft_engine *)(void *)&g_mock_token);
        CHECK(weft_error_set(w2, "still-usable") == WEFT_OK);
        CHECK_STR_CONTAINS(weft_error_peek(w2), "still-usable");
    }

    /* First unload only drops one reference. */
    CHECK(weft_unload(w1) == WEFT_OK);
    CHECK(mock_get_cleanup_calls() == 0);
    CHECK(mock_get_live_engines() == 1);

    /* The second handle remains usable. */
    CHECK(weft_error_set(w2, "post-unload-w1") == WEFT_OK);
    CHECK_STR_CONTAINS(weft_error_get(w2), "post-unload-w1");

    /* Reusing the already-unloaded handle fails safely. */
    CHECK(weft_unload(w1) != WEFT_OK);
    CHECK(mock_get_cleanup_calls() == 0);
    /* dlerror on a stale handle is safe (never dereferences the pointer) and
     * reports the stale-operation error keyed by that handle. */
    CHECK_STR_CONTAINS(weft_dlerror(w1), "unknown or already unloaded");
    CHECK(weft_dlerror(w1) == NULL);

    CHECK(weft_unload(w2) == WEFT_OK);
    CHECK(mock_get_cleanup_calls() == 1);
    CHECK(mock_get_live_engines() == 0);

    /* Repeated stale unload is safe and does not double-clean. */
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

    /* Per-context isolation in the same thread. */
    CHECK(weft_error_set(w1, "ctx-one-%d", 1) == WEFT_OK);
    CHECK(weft_error_set(w2, "ctx-two-%d", 2) == WEFT_OK);
    CHECK(weft_dlerror(NULL) == NULL);
    CHECK_STR_CONTAINS(weft_error_peek(w1), "ctx-one-1");
    CHECK_STR_CONTAINS(weft_error_peek(w2), "ctx-two-2");
    CHECK_STR_CONTAINS(weft_dlerror(w1), "ctx-one-1");
    CHECK(weft_dlerror(w1) == NULL);
    CHECK_STR_CONTAINS(weft_dlerror(w2), "ctx-two-2");
    CHECK(weft_dlerror(w2) == NULL);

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
    char dir[] = "/tmp/opencode/weft_log_XXXXXX";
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

    CHECK(mkdtemp(dir) != NULL);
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
    char dir[] = "/tmp/opencode/weft_ctxlog_XXXXXX";
    char path[512];
    char badpath[512];
    weft_config cfg;
    weft_ctx *w;
    const char *err;
    char *text;
    size_t len = 0;

    CHECK(mkdtemp(dir) != NULL);
    snprintf(path, sizeof(path), "%s/weft.log", dir);
    snprintf(badpath, sizeof(badpath), "%s/missing/weft.log", dir);

    /* Invalid log_path fails weft_load with a readable error and does not
     * reach engine_init. */
    memset(&cfg, 0, sizeof(cfg));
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

    if (g_failures != 0) {
        fprintf(stderr, "runtime_context: %d/%d checks failed\n", g_failures,
                g_checks);
        return 1;
    }
    printf("runtime_context: %d checks passed\n", g_checks);
    return 0;
}
