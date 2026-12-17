#define _GNU_SOURCE

#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "loader/dl_api.h"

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

typedef struct mock_engine {
    int dlinfo_calls;
    int dlsym_calls;
    const weft_ctx *last_ctx;
    void *last_handle;
    int last_request;
    void *last_arg;
    char last_symbol[128];
    int dlinfo_status;
    void *dlinfo_result;
    int dlinfo_write_error;
    const char *dlinfo_error_text;
    int dlsym_status;
    void *dlsym_result;
    int dlsym_write_error;
    const char *dlsym_error_text;
} mock_engine;

static int mock_dlinfo(const weft_ctx *ctx, void *handle, int request,
                       void *arg, void *user)
{
    mock_engine *m = (mock_engine *)user;

    m->dlinfo_calls++;
    m->last_ctx = ctx;
    m->last_handle = handle;
    m->last_request = request;
    m->last_arg = arg;
    if (m->dlinfo_write_error) {
        weft_dlapi_error_set(ctx, "%s",
                             m->dlinfo_error_text ? m->dlinfo_error_text
                                                  : "engine error");
    }
    if (m->dlinfo_status == WEFT_OK && request == RTLD_DI_LINKMAP && arg)
        *(void **)arg = m->dlinfo_result;
    return m->dlinfo_status;
}

static int mock_dlsym(const weft_ctx *ctx, void *handle, const char *symbol,
                      void **out, void *user)
{
    mock_engine *m = (mock_engine *)user;

    m->dlsym_calls++;
    m->last_ctx = ctx;
    m->last_handle = handle;
    snprintf(m->last_symbol, sizeof(m->last_symbol), "%s",
             symbol ? symbol : "<null>");
    if (m->dlsym_write_error) {
        weft_dlapi_error_set(ctx, "%s",
                             m->dlsym_error_text ? m->dlsym_error_text
                                                 : "engine error");
    }
    if (out)
        *out = m->dlsym_result;
    return m->dlsym_status;
}

static int marker_a = 1;
static int marker_b = 2;

static const weft_ctx *fake_ctx(int *marker)
{
    return (const weft_ctx *)(void *)marker;
}

