/* Unit + real-engine integration tests for dlclose/RTLD_NODELETE/dlinfo
 * lifecycle (task 5.3, TDD).
 *
 * Pure-logic tests cover src/loader/dl_lifecycle.c (refcounts, NODELETE
 * retention, NOLOAD flag, dlinfo whitelist, unload callback, leak counts,
 * concurrent retain/release).
 *
 * Integration tests dlopen build/libweft-engine.so, compile a tiny x86_64
 * guest .so with zig into a temp dir, and exercise real box64 dlopen/dlclose
 * under dynarec=0 and dynarec=1:
 *  - normal close runs guest atexit + destructor once, reload runs ctor again
 *    and is callable (JIT block cleanup/reload),
 *  - RTLD_NODELETE close keeps mapping/symbols alive and RTLD_NOLOAD succeeds
 *    repeatedly,
 *  - forged/double handle close errors, dlinfo LINKMAP + unsupported req,
 *  - NOLOAD on an unloaded library fails with dlerror.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <link.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "loader/dl_lifecycle.h"
#include "weft_engine.h"

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond)                                                        \
    do {                                                                   \
        if (cond) {                                                        \
            g_pass++;                                                      \
        } else {                                                           \
            g_fail++;                                                      \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__,        \
                    #cond);                                                \
        }                                                                  \
    } while (0)

#define CHECK_RC(expr, expected)                                           \
    do {                                                                   \
        int _rc = (expr);                                                  \
        if (_rc == (expected)) {                                           \
            g_pass++;                                                      \
        } else {                                                           \
            g_fail++;                                                      \
            fprintf(stderr, "FAIL %s:%d: %s = %d, expected %d\n",          \
                    __FILE__, __LINE__, #expr, _rc, (expected));           \
        }                                                                  \
    } while (0)

/* ---------------- pure lifecycle tests ---------------- */

static int g_unload_calls = 0;
static void *g_unload_last = NULL;

static void test_unload_cb(void *user, void *handle)
{
    (void)user;
    g_unload_calls++;
    g_unload_last = handle;
}

static void test_lifecycle_refcount_and_double_close(void)
{
    weft_dl_lifecycle *lc = NULL;
    int created = -1;
    int unload = -1;
    static char fake_handle;

    CHECK_RC(weft_dl_lifecycle_create(&lc), WEFT_OK);
    CHECK(lc != NULL);
    if (!lc)
        return;
    g_unload_calls = 0;
    g_unload_last = NULL;
    CHECK_RC(weft_dl_lifecycle_set_unload_callback(lc, test_unload_cb, NULL),
             WEFT_OK);

    CHECK_RC(weft_dl_lifecycle_retain(lc, &fake_handle, 0, &created), WEFT_OK);
    CHECK(created == 1);
    CHECK_RC(weft_dl_lifecycle_refcount(lc, &fake_handle), 1);
    CHECK_RC(weft_dl_lifecycle_refcount(lc, &fake_handle + 1), -1);
    CHECK_RC(weft_dl_lifecycle_entry_count(lc), 1);
    CHECK_RC(weft_dl_lifecycle_live_count(lc), 1);
    CHECK(weft_dl_lifecycle_has_leaks(lc) == 1);

    created = -1;
    CHECK_RC(weft_dl_lifecycle_retain(lc, &fake_handle, 0, &created), WEFT_OK);
    CHECK(created == 0);
    CHECK_RC(weft_dl_lifecycle_refcount(lc, &fake_handle), 2);

    unload = -1;
    CHECK_RC(weft_dl_lifecycle_release(lc, &fake_handle, &unload), WEFT_OK);
    CHECK(unload == 0);
    CHECK_RC(weft_dl_lifecycle_refcount(lc, &fake_handle), 1);
    CHECK(g_unload_calls == 0);

    unload = -1;
    CHECK_RC(weft_dl_lifecycle_release(lc, &fake_handle, &unload), WEFT_OK);
    CHECK(unload == 1);
    CHECK_RC(weft_dl_lifecycle_refcount(lc, &fake_handle), -1);
    CHECK_RC(weft_dl_lifecycle_entry_count(lc), 0);
    CHECK_RC(weft_dl_lifecycle_live_count(lc), 0);
    CHECK(weft_dl_lifecycle_has_leaks(lc) == 0);
    CHECK(g_unload_calls == 1 && g_unload_last == &fake_handle);

    /* Double close / unknown handle fail explicitly and do not invoke cb. */
    unload = -1;
    CHECK_RC(weft_dl_lifecycle_release(lc, &fake_handle, &unload),
             WEFT_ERR_NOT_FOUND);
    CHECK(unload == 0);
    CHECK_RC(weft_dl_lifecycle_release(lc, NULL, NULL), WEFT_ERR_INVALID);
    CHECK_RC(weft_dl_lifecycle_retain(lc, NULL, 0, NULL), WEFT_ERR_INVALID);
    CHECK(g_unload_calls == 1);
    weft_dl_lifecycle_destroy(lc);
}

