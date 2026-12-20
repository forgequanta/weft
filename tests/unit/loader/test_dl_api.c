#define _GNU_SOURCE

#include <dlfcn.h>
#include <malloc.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "loader/dl_api.h"
#include "../../fixtures/mock_engine/mock_engine_test_helpers.h"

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

    /* Bounded slots: NULL uses the global slot; all non-NULL context pointers
     * map to the single singleton-context slot without dereferencing them.
     * Global and context errors stay isolated within one thread. */
    CHECK(weft_dlapi_error_init(a) == WEFT_OK);
    CHECK(weft_dlapi_error_init(b) == WEFT_OK);
    CHECK(weft_dlapi_error_set(NULL, "global-slot") == WEFT_OK);
    CHECK(weft_dlapi_error_set(a, "alpha-%d", 1) == WEFT_OK);
    CHECK(strcmp(weft_dlapi_error_peek(NULL), "global-slot") == 0);
    CHECK(strcmp(weft_dlapi_error_peek(a), "alpha-1") == 0);
    /* Another non-NULL pointer observes the same bounded context slot. */
    CHECK(strcmp(weft_dlapi_error_peek(b), "alpha-1") == 0);
    CHECK(weft_dlapi_error_set(b, "beta-%d", 2) == WEFT_OK);
    CHECK(strcmp(weft_dlapi_error_peek(a), "beta-2") == 0);
    CHECK(strcmp(weft_dlapi_error_get(a), "beta-2") == 0);
    CHECK(weft_dlapi_error_get(b) == NULL);
    CHECK(strcmp(weft_dlapi_error_get(NULL), "global-slot") == 0);
    CHECK(weft_dlapi_error_get(NULL) == NULL);

    /* Invalid formats are rejected without crashing. */
    CHECK(weft_dlapi_error_set(a, NULL) == WEFT_ERR_INVALID);
    CHECK(weft_dlapi_error_set_text(a, NULL) == WEFT_ERR_INVALID);

    /* Destroy clears the current thread's context slot (not global). */
    CHECK(weft_dlapi_error_set(a, "old-context-error") == WEFT_OK);
    CHECK(weft_dlapi_error_set(NULL, "global-kept") == WEFT_OK);
    weft_dlapi_error_destroy(a);
    CHECK(weft_dlapi_error_get(a) == NULL);
    CHECK(weft_dlapi_error_peek(a) == NULL);
    CHECK(strcmp(weft_dlapi_error_get(NULL), "global-kept") == 0);

    /* Re-initializing the same opaque pointer starts with an empty slot. */
    CHECK(weft_dlapi_error_init(a) == WEFT_OK);
    CHECK(weft_dlapi_error_get(a) == NULL);
    CHECK(weft_dlapi_error_set(a, "new-context-error") == WEFT_OK);
    CHECK(strcmp(weft_dlapi_error_get(a), "new-context-error") == 0);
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
    const weft_ctx *no_ops_ctx = NULL;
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
    const weft_ctx *no_ops_ctx = NULL;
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

/* ------------------------------------------------------------------------- */
/* Task 2.3 red contract (design D2/LIF-09): error storage TLS fixed slots    */
/* ------------------------------------------------------------------------- */