static void test_tls_error_semantics(void)
{
    const weft_ctx *a = fake_ctx(&marker_a);
    const weft_ctx *b = fake_ctx(&marker_b);

    /* Default (NULL) context initially has no error. */
    CHECK(weft_dlapi_error_get(NULL) == NULL);
    CHECK(weft_dlapi_error_peek(NULL) == NULL);
    CHECK(weft_dlapi_error_is_set(NULL) == 0);

    CHECK(weft_dlapi_error_set(NULL, "default error %d", 7) == WEFT_OK);
    CHECK(weft_dlapi_error_is_set(NULL) == 1);
    CHECK_STR_CONTAINS(weft_dlapi_error_peek(NULL), "default error 7");
    /* peek does not consume */
    CHECK_STR_CONTAINS(weft_dlapi_error_peek(NULL), "default error 7");
    CHECK(weft_dlapi_error_is_set(NULL) == 1);
    /* get follows POSIX dlerror: returns once, then cleared */
    CHECK_STR_CONTAINS(weft_dlapi_dlerror(NULL), "default error 7");
    CHECK(weft_dlapi_error_get(NULL) == NULL);
    CHECK(weft_dlapi_dlerror(NULL) == NULL);
    CHECK(weft_dlapi_error_is_set(NULL) == 0);

    /* Overwrite before read keeps only the latest error. */
    CHECK(weft_dlapi_error_set(NULL, "%s", "first") == WEFT_OK);
    CHECK(weft_dlapi_error_set(NULL, "%s", "second") == WEFT_OK);
    CHECK(strcmp(weft_dlapi_error_get(NULL), "second") == 0);
    CHECK(weft_dlapi_error_get(NULL) == NULL);

    /* Explicit clear discards an unconsumed error. */
    CHECK(weft_dlapi_error_set(NULL, "to be cleared") == WEFT_OK);
    weft_dlapi_error_clear(NULL);
    CHECK(weft_dlapi_error_is_set(NULL) == 0);
    CHECK(weft_dlapi_error_get(NULL) == NULL);

    /* Per-context isolation within one thread. */
    CHECK(weft_dlapi_error_init(a) == WEFT_OK);
    CHECK(weft_dlapi_error_init(b) == WEFT_OK);
    CHECK(weft_dlapi_error_set(a, "alpha-%d", 1) == WEFT_OK);
    CHECK(weft_dlapi_error_set(b, "beta-%d", 2) == WEFT_OK);
    CHECK(strcmp(weft_dlapi_error_peek(a), "alpha-1") == 0);
    CHECK(strcmp(weft_dlapi_error_peek(b), "beta-2") == 0);
    CHECK(strcmp(weft_dlapi_error_get(a), "alpha-1") == 0);
    CHECK(weft_dlapi_error_get(a) == NULL);
    CHECK(strcmp(weft_dlapi_error_get(b), "beta-2") == 0);
    CHECK(weft_dlapi_error_get(b) == NULL);
    CHECK(weft_dlapi_error_get(NULL) == NULL);

    /* Invalid formats are rejected without crashing. */
    CHECK(weft_dlapi_error_set(a, NULL) == WEFT_ERR_INVALID);
    CHECK(weft_dlapi_error_set_text(a, NULL) == WEFT_ERR_INVALID);

    /* Destroy clears the current thread's slot and invalidates the context. */
    CHECK(weft_dlapi_error_set(a, "old-context-error") == WEFT_OK);
    weft_dlapi_error_destroy(a);
    CHECK(weft_dlapi_error_get(a) == NULL);
    CHECK(weft_dlapi_error_peek(a) == NULL);

    /* Re-initializing the same opaque pointer gets a fresh generation. */
    CHECK(weft_dlapi_error_init(a) == WEFT_OK);
    CHECK(weft_dlapi_error_get(a) == NULL);
    CHECK(weft_dlapi_error_set(a, "new-context-error") == WEFT_OK);
    CHECK(strcmp(weft_dlapi_error_get(a), "new-context-error") == 0);
    /* Destroying A does not affect B. */
    CHECK(weft_dlapi_error_set(b, "still-here") == WEFT_OK);
    weft_dlapi_error_destroy(a);
    CHECK(strcmp(weft_dlapi_error_get(b), "still-here") == 0);
    weft_dlapi_error_destroy(b);
    weft_dlapi_error_destroy(b); /* idempotent */
    weft_dlapi_error_destroy(NULL);
    CHECK(weft_dlapi_error_get(NULL) == NULL);
}