static void test_lifecycle_nodelete_and_flags(void)
{
    weft_dl_lifecycle *lc = NULL;
    int created = -1;
    int unload = -1;
    static char h1, h2;

    CHECK(weft_dl_lifecycle_flag_nodelete(RTLD_NOW) == 0);
    CHECK(weft_dl_lifecycle_flag_nodelete(RTLD_NOW | RTLD_NODELETE) == 1);
    CHECK(weft_dl_lifecycle_flag_noload(RTLD_NOW) == 0);
    CHECK(weft_dl_lifecycle_flag_noload(RTLD_NOW | RTLD_NOLOAD) == 1);
    CHECK(weft_dl_lifecycle_dlinfo_allowed(RTLD_DI_LINKMAP) == 1);
    CHECK(weft_dl_lifecycle_dlinfo_allowed(RTLD_DI_SERINFO) == 0);
    CHECK(weft_dl_lifecycle_dlinfo_allowed(0x7fff) == 0);

    CHECK_RC(weft_dl_lifecycle_create(&lc), WEFT_OK);
    if (!lc)
        return;
    g_unload_calls = 0;
    CHECK_RC(weft_dl_lifecycle_set_unload_callback(lc, test_unload_cb, NULL),
             WEFT_OK);

    CHECK_RC(weft_dl_lifecycle_retain(lc, &h1,
                                      RTLD_NOW | RTLD_NODELETE, &created),
             WEFT_OK);
    CHECK(created == 1);
    CHECK(weft_dl_lifecycle_is_nodelete(lc, &h1) == 1);
    unload = -1;
    CHECK_RC(weft_dl_lifecycle_release(lc, &h1, &unload), WEFT_OK);
    CHECK(unload == 0);
    CHECK_RC(weft_dl_lifecycle_refcount(lc, &h1), 0);
    CHECK_RC(weft_dl_lifecycle_live_count(lc), 0);
    CHECK_RC(weft_dl_lifecycle_entry_count(lc), 1);
    CHECK(g_unload_calls == 0);

    /* A retained nodelete library can be reopened (NOLOAD recycles it). */
    created = -1;
    CHECK_RC(weft_dl_lifecycle_retain(lc, &h1, RTLD_NOW, &created), WEFT_OK);
    CHECK(created == 0);
    CHECK(weft_dl_lifecycle_is_nodelete(lc, &h1) == 1);
    CHECK_RC(weft_dl_lifecycle_refcount(lc, &h1), 1);
    CHECK_RC(weft_dl_lifecycle_release(lc, &h1, &unload), WEFT_OK);
    CHECK(unload == 0);
    CHECK(g_unload_calls == 0);
    /* release of a retained count-0 nodelete entry is an error */
    CHECK_RC(weft_dl_lifecycle_release(lc, &h1, &unload),
             WEFT_ERR_NOT_FOUND);

    /* mark_nodelete on a normal handle */
    CHECK_RC(weft_dl_lifecycle_retain(lc, &h2, RTLD_NOW, &created), WEFT_OK);
    CHECK(weft_dl_lifecycle_is_nodelete(lc, &h2) == 0);
    CHECK_RC(weft_dl_lifecycle_mark_nodelete(lc, &h2), WEFT_OK);
    CHECK(weft_dl_lifecycle_is_nodelete(lc, &h2) == 1);
    CHECK_RC(weft_dl_lifecycle_release(lc, &h2, &unload), WEFT_OK);
    CHECK(unload == 0 && g_unload_calls == 0);
    CHECK_RC(weft_dl_lifecycle_mark_nodelete(lc, &h2), WEFT_OK);
    CHECK_RC(weft_dl_lifecycle_mark_nodelete(lc, (void *)0x1),
             WEFT_ERR_NOT_FOUND);

    /* dlinfo validation: active normal handle, whitelist, arg/handle errors */
    static char h3;
    CHECK_RC(weft_dl_lifecycle_retain(lc, &h3, 0, NULL), WEFT_OK);
    {
        int dummy = 0;
        CHECK_RC(weft_dl_lifecycle_validate_dlinfo(lc, &h3,
                                                   RTLD_DI_LINKMAP, &dummy),
                 WEFT_OK);
        CHECK_RC(weft_dl_lifecycle_validate_dlinfo(lc, &h3, 0x7fff, &dummy),
                 WEFT_ERR_UNSUPPORTED);
        CHECK_RC(weft_dl_lifecycle_validate_dlinfo(lc, &h3,
                                                   RTLD_DI_LINKMAP, NULL),
                 WEFT_ERR_INVALID);
        CHECK_RC(weft_dl_lifecycle_validate_dlinfo(lc, &h1,
                                                   RTLD_DI_LINKMAP, &dummy),
                 WEFT_ERR_NOT_FOUND);
        CHECK_RC(weft_dl_lifecycle_validate_dlinfo(lc, NULL,
                                                   RTLD_DI_LINKMAP, &dummy),
                 WEFT_ERR_INVALID);
    }
    CHECK_RC(weft_dl_lifecycle_release(lc, &h3, &unload), WEFT_OK);
    CHECK(unload == 1 && g_unload_calls == 1);
    weft_dl_lifecycle_destroy(lc);
}