static int d1_error_storage_child(void)
{
    enum { FAKE_COUNT = 2000 };
    size_t before;
    size_t after;
    size_t delta;
    int i;

    alarm(30);

    /* Small-batch isolation: forged pointer errors do not overwrite the
     * default NULL-key slot on the same thread. */
    if (weft_dlapi_error_set(NULL, "global-sentinel") != WEFT_OK)
        return 2;
    for (i = 0; i < 2; i++) {
        const weft_ctx *fake =
            (const weft_ctx *)(uintptr_t)(0x1000u + (uintptr_t)i * 0x100u);
        if (weft_dlapi_error_set(fake, "small-forged-%d", i) != WEFT_OK)
            return 7;
        if (weft_dlapi_error_peek(fake) == NULL)
            return 8;
        if (weft_dlapi_error_get(fake) == NULL)
            return 9;
    }
    {
        const char *g = weft_dlapi_error_get(NULL);
        if (g == NULL || strcmp(g, "global-sentinel") != 0) {
            fprintf(stderr,
                    "runtime_dl_api D2 RED: forged pointer errors polluted "
                    "global NULL error slot\n");
            return 21;
        }
    }

    before = mallinfo2().uordblks;
    for (i = 0; i < FAKE_COUNT; i++) {
        const weft_ctx *fake =
            (const weft_ctx *)(uintptr_t)(0x10000u + (uintptr_t)i * 0x100u);
        char expect[64];
        const char *got;

        snprintf(expect, sizeof(expect), "forged-error-%d", i);
        if (weft_dlapi_error_set(fake, "%s", expect) != WEFT_OK) {
            fprintf(stderr,
                    "runtime_dl_api D2 RED: forged ctx error_set failed at %d\n",
                    i);
            return 3;
        }
        got = weft_dlapi_error_peek(fake);
        if (got == NULL || strcmp(got, expect) != 0) {
            fprintf(stderr,
                    "runtime_dl_api D2 RED: forged ctx error readback failed "
                    "at %d\n", i);
            return 4;
        }
        /* Consume through dlerror-style get; should not allocate a global
         * node per forged/retired context pointer. */
        if (weft_dlapi_error_get(fake) == NULL)
            return 5;
        if (weft_dlapi_error_get(fake) != NULL)
            return 6;
    }
    after = mallinfo2().uordblks;
    delta = after >= before ? after - before : 0;
    if (delta > 32u * 1024u) {
        fprintf(stderr,
                "runtime_dl_api D2 RED: %d forged/retired context error calls "
                "grew heap by %zu bytes (global dl_api error nodes created "
                "for invalid handles)\n",
                FAKE_COUNT, delta);
        return 20;
    }
    return 0;
}