static void test_error_formatting_and_truncation(void)
{
    const weft_ctx *ctx = fake_ctx(&marker_a);
    char *long_text;
    size_t long_len = (size_t)WEFT_DLAPI_ERROR_MAX * 4;
    const char *msg;

    CHECK(weft_dlapi_error_init(ctx) == WEFT_OK);

    CHECK(weft_dlapi_set_dlopen_error(ctx, "/opt/app/libmissing.so.9",
                                      "no such file or directory") == WEFT_OK);
    msg = weft_dlapi_error_peek(ctx);
    CHECK(msg != NULL);
    CHECK_STR_CONTAINS(msg, "/opt/app/libmissing.so.9");
    CHECK_STR_CONTAINS(msg, "no such file or directory");
    CHECK_STR_CONTAINS(msg, "dlopen");
    (void)weft_dlapi_error_get(ctx);

    CHECK(weft_dlapi_set_dlsym_error(ctx, (void *)0x1234, "weft_absent_sym") ==
          WEFT_OK);
    msg = weft_dlapi_error_get(ctx);
    CHECK(msg != NULL);
    CHECK_STR_CONTAINS(msg, "weft_absent_sym");
    CHECK_STR_CONTAINS(msg, "0x1234");
    CHECK(weft_dlapi_error_get(ctx) == NULL);

    CHECK(weft_dlapi_set_dlinfo_error(ctx, (void *)0x1234, 4242,
                                      "bad link map") == WEFT_OK);
    msg = weft_dlapi_error_get(ctx);
    CHECK(msg != NULL);
    CHECK_STR_CONTAINS(msg, "4242");
    CHECK_STR_CONTAINS(msg, "bad link map");
    CHECK(weft_dlapi_error_get(ctx) == NULL);

    /* NULL path/detail still produces a readable error. */
    CHECK(weft_dlapi_set_dlopen_error(ctx, NULL, NULL) == WEFT_OK);
    msg = weft_dlapi_error_get(ctx);
    CHECK(msg != NULL);
    CHECK(strlen(msg) > 0);
    CHECK(weft_dlapi_error_get(ctx) == NULL);

    /* Overlong formatted errors are truncated and NUL terminated. */
    long_text = (char *)malloc(long_len + 1);
    CHECK(long_text != NULL);
    if (long_text) {
        size_t i;
        for (i = 0; i < long_len; i++)
            long_text[i] = (char)('a' + (i % 26));
        long_text[long_len] = '\0';
        CHECK(weft_dlapi_error_set(ctx, "prefix:%s:suffix", long_text) ==
              WEFT_OK);
        msg = weft_dlapi_error_get(ctx);
        CHECK(msg != NULL);
        CHECK(strlen(msg) == (size_t)WEFT_DLAPI_ERROR_MAX - 1);
        CHECK(strncmp(msg, "prefix:", 7) == 0);
        CHECK(weft_dlapi_error_get(ctx) == NULL);

        CHECK(weft_dlapi_error_set_text(ctx, long_text) == WEFT_OK);
        msg = weft_dlapi_error_get(ctx);
        CHECK(msg != NULL);
        CHECK(strlen(msg) == (size_t)WEFT_DLAPI_ERROR_MAX - 1);
        CHECK(weft_dlapi_error_get(ctx) == NULL);
        free(long_text);
    }

    weft_dlapi_error_destroy(ctx);
}

static void test_handle_validation(void)
{
    const weft_ctx *ctx = fake_ctx(&marker_a);
    void *h1 = (void *)(uintptr_t)0x1000;
    void *h2 = (void *)(uintptr_t)0x2000;
    void *unknown = (void *)(uintptr_t)0xDEAD;
    char err[256];

    CHECK(weft_dlapi_error_init(ctx) == WEFT_OK);

    err[0] = 'X';
    CHECK(weft_dlapi_validate_handle(ctx, NULL, err, sizeof(err)) ==
          WEFT_ERR_INVALID);
    CHECK(err[0] != '\0');

    /* No handles registered yet. */
    CHECK(weft_dlapi_validate_handle(ctx, h1, err, sizeof(err)) ==
          WEFT_ERR_NOT_FOUND);
    CHECK_STR_CONTAINS(err, "unknown");
    CHECK(weft_dlapi_register_handle(ctx, NULL) == WEFT_ERR_INVALID);
    CHECK(weft_dlapi_unregister_handle(ctx, NULL) == WEFT_ERR_INVALID);

    CHECK(weft_dlapi_register_handle(ctx, h1) == WEFT_OK);
    CHECK(weft_dlapi_register_handle(ctx, h2) == WEFT_OK);
    /* Duplicate registration is idempotent. */
    CHECK(weft_dlapi_register_handle(ctx, h1) == WEFT_OK);
    CHECK(weft_dlapi_validate_handle(ctx, h1, err, sizeof(err)) == WEFT_OK);
    CHECK(err[0] == '\0');
    CHECK(weft_dlapi_validate_handle(ctx, h2, NULL, 0) == WEFT_OK);
    CHECK(weft_dlapi_validate_handle(ctx, unknown, err, sizeof(err)) ==
          WEFT_ERR_NOT_FOUND);
    CHECK_STR_CONTAINS(err, "unknown");

    CHECK(weft_dlapi_unregister_handle(ctx, h1) == WEFT_OK);
    CHECK(weft_dlapi_validate_handle(ctx, h1, err, sizeof(err)) ==
          WEFT_ERR_NOT_FOUND);
    CHECK(weft_dlapi_validate_handle(ctx, h2, err, sizeof(err)) == WEFT_OK);
    CHECK(weft_dlapi_unregister_handle(ctx, h1) == WEFT_ERR_NOT_FOUND);
    CHECK(weft_dlapi_unregister_handle(ctx, unknown) == WEFT_ERR_NOT_FOUND);

    /* Destroying the context invalidates its handles and ops. */
    CHECK(weft_dlapi_register_handle(ctx, unknown) == WEFT_OK);
    weft_dlapi_error_destroy(ctx);
    CHECK(weft_dlapi_validate_handle(ctx, h2, err, sizeof(err)) ==
          WEFT_ERR_NOT_FOUND);
    CHECK(weft_dlapi_validate_handle(ctx, unknown, err, sizeof(err)) ==
          WEFT_ERR_NOT_FOUND);
}