#define LC_THREADS 8
typedef struct lc_thread_arg {
    weft_dl_lifecycle *lc;
    void *handle;
    pthread_barrier_t *bar;
    int errors;
} lc_thread_arg;

static void *lc_thread_run(void *p)
{
    lc_thread_arg *a = (lc_thread_arg *)p;
    if (weft_dl_lifecycle_retain(a->lc, a->handle, 0, NULL) != WEFT_OK)
        a->errors++;
    pthread_barrier_wait(a->bar);
    if (weft_dl_lifecycle_release(a->lc, a->handle, NULL) != WEFT_OK)
        a->errors++;
    return NULL;
}

static void test_lifecycle_threaded(void)
{
    weft_dl_lifecycle *lc = NULL;
    pthread_t tids[LC_THREADS];
    lc_thread_arg args[LC_THREADS];
    pthread_barrier_t bar;
    static char fake_handle;
    int errors = 0;

    CHECK_RC(weft_dl_lifecycle_create(&lc), WEFT_OK);
    if (!lc)
        return;
    g_unload_calls = 0;
    CHECK_RC(weft_dl_lifecycle_set_unload_callback(lc, test_unload_cb, NULL),
             WEFT_OK);
    pthread_barrier_init(&bar, NULL, LC_THREADS);
    for (int i = 0; i < LC_THREADS; ++i) {
        args[i].lc = lc;
        args[i].handle = &fake_handle;
        args[i].bar = &bar;
        args[i].errors = 0;
        pthread_create(&tids[i], NULL, lc_thread_run, &args[i]);
    }
    for (int i = 0; i < LC_THREADS; ++i) {
        pthread_join(tids[i], NULL);
        errors += args[i].errors;
    }
    pthread_barrier_destroy(&bar);
    CHECK(errors == 0);
    CHECK_RC(weft_dl_lifecycle_refcount(lc, &fake_handle), -1);
    CHECK_RC(weft_dl_lifecycle_entry_count(lc), 0);
    CHECK(g_unload_calls == 1 && g_unload_last == &fake_handle);
    weft_dl_lifecycle_destroy(lc);
}

/* ---------------- real engine integration ---------------- */

typedef int (*eng_init_fn)(const weft_engine_config *, weft_engine **);
typedef void (*eng_cleanup_fn)(weft_engine *);
typedef void *(*eng_dlopen_fn)(weft_engine *, const char *, int);
typedef void *(*eng_dlsym_fn)(weft_engine *, void *, const char *);
typedef int (*eng_dlclose_fn)(weft_engine *, void *);
typedef int (*eng_dlinfo_fn)(weft_engine *, void *, int, void *);
typedef const char *(*eng_dlerror_fn)(weft_engine *);
typedef int (*eng_call_fn)(weft_engine *, void *, weft_guest_regs *);