static void test_d1_error_storage_fixed_tls(void)
{
    pid_t pid;
    int status = 0;

    fflush(NULL);
    pid = fork();
    if (pid < 0) {
        CHECK(0);
        return;
    }
    if (pid == 0)
        _exit(d1_error_storage_child());
    if (waitpid(pid, &status, 0) != pid) {
        CHECK(0);
        return;
    }
    if (!(WIFEXITED(status) && WEXITSTATUS(status) == 0)) {
        fprintf(stderr,
                "dl_api D2 RED: error storage fixed-TLS child failed "
                "(exit=%d signal=%d)\n",
                WIFEXITED(status) ? WEXITSTATUS(status) : -1,
                WIFSIGNALED(status) ? WTERMSIG(status) : 0);
    }
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

/* ------------------------------------------------------------------------- */
/* Task 2.1 red contract (design D2): centralized engine bridge              */
/* ------------------------------------------------------------------------- */

typedef weft_ctx *(*d2_load_fn)(const weft_config *);
typedef int (*d2_unload_fn)(weft_ctx *);
typedef void *(*d2_dlopen_fn)(weft_ctx *, const char *, int);
typedef const char *(*d2_dlerror_fn)(weft_ctx *);
typedef int (*mock_counter_fn)(void);

static void d2_print_status(const char *label, int status)
{
    if (status == -2)
        fprintf(stderr, "D2 %s: child timed out\n", label);
    else if (status < 0)
        fprintf(stderr, "D2 %s: waitpid failed (%s)\n", label,
                strerror(errno));
    else if (WIFSIGNALED(status))
        fprintf(stderr, "D2 %s: child died by signal %d\n", label,
                WTERMSIG(status));
    else if (WIFEXITED(status) && WEXITSTATUS(status) != 0)
        fprintf(stderr, "D2 %s: child exited %d\n", label,
                WEXITSTATUS(status));
}

/*
 * Scenario A (unified bridge / no per-module dlopen, retry after transient
 * load failure):
 *   1. $ORIGIN has libweft.so but no libweft-engine.so; weft_load fails.
 *   2. A complete 13-symbol mock engine appears; retrying weft_load succeeds
 *      (load-time engine resolution failure is not permanently cached).
 *   3. Remove libweft-engine.so from $ORIGIN. The loader API must reuse the
 *      full table already resolved by the unified bridge at weft_load and
 *      succeed; current loader_api.c instead performs its own $ORIGIN dlopen,
 *      fails, and caches that failure permanently (ARC-03 red evidence).
 *   4. Restore the engine file and retry weft_dlopen; it must still succeed.
 */
static int d2_child_loader_bridge_contract(const char *dir,
                                           const char *engine_backup,
                                           const char *flag_file)
{
    char libpath[1200];
    char engine_dest[1200];
    void *lh;
    d2_load_fn load_fn;
    d2_unload_fn unload_fn;
    d2_dlopen_fn dlopen_fn;
    d2_dlerror_fn dlerror_fn;
    weft_ctx *w;
    void *h1;
    void *h2;
    const char *err;

    alarm(25);
    snprintf(libpath, sizeof(libpath), "%s/libweft.so", dir);
    snprintf(engine_dest, sizeof(engine_dest), "%s/libweft-engine.so", dir);
    lh = dlopen(libpath, RTLD_NOW | RTLD_LOCAL);
    if (lh == NULL) {
        fprintf(stderr, "loader D2 child: dlopen %s failed: %s\n", libpath,
                dlerror());
        return 1;
    }
    load_fn = (d2_load_fn)dlsym(lh, "weft_load");
    unload_fn = (d2_unload_fn)dlsym(lh, "weft_unload");
    dlopen_fn = (d2_dlopen_fn)dlsym(lh, "weft_dlopen");
    dlerror_fn = (d2_dlerror_fn)dlsym(lh, "weft_dlerror");
    if (!load_fn || !unload_fn || !dlopen_fn || !dlerror_fn) {
        fprintf(stderr, "loader D2 child: missing libweft API symbols\n");
        return 2;
    }

    w = load_fn(NULL);
    if (w != NULL) {
        fprintf(stderr,
                "loader D2 child: weft_load unexpectedly succeeded without "
                "any engine library\n");
        unload_fn(w);
        return 3;
    }
    err = dlerror_fn(NULL);
    if (err == NULL || err[0] == '\0')
        fprintf(stderr,
                "loader D2 child: missing-engine load failure had no "
                "diagnostic\n");

    if (mock_copy_file(engine_backup, engine_dest) != 0) {
        fprintf(stderr, "loader D2 child: cannot install full mock engine\n");
        return 4;
    }
    w = load_fn(NULL);
    if (w == NULL) {
        fprintf(stderr,
                "loader D2 RED: weft_load did not retry after engine library "
                "appeared: %s\n",
                dlerror_fn(NULL) ? dlerror_fn(NULL) : "(no dlerror)");
        return 10;
    }

    if (unlink(engine_dest) != 0) {
        fprintf(stderr, "loader D2 child: cannot unlink engine: %s\n",
                strerror(errno));
        return 5;
    }

    /* First loader API call after load-time resolution: under the unified
     * bridge this uses the cached full table and never reopens
     * libweft-engine.so. The preloaded interposer fails any late per-module
     * dlopen while the flag file exists, so the current separate-resolution
     * path latches g_engine_resolved=1 empty. */
    if (mock_touch_file(flag_file) != 0) {
        fprintf(stderr, "loader D2 child: cannot create dlopen flag file\n");
        return 8;
    }
    h1 = dlopen_fn(w, "libfake_d2.so", RTLD_NOW);
    unlink(flag_file);
    err = dlerror_fn(w);
    if (h1 == NULL)
        fprintf(stderr,
                "loader D2 child: first weft_dlopen with per-module dlopen "
                "failure failed: %s\n",
                err ? err : "(no dlerror)");

    if (unlink(engine_dest) != 0 && errno != ENOENT) {
        /* engine file was already removed above; keep restoration path */
    }
    if (mock_copy_file(engine_backup, engine_dest) != 0) {
        fprintf(stderr, "loader D2 child: cannot restore mock engine\n");
        return 6;
    }
    h2 = dlopen_fn(w, "libfake_d2.so", RTLD_NOW);
    if (h2 == NULL) {
        const char *e2 = dlerror_fn(w);
        fprintf(stderr,
                "runtime_dl_api D2 RED: loader module did not reuse the "
                "full-table bridge resolved at weft_load and permanently "
                "cached its own resolution failure (h1=%p h2=%p): %s\n",
                h1, h2, e2 ? e2 : "(no dlerror)");
        unload_fn(w);
        return 20;
    }
    if (h1 == NULL) {
        /* A retry succeeded but the first call still did a separate dlopen;
         * under the unified full-table bridge the first call must succeed. */
        fprintf(stderr,
                "runtime_dl_api D2 RED: loader module performed a separate "
                "dlopen on first use instead of reusing the unified bridge "
                "table (h1=NULL, h2=%p)\n", h2);
        unload_fn(w);
        return 21;
    }
    if (unload_fn(w) != WEFT_OK) {
        fprintf(stderr, "loader D2 child: weft_unload failed\n");
        return 7;
    }
    dlclose(lh);
    return 0;
}

/*
 * Scenario B: a partial mock engine missing weft_engine_call must be rejected
 * by the full-table bridge at weft_load, and none of its handler functions
 * (here weft_engine_dlopen) may be invoked.
 */
static int d2_child_loader_incomplete_engine(const char *dir)
{
    char libpath[1200];
    char engpath[1200];
    void *lh;
    void *eh;
    d2_load_fn load_fn;
    d2_unload_fn unload_fn;
    d2_dlopen_fn dlopen_fn;
    d2_dlerror_fn dlerror_fn;
    mock_counter_fn dlopen_calls_fn;
    weft_ctx *w;
    const char *err;

    alarm(25);
    snprintf(libpath, sizeof(libpath), "%s/libweft.so", dir);
    snprintf(engpath, sizeof(engpath), "%s/libweft-engine.so", dir);
    lh = dlopen(libpath, RTLD_NOW | RTLD_LOCAL);
    if (lh == NULL) {
        fprintf(stderr, "incomplete D2 child: dlopen %s failed: %s\n",
                libpath, dlerror());
        return 1;
    }
    load_fn = (d2_load_fn)dlsym(lh, "weft_load");
    unload_fn = (d2_unload_fn)dlsym(lh, "weft_unload");
    dlopen_fn = (d2_dlopen_fn)dlsym(lh, "weft_dlopen");
    dlerror_fn = (d2_dlerror_fn)dlsym(lh, "weft_dlerror");
    if (!load_fn || !unload_fn || !dlopen_fn || !dlerror_fn) {
        fprintf(stderr, "incomplete D2 child: missing libweft API symbols\n");
        return 2;
    }

    w = load_fn(NULL);
    if (w != NULL) {
        void *h = dlopen_fn(w, "libfake_d2.so", RTLD_NOW);
        fprintf(stderr,
                "runtime_dl_api D2 RED: incomplete mock engine missing "
                "weft_engine_call was accepted through a partial per-module "
                "symbol table (weft_load=%p weft_dlopen=%p)\n", w, h);
        unload_fn(w);
        return 30;
    }
    err = dlerror_fn(NULL);
    if (err == NULL || err[0] == '\0') {
        fprintf(stderr,
                "incomplete D2 child: incomplete-engine load failure had no "
                "diagnostic\n");
        return 31;
    }
    eh = dlopen(engpath, RTLD_NOW | RTLD_LOCAL);
    if (eh != NULL) {
        dlopen_calls_fn =
            (mock_counter_fn)dlsym(eh, "mock_engine_dlopen_calls");
        if (dlopen_calls_fn != NULL && dlopen_calls_fn() != 0) {
            fprintf(stderr,
                    "runtime_dl_api D2 RED: loader invoked mock "
                    "weft_engine_dlopen %d time(s) despite incomplete engine "
                    "symbol table\n",
                    dlopen_calls_fn());
            return 32;
        }
        dlclose(eh);
    }
    dlclose(lh);
    return 0;
}

static int d2_run_child_mode(void)
{
    const char *mode = getenv("WEFT_D2_MODE");
    const char *dir = getenv("WEFT_D2_DIR");
    const char *backup = getenv("WEFT_D2_ENGINE_BACKUP");
    const char *flag = getenv("WEFT_D2_FAIL_ENGINE_FLAG");

    if (mode == NULL || dir == NULL)
        return 126;
    if (strcmp(mode, "loader_bridge") == 0)
        return d2_child_loader_bridge_contract(dir, backup, flag);
    if (strcmp(mode, "loader_incomplete") == 0)
        return d2_child_loader_incomplete_engine(dir);
    return 127;
}

static void test_d2_engine_bridge_contract(void)
{
    char tmpdir[512];
    char cache_dir[1200];
    char incomplete_dir[1200];
    char libweft_src[1024];
    char engine_src[1200];
    char preload_src[1200];
    char engine_backup[1200];
    char incomplete_so[1200];
    char preload_so[1200];
    char flag_file[1200];
    char dest[1200];
    const char *root = mock_repo_root();
    int status;

    if (!mock_make_tmpdir("weft_dl_api_d2", tmpdir, sizeof(tmpdir))) {
        fprintf(stderr,
                "dl_api D2 setup: cannot create temp dir under TMPDIR=%s\n",
                getenv("TMPDIR") ? getenv("TMPDIR") : "(unset)");
        CHECK(0);
        return;
    }
    snprintf(cache_dir, sizeof(cache_dir), "%s/cache", tmpdir);
    snprintf(incomplete_dir, sizeof(incomplete_dir), "%s/incomplete", tmpdir);
    if (mkdir(cache_dir, 0700) != 0 || mkdir(incomplete_dir, 0700) != 0) {
        fprintf(stderr,
                "dl_api D2 setup: mkdir failed under TMPDIR=%s: %s\n",
                getenv("TMPDIR") ? getenv("TMPDIR") : "(unset)",
                strerror(errno));
        CHECK(0);
        mock_remove_tree(tmpdir);
        return;
    }
    if (!mock_find_build_file("libweft.so", libweft_src,
                              sizeof(libweft_src))) {
        fprintf(stderr, "dl_api D2 setup: libweft.so not found\n");
        CHECK(0);
        mock_remove_tree(tmpdir);
        return;
    }
    snprintf(engine_src, sizeof(engine_src),
             "%s/tests/fixtures/mock_engine/mock_engine.c", root);
    snprintf(preload_src, sizeof(preload_src),
             "%s/tests/fixtures/mock_engine/mock_dlopen_preload.c", root);
    snprintf(engine_backup, sizeof(engine_backup), "%s/full_engine.so", tmpdir);
    snprintf(incomplete_so, sizeof(incomplete_so), "%s/incomplete_engine.so",
             tmpdir);
    snprintf(preload_so, sizeof(preload_so), "%s/mock_dlopen_preload.so",
             tmpdir);
    snprintf(flag_file, sizeof(flag_file), "%s/fail_engine_dlopen.flag",
             tmpdir);

    if (mock_compile_shared(engine_src, engine_backup, "") != 0 ||
        mock_compile_shared(engine_src, incomplete_so, "-DMOCK_OMIT_CALL") !=
            0 ||
        mock_compile_shared(preload_src, preload_so, "") != 0) {
        fprintf(stderr,
                "dl_api D2 setup: failed to compile mock engine fixtures\n");
        CHECK(0);
        mock_remove_tree(tmpdir);
        return;
    }
    snprintf(dest, sizeof(dest), "%s/libweft.so", cache_dir);
    if (mock_copy_file(libweft_src, dest) != 0) {
        CHECK(0);
        mock_remove_tree(tmpdir);
        return;
    }
    /* cache_dir starts without libweft-engine.so to exercise load retry. */
    snprintf(dest, sizeof(dest), "%s/libweft.so", incomplete_dir);
    if (mock_copy_file(libweft_src, dest) != 0) {
        CHECK(0);
        mock_remove_tree(tmpdir);
        return;
    }
    snprintf(dest, sizeof(dest), "%s/libweft-engine.so", incomplete_dir);
    if (mock_copy_file(incomplete_so, dest) != 0) {
        CHECK(0);
        mock_remove_tree(tmpdir);
        return;
    }

    fflush(NULL);
    status = mock_run_self_mode("loader_bridge", cache_dir, engine_backup,
                                flag_file, preload_so, 30000);
    d2_print_status("loader unified bridge", status);
    CHECK(mock_status_ok(status));

    fflush(NULL);
    status = mock_run_self_mode("loader_incomplete", incomplete_dir, NULL,
                                flag_file, preload_so, 30000);
    d2_print_status("loader incomplete engine", status);
    CHECK(mock_status_ok(status));

    mock_remove_tree(tmpdir);
}

int main(void)
{
    if (getenv("WEFT_D2_MODE") != NULL)
        return d2_run_child_mode();

    test_tls_error_semantics();
    test_error_formatting_and_truncation();
    test_handle_validation();
    test_dlinfo_forwarding();
    test_dlsym_forwarding();
    test_thread_local_isolation();
    test_d1_error_storage_fixed_tls();
    test_d2_engine_bridge_contract();

    if (g_failures) {
        fprintf(stderr, "dl_api: %d/%d checks FAILED\n", g_failures, g_checks);
        return 1;
    }
    printf("dl_api: all %d checks passed\n", g_checks);
    return 0;
}