static void test_dlinfo_forwarding(void)
{
    const weft_ctx *ctx = fake_ctx(&marker_a);
    const weft_ctx *no_ops_ctx = fake_ctx(&marker_b);
    void *h1 = (void *)(uintptr_t)0x1000;
    void *h2 = (void *)(uintptr_t)0x2000;
    void *unknown = (void *)(uintptr_t)0xBEEF;
    void *result = NULL;
    mock_engine m;
    weft_dlapi_ops ops;
    const char *msg;

    memset(&m, 0, sizeof(m));
    memset(&ops, 0, sizeof(ops));
    ops.dlinfo = mock_dlinfo;
    ops.dlsym = mock_dlsym;
    ops.user = &m;

    CHECK(weft_dlapi_error_init(ctx) == WEFT_OK);
    CHECK(weft_dlapi_register_handle(ctx, h1) == WEFT_OK);
    CHECK(weft_dlapi_register_handle(ctx, h2) == WEFT_OK);
    CHECK(weft_dlapi_set_ops(ctx, &ops) == WEFT_OK);
    CHECK(weft_dlapi_set_ops(NULL, NULL) == WEFT_OK);

    /* Successful RTLD_DI_LINKMAP forwarding. */
    m.dlinfo_status = WEFT_OK;
    m.dlinfo_result = (void *)(uintptr_t)0xABCD;
    result = NULL;
    CHECK(weft_dlapi_dlinfo(ctx, h1, RTLD_DI_LINKMAP, &result) == WEFT_OK);
    CHECK(result == (void *)(uintptr_t)0xABCD);
    CHECK(m.dlinfo_calls == 1);
    CHECK(m.last_ctx == ctx);
    CHECK(m.last_handle == h1);
    CHECK(m.last_request == RTLD_DI_LINKMAP);
    CHECK(m.last_arg == &result);
    CHECK(weft_dlapi_error_get(ctx) == NULL);

    /* NULL handle / NULL arg / unknown or closed handle. */
    CHECK(weft_dlapi_dlinfo(ctx, NULL, RTLD_DI_LINKMAP, &result) ==
          WEFT_ERR_INVALID);
    msg = weft_dlapi_error_get(ctx);
    CHECK(msg != NULL && strlen(msg) > 0);
    CHECK(m.dlinfo_calls == 1);

    CHECK(weft_dlapi_dlinfo(ctx, h1, RTLD_DI_LINKMAP, NULL) ==
          WEFT_ERR_INVALID);
    msg = weft_dlapi_error_get(ctx);
    CHECK(msg != NULL);
    CHECK_STR_CONTAINS(msg, "NULL");
    CHECK(m.dlinfo_calls == 1);

    CHECK(weft_dlapi_dlinfo(ctx, unknown, RTLD_DI_LINKMAP, &result) ==
          WEFT_ERR_NOT_FOUND);
    msg = weft_dlapi_error_get(ctx);
    CHECK(msg != NULL);
    CHECK_STR_CONTAINS(msg, "unknown");
    CHECK(m.dlinfo_calls == 1);

    CHECK(weft_dlapi_unregister_handle(ctx, h2) == WEFT_OK);
    CHECK(weft_dlapi_dlinfo(ctx, h2, RTLD_DI_LINKMAP, &result) ==
          WEFT_ERR_NOT_FOUND);
    msg = weft_dlapi_error_get(ctx);
    CHECK(msg != NULL && strlen(msg) > 0);
    CHECK(m.dlinfo_calls == 1);

    /* Unsupported requests return WEFT_ERR_UNSUPPORTED with readable text. */
    CHECK(weft_dlapi_dlinfo(ctx, h1, 4242, &result) == WEFT_ERR_UNSUPPORTED);
    msg = weft_dlapi_error_get(ctx);
    CHECK(msg != NULL);
    CHECK_STR_CONTAINS(msg, "unsupported");
    CHECK_STR_CONTAINS(msg, "4242");
    CHECK(m.dlinfo_calls == 1);
#ifdef RTLD_DI_ORIGIN
    CHECK(weft_dlapi_dlinfo(ctx, h1, RTLD_DI_ORIGIN, &result) ==
          WEFT_ERR_UNSUPPORTED);
    (void)weft_dlapi_error_get(ctx);
    CHECK(m.dlinfo_calls == 1);
#endif

    /* Hook returns an error without setting text: wrapper supplies text. */
    m.dlinfo_status = WEFT_ERR_NOT_FOUND;
    CHECK(weft_dlapi_dlinfo(ctx, h1, RTLD_DI_LINKMAP, &result) ==
          WEFT_ERR_NOT_FOUND);
    msg = weft_dlapi_error_get(ctx);
    CHECK(msg != NULL);
    CHECK_STR_CONTAINS(msg, "dlinfo");
    CHECK_STR_CONTAINS(msg, "2");
    CHECK(m.dlinfo_calls == 2);

    /* Hook-provided error text is preserved. */
    m.dlinfo_status = WEFT_ERR_IO;
    m.dlinfo_write_error = 1;
    m.dlinfo_error_text = "custom dlinfo engine failure";
    CHECK(weft_dlapi_dlinfo(ctx, h1, RTLD_DI_LINKMAP, &result) ==
          WEFT_ERR_IO);
    msg = weft_dlapi_error_get(ctx);
    CHECK(msg != NULL);
    CHECK(strcmp(msg, "custom dlinfo engine failure") == 0);
    m.dlinfo_write_error = 0;
    m.dlinfo_status = WEFT_OK;

    /* No ops / no dlinfo callback registered. */
    CHECK(weft_dlapi_error_init(no_ops_ctx) == WEFT_OK);
    CHECK(weft_dlapi_register_handle(no_ops_ctx, h1) == WEFT_OK);
    CHECK(weft_dlapi_dlinfo(no_ops_ctx, h1, RTLD_DI_LINKMAP, &result) ==
          WEFT_ERR_NOT_INIT);
    msg = weft_dlapi_error_get(no_ops_ctx);
    CHECK(msg != NULL);
    CHECK_STR_CONTAINS(msg, "dlinfo");

    /* Clearing ops makes forwarding unavailable again. */
    CHECK(weft_dlapi_clear_ops(ctx) == WEFT_OK);
    CHECK(weft_dlapi_dlinfo(ctx, h1, RTLD_DI_LINKMAP, &result) ==
          WEFT_ERR_NOT_INIT);
    CHECK(weft_dlapi_error_get(ctx) != NULL);

    weft_dlapi_error_destroy(ctx);
    weft_dlapi_error_destroy(no_ops_ctx);
}