typedef struct engine_api {
    void *lib;
    eng_init_fn init;
    eng_cleanup_fn cleanup;
    eng_dlopen_fn dlopen;
    eng_dlsym_fn dlsym;
    eng_dlclose_fn dlclose;
    eng_dlinfo_fn dlinfo;
    eng_dlerror_fn dlerror;
    eng_call_fn call;
} engine_api;

static void *open_engine_lib(void)
{
    const char *envp = getenv("WEFT_ENGINE_PATH");
    const char *cands[5];
    int n = 0;
    void *lib = NULL;
    if (envp && envp[0])
        cands[n++] = envp;
    cands[n++] = "./libweft-engine.so";
    cands[n++] = "build/libweft-engine.so";
    cands[n++] = "libweft-engine.so";
    cands[n] = NULL;
    for (int i = 0; cands[i]; ++i) {
        lib = dlopen(cands[i], RTLD_NOW | RTLD_LOCAL);
        if (lib)
            break;
    }
    return lib;
}

static int load_engine_api(void *lib, engine_api *api)
{
    memset(api, 0, sizeof(*api));
    api->lib = lib;
    api->init = (eng_init_fn)dlsym(lib, "weft_engine_init");
    api->cleanup = (eng_cleanup_fn)dlsym(lib, "weft_engine_cleanup");
    api->dlopen = (eng_dlopen_fn)dlsym(lib, "weft_engine_dlopen");
    api->dlsym = (eng_dlsym_fn)dlsym(lib, "weft_engine_dlsym");
    api->dlclose = (eng_dlclose_fn)dlsym(lib, "weft_engine_dlclose");
    api->dlinfo = (eng_dlinfo_fn)dlsym(lib, "weft_engine_dlinfo");
    api->dlerror = (eng_dlerror_fn)dlsym(lib, "weft_engine_dlerror");
    api->call = (eng_call_fn)dlsym(lib, "weft_engine_call");
    return api->init && api->cleanup && api->dlopen && api->dlsym &&
           api->dlclose && api->dlinfo && api->dlerror && api->call;
}

static const char *const g_guest_src =
    "#define _GNU_SOURCE\n"
    "#include <fcntl.h>\n"
    "#include <stdlib.h>\n"
    "#include <unistd.h>\n"
    "static void mark(char c) {\n"
    "  const char *p = getenv(\"WEFT_DLCLOSE_MARKER\");\n"
    "  if (!p) return;\n"
    "  int fd = open(p, O_WRONLY | O_CREAT | O_APPEND, 0644);\n"
    "  if (fd >= 0) { ssize_t r = write(fd, &c, 1); (void)r; close(fd); }\n"
    "}\n"
    "extern int __cxa_atexit(void (*)(void *), void *, void *);\n"
    "static void atexit_cb(void *arg) { (void)arg; mark('X'); }\n"
    "__attribute__((constructor)) static void ctor(void) {\n"
    "  mark('C');\n"
    "  __cxa_atexit(atexit_cb, NULL, (void *)&atexit_cb);\n"
    "}\n"
    "__attribute__((destructor)) static void dtor(void) { mark('D'); }\n"
    "int guest_value(void) { return 42; }\n";

static int write_file(const char *path, const char *text)
{
    FILE *fp = fopen(path, "w");
    if (!fp)
        return -1;
    fputs(text, fp);
    fclose(fp);
    return 0;
}

static int read_marker(const char *path, char *buf, size_t cap)
{
    FILE *fp = fopen(path, "r");
    size_t n;
    if (!fp) {
        if (cap)
            buf[0] = '\0';
        return 0;
    }
    n = fread(buf, 1, cap - 1, fp);
    fclose(fp);
    buf[n] = '\0';
    return (int)n;
}

static int call_guest_value(const engine_api *api, weft_engine *e, void *fn,
                            int *out)
{
    weft_guest_regs r;
    memset(&r, 0, sizeof(r));
    r.rflags = 0x202;
    int rc = api->call(e, fn, &r);
    if (rc != WEFT_OK)
        return rc;
    *out = (int)r.rax;
    return WEFT_OK;
}

static void integration_engine_checks(const engine_api *api,
                                      const char *guest_so,
                                      const char *marker_path, int dynarec)
{
    weft_engine_config cfg;
    weft_engine *e = NULL;
    char buf[256];
    int rc, value = 0;
    struct link_map *lm = NULL;
    int dummy = 0;

    memset(&cfg, 0, sizeof(cfg));
    cfg.dynarec = dynarec;
    cfg.exit_policy = WEFT_EXIT_LINUX;
    rc = api->init(&cfg, &e);
    CHECK(rc == WEFT_OK && e != NULL);
    if (rc != WEFT_OK || !e)
        return;

    unlink(marker_path);
    setenv("WEFT_DLCLOSE_MARKER", marker_path, 1);

    /* NOLOAD on a not-yet-loaded library fails with dlerror. */
    {
        void *h0 = api->dlopen(e, guest_so, RTLD_NOW | RTLD_NOLOAD);
        CHECK(h0 == NULL);
        const char *err = api->dlerror(e);
        CHECK(err != NULL && err[0] != '\0');
    }

    /* Normal open -> dlinfo -> JIT call -> close unloads (fini/atexit). */
    void *h = api->dlopen(e, guest_so, RTLD_NOW);
    CHECK(h != NULL);
    if (!h) {
        fprintf(stderr, "  dlopen failed: %s\n", api->dlerror(e));
        api->cleanup(e);
        return;
    }
    void *fn = api->dlsym(e, h, "guest_value");
    CHECK(fn != NULL);
    CHECK(call_guest_value(api, e, fn, &value) == WEFT_OK && value == 42);
    read_marker(marker_path, buf, sizeof(buf));
    CHECK(strcmp(buf, "C") == 0);

    lm = NULL;
    rc = api->dlinfo(e, h, RTLD_DI_LINKMAP, &lm);
    CHECK(rc == WEFT_OK && lm != NULL);
    if (rc == WEFT_OK && lm)
        CHECK(lm->l_name != NULL && lm->l_name[0] != '\0');
    CHECK(api->dlinfo(e, h, RTLD_DI_SERINFO, &dummy) ==
          WEFT_ERR_UNSUPPORTED);
    CHECK(api->dlinfo(e, h, 0x7fff, &dummy) == WEFT_ERR_UNSUPPORTED);
    CHECK(api->dlinfo(e, (void *)(uintptr_t)0x12345, RTLD_DI_LINKMAP,
                      &lm) != WEFT_OK);

    rc = api->dlclose(e, h);
    CHECK(rc == WEFT_OK);
    read_marker(marker_path, buf, sizeof(buf));
    CHECK(strcmp(buf, "CXD") == 0);
    CHECK(api->dlclose(e, h) != WEFT_OK);
    CHECK(api->dlclose(e, (void *)(uintptr_t)0x12345) != WEFT_OK);

    /* Reload after unload: ctor runs again, symbol callable (JIT cleanup). */
    h = api->dlopen(e, guest_so, RTLD_NOW);
    CHECK(h != NULL);
    if (h) {
        fn = api->dlsym(e, h, "guest_value");
        CHECK(fn != NULL);
        CHECK(call_guest_value(api, e, fn, &value) == WEFT_OK && value == 42);
        read_marker(marker_path, buf, sizeof(buf));
        CHECK(strcmp(buf, "CXDC") == 0);
        CHECK(api->dlclose(e, h) == WEFT_OK);
        read_marker(marker_path, buf, sizeof(buf));
        CHECK(strcmp(buf, "CXDCXD") == 0);
    }

    /* Multiple handles: one close keeps it loaded; final close runs fini. */
    unlink(marker_path);
    {
        void *hr1 = api->dlopen(e, guest_so, RTLD_NOW);
        void *hr2 = api->dlopen(e, guest_so, RTLD_NOW);
        CHECK(hr1 != NULL && hr2 != NULL);
        if (hr1 && hr2) {
            fn = api->dlsym(e, hr1, "guest_value");
            CHECK(fn != NULL);
            CHECK(call_guest_value(api, e, fn, &value) == WEFT_OK &&
                  value == 42);
            CHECK(api->dlclose(e, hr1) == WEFT_OK);
            read_marker(marker_path, buf, sizeof(buf));
            CHECK(strcmp(buf, "C") == 0);
            fn = api->dlsym(e, hr2, "guest_value");
            CHECK(fn != NULL);
            CHECK(call_guest_value(api, e, fn, &value) == WEFT_OK &&
                  value == 42);
            CHECK(api->dlclose(e, hr2) == WEFT_OK);
            read_marker(marker_path, buf, sizeof(buf));
            CHECK(strcmp(buf, "CXD") == 0);
        }
    }

    /* RTLD_NODELETE: close keeps mapped, NOLOAD finds it repeatedly. */
    unlink(marker_path);
    h = api->dlopen(e, guest_so, RTLD_NOW | RTLD_NODELETE);
    CHECK(h != NULL);
    if (h) {
        fn = api->dlsym(e, h, "guest_value");
        CHECK(fn != NULL);
        CHECK(call_guest_value(api, e, fn, &value) == WEFT_OK && value == 42);
        CHECK(api->dlclose(e, h) == WEFT_OK);
        read_marker(marker_path, buf, sizeof(buf));
        CHECK(strcmp(buf, "C") == 0);
        void *h2 = api->dlopen(e, guest_so, RTLD_NOW | RTLD_NOLOAD);
        CHECK(h2 != NULL);
        if (h2) {
            fn = api->dlsym(e, h2, "guest_value");
            CHECK(fn != NULL);
            CHECK(call_guest_value(api, e, fn, &value) == WEFT_OK &&
                  value == 42);
            CHECK(api->dlclose(e, h2) == WEFT_OK);
            read_marker(marker_path, buf, sizeof(buf));
            CHECK(strcmp(buf, "C") == 0);
            void *h3 = api->dlopen(e, guest_so, RTLD_NOW | RTLD_NOLOAD);
            CHECK(h3 != NULL);
            if (h3) {
                fn = api->dlsym(e, h3, "guest_value");
                CHECK(fn != NULL);
                CHECK(api->dlclose(e, h3) == WEFT_OK);
            }
        }
    }

    api->cleanup(e);
}