static void test_dlsym_forwarding(void)
{
    const weft_ctx *ctx = fake_ctx(&marker_a);
    const weft_ctx *no_ops_ctx = fake_ctx(&marker_b);
    void *h1 = (void *)(uintptr_t)0x1000;
    void *unknown = (void *)(uintptr_t)0xDEAD;
    void *sym;
    mock_engine m;
    weft_dlapi_ops ops;
    const char *msg;

    memset(&m, 0, sizeof(m));
    memset(&ops, 0, sizeof(ops));
    ops.dlinfo = mock_dlinfo;
    ops.dlsym = mock_dlsym;
    ops.user = &m;

    CHECK(weft_dlapi_error_init(ctx) == WEFT_OK);
    CHECK(weft_dlapi_register_handle(ctx, h1) == WEFT_OK);
    CHECK(weft_dlapi_set_ops(ctx, &ops) == WEFT_OK);

    /* Success. */
    m.dlsym_status = WEFT_OK;
    m.dlsym_result = (void *)(uintptr_t)0xCAFE;
    sym = weft_dlapi_dlsym(ctx, h1, "guest_add");
    CHECK(sym == (void *)(uintptr_t)0xCAFE);
    CHECK(m.dlsym_calls == 1);
    CHECK(m.last_ctx == ctx);
    CHECK(m.last_handle == h1);
    CHECK(strcmp(m.last_symbol, "guest_add") == 0);
    CHECK(weft_dlapi_error_get(ctx) == NULL);

    /* Missing symbol: hook returns NOT_FOUND or OK + NULL -> NULL + error. */
    m.dlsym_status = WEFT_ERR_NOT_FOUND;
    m.dlsym_result = NULL;
    sym = weft_dlapi_dlsym(ctx, h1, "missing_symbol_a");
    CHECK(sym == NULL);
    msg = weft_dlapi_error_get(ctx);
    CHECK(msg != NULL);
    CHECK_STR_CONTAINS(msg, "missing_symbol_a");
    CHECK_STR_CONTAINS(msg, "0x1000");
    CHECK(m.dlsym_calls == 2);

    m.dlsym_status = WEFT_OK;
    m.dlsym_result = NULL;
    sym = weft_dlapi_dlsym(ctx, h1, "missing_symbol_b");
    CHECK(sym == NULL);
    msg = weft_dlapi_error_get(ctx);
    CHECK(msg != NULL);
    CHECK_STR_CONTAINS(msg, "missing_symbol_b");
    CHECK(m.dlsym_calls == 3);

    /* Hook-provided error is preserved. */
    m.dlsym_status = WEFT_ERR_IO;
    m.dlsym_result = NULL;
    m.dlsym_write_error = 1;
    m.dlsym_error_text = "custom dlsym engine failure";
    sym = weft_dlapi_dlsym(ctx, h1, "any_symbol");
    CHECK(sym == NULL);
    msg = weft_dlapi_error_get(ctx);
    CHECK(msg != NULL);
    CHECK(strcmp(msg, "custom dlsym engine failure") == 0);
    m.dlsym_write_error = 0;

    /* Invalid arguments never invoke the hook. */
    sym = weft_dlapi_dlsym(ctx, h1, NULL);
    CHECK(sym == NULL);
    msg = weft_dlapi_error_get(ctx);
    CHECK(msg != NULL && strlen(msg) > 0);

    sym = weft_dlapi_dlsym(ctx, h1, "");
    CHECK(sym == NULL);
    CHECK(weft_dlapi_error_get(ctx) != NULL);

    sym = weft_dlapi_dlsym(ctx, NULL, "x");
    CHECK(sym == NULL);
    msg = weft_dlapi_error_get(ctx);
    CHECK(msg != NULL && strlen(msg) > 0);

    sym = weft_dlapi_dlsym(ctx, unknown, "x");
    CHECK(sym == NULL);
    msg = weft_dlapi_error_get(ctx);
    CHECK(msg != NULL);
    CHECK_STR_CONTAINS(msg, "unknown");
    CHECK(m.dlsym_calls == 4);

    /* No ops registered. */
    CHECK(weft_dlapi_error_init(no_ops_ctx) == WEFT_OK);
    CHECK(weft_dlapi_register_handle(no_ops_ctx, h1) == WEFT_OK);
    sym = weft_dlapi_dlsym(no_ops_ctx, h1, "abc");
    CHECK(sym == NULL);
    msg = weft_dlapi_error_get(no_ops_ctx);
    CHECK(msg != NULL);
    CHECK_STR_CONTAINS(msg, "dlsym");

    weft_dlapi_error_destroy(ctx);
    weft_dlapi_error_destroy(no_ops_ctx);
}