static void test_real_engine_integration(void)
{
    void *lib = open_engine_lib();
    engine_api api;
    char dir[] = "/tmp/weft_dlclose_XXXXXX";
    char src_path[512], so_path[512], marker_path[512];
    char cmd[2048];

    if (system("command -v zig >/dev/null 2>&1") != 0) {
        printf("[SKIP] dlclose.engine: zig not available\n");
        return;
    }
    if (!lib) {
        printf("[SKIP] dlclose.engine: libweft-engine.so not available (%s)\n",
               dlerror());
        return;
    }
    if (!load_engine_api(lib, &api)) {
        fprintf(stderr, "FAIL dlclose.engine: missing engine API symbols\n");
        g_fail++;
        dlclose(lib);
        return;
    }
    if (!mkdtemp(dir)) {
        fprintf(stderr, "FAIL dlclose.engine: mkdtemp failed: %s\n",
                strerror(errno));
        g_fail++;
        dlclose(lib);
        return;
    }
    snprintf(src_path, sizeof(src_path), "%s/dlclose_guest.c", dir);
    snprintf(so_path, sizeof(so_path), "%s/libdlclose_guest.so", dir);
    snprintf(marker_path, sizeof(marker_path), "%s/marker", dir);
    if (write_file(src_path, g_guest_src) != 0) {
        fprintf(stderr, "FAIL dlclose.engine: write guest source failed\n");
        g_fail++;
        rmdir(dir);
        dlclose(lib);
        return;
    }
    snprintf(cmd, sizeof(cmd),
             "zig cc -target x86_64-linux-gnu -shared -fPIC -O2 -o '%s' '%s'",
             so_path, src_path);
    if (system(cmd) != 0) {
        fprintf(stderr, "FAIL dlclose.engine: zig guest compile failed\n");
        g_fail++;
        unlink(src_path);
        rmdir(dir);
        dlclose(lib);
        return;
    }

    integration_engine_checks(&api, so_path, marker_path, 0);
    integration_engine_checks(&api, so_path, marker_path, 1);

    unlink(marker_path);
    unlink(so_path);
    unlink(src_path);
    rmdir(dir);
    dlclose(lib);
}

int main(void)
{
    test_lifecycle_refcount_and_double_close();
    test_lifecycle_nodelete_and_flags();
    test_lifecycle_threaded();
    test_real_engine_integration();

    if (g_fail != 0) {
        fprintf(stderr, "dlclose tests: %d passed, %d failed\n", g_pass,
                g_fail);
        return 1;
    }
    printf("dlclose tests: %d passed, %d failed\n", g_pass, g_fail);
    return 0;
}