typedef struct stress_arg {
    const weft_ctx *ctx;
    int tid;
    int iterations;
    int failures;
} stress_arg;

static void *stress_worker(void *arg)
{
    stress_arg *a = (stress_arg *)arg;
    int i;

    for (i = 0; i < a->iterations; i++) {
        char expected[160];
        const char *got;
        snprintf(expected, sizeof(expected), "thread-%d-iteration-%d-%s",
                 a->tid, i, "payload");
        if (weft_dlapi_error_set(a->ctx, "%s", expected) != WEFT_OK) {
            a->failures++;
            continue;
        }
        got = weft_dlapi_error_get(a->ctx);
        if (!got || strcmp(got, expected) != 0)
            a->failures++;
        if (weft_dlapi_error_get(a->ctx) != NULL)
            a->failures++;
    }
    return NULL;
}

static void run_stress(const weft_ctx *ctx, int iterations)
{
    pthread_t threads[8];
    stress_arg args[8];
    int i;

    for (i = 0; i < 8; i++) {
        args[i].ctx = ctx;
        args[i].tid = i;
        args[i].iterations = iterations;
        args[i].failures = 0;
        CHECK(pthread_create(&threads[i], NULL, stress_worker, &args[i]) == 0);
    }
    for (i = 0; i < 8; i++) {
        CHECK(pthread_join(threads[i], NULL) == 0);
        CHECK(args[i].failures == 0);
    }
}

static void test_thread_local_isolation(void)
{
    const weft_ctx *shared = fake_ctx(&marker_a);
    int markers[8];
    int i;

    CHECK(weft_dlapi_error_init(shared) == WEFT_OK);

    /* Main thread error must stay untouched by worker threads. */
    CHECK(weft_dlapi_error_set(shared, "main-thread-error") == WEFT_OK);
    run_stress(shared, 400);
    CHECK(strcmp(weft_dlapi_error_peek(shared), "main-thread-error") == 0);
    CHECK(strcmp(weft_dlapi_error_get(shared), "main-thread-error") == 0);
    CHECK(weft_dlapi_error_get(shared) == NULL);

    /* Default NULL context is also thread-local. */
    CHECK(weft_dlapi_error_set(NULL, "main-default-error") == WEFT_OK);
    run_stress(NULL, 300);
    CHECK(strcmp(weft_dlapi_error_get(NULL), "main-default-error") == 0);
    CHECK(weft_dlapi_error_get(NULL) == NULL);

    /* Concurrent registration/use/destroy of per-thread contexts. */
    for (i = 0; i < 8; i++) {
        markers[i] = i + 100;
        CHECK(weft_dlapi_error_init(fake_ctx(&markers[i])) == WEFT_OK);
    }
    {
        pthread_t threads[8];
        stress_arg args[8];
        for (i = 0; i < 8; i++) {
            args[i].ctx = fake_ctx(&markers[i]);
            args[i].tid = 100 + i;
            args[i].iterations = 300;
            args[i].failures = 0;
            CHECK(pthread_create(&threads[i], NULL, stress_worker, &args[i]) ==
                  0);
        }
        for (i = 0; i < 8; i++) {
            CHECK(pthread_join(threads[i], NULL) == 0);
            CHECK(args[i].failures == 0);
        }
        for (i = 0; i < 8; i++) {
            weft_dlapi_error_destroy(fake_ctx(&markers[i]));
            CHECK(weft_dlapi_error_get(fake_ctx(&markers[i])) == NULL);
        }
    }

    weft_dlapi_error_destroy(shared);
}

int main(void)
{
    test_tls_error_semantics();
    test_error_formatting_and_truncation();
    test_handle_validation();
    test_dlinfo_forwarding();
    test_dlsym_forwarding();
    test_thread_local_isolation();

    if (g_failures) {
        fprintf(stderr, "dl_api: %d/%d checks FAILED\n", g_failures, g_checks);
        return 1;
    }
    printf("dl_api: all %d checks passed\n", g_checks);
    return 0;
}
