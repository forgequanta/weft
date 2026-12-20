/* Unit + real-engine integration tests for dlclose/RTLD_NODELETE/dlinfo
 * lifecycle (tasks 3.2/5.3).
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
#include <limits.h>
#include <link.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "loader/dl_api.h"
#include "weft.h"
#include "weft_engine.h"

/* Task 3.2 red contract: complete strong mock engine so weft_load/weft_dlopen/
 * weft_dlsym_with_signature exercise the public loader + signature stub paths
 * without libweft-engine.so. */
static int g_dl_mock_engine_tok;
static int g_dl_mock_handle_a;
static int g_dl_mock_handle_b;
static atomic_int g_dl_mock_call_calls;

int weft_engine_init(const weft_engine_config *cfg, weft_engine **out)
{
    (void)cfg;
    if (out == NULL)
        return WEFT_ERR_INVALID;
    *out = (weft_engine *)(void *)&g_dl_mock_engine_tok;
    return WEFT_OK;
}
void weft_engine_cleanup(weft_engine *e) { (void)e; }
void *weft_engine_dlopen(weft_engine *e, const char *path, int mode)
{
    (void)e;
    (void)mode;
    if (path != NULL && strstr(path, "B") != NULL)
        return (void *)&g_dl_mock_handle_b;
    return (void *)&g_dl_mock_handle_a;
}
void *weft_engine_dlsym(weft_engine *e, void *handle, const char *name)
{
    uintptr_t v = (uintptr_t)handle;
    (void)e;
    if (name == NULL)
        name = "?";
    return (void *)(uintptr_t)(0x10000u + ((v & 0xFFFFu) << 8) +
                               (unsigned char)name[0]);
}
int weft_engine_dlclose(weft_engine *e, void *handle)
{
    (void)e;
    (void)handle;
    return WEFT_OK;
}
int weft_engine_dlinfo(weft_engine *e, void *handle, int req, void *arg)
{
    (void)e;
    (void)handle;
    (void)req;
    (void)arg;
    return WEFT_OK;
}
const char *weft_engine_dlerror(weft_engine *e)
{
    (void)e;
    return "mock dlclose engine error";
}
int weft_engine_call(weft_engine *e, void *entry, weft_guest_regs *regs)
{
    (void)e;
    (void)entry;
    atomic_fetch_add(&g_dl_mock_call_calls, 1);
    if (regs)
        regs->rax = 123;
    return WEFT_OK;
}
void *weft_engine_make_callback_bridge(weft_engine *e, const void *host_entry,
                                       const char *signature, uint32_t token)
{
    (void)e;
    (void)host_entry;
    (void)signature;
    (void)token;
    return (void *)&g_dl_mock_engine_tok;
}
int weft_engine_set_symbol_resolver(weft_engine *e, void *fn, void *user)
{
    (void)e;
    (void)fn;
    (void)user;
    return WEFT_OK;
}
int weft_engine_handle_signal(weft_engine *e, int sig, siginfo_t *info,
                              ucontext_t *uc)
{
    (void)e;
    (void)sig;
    (void)info;
    (void)uc;
    return WEFT_SIGNAL_UNHANDLED;
}
int weft_engine_set_callback_dispatcher(
    weft_engine *e, weft_engine_callback_dispatch_fn fn, void *user)
{
    (void)e;
    (void)fn;
    (void)user;
    return WEFT_OK;
}
int weft_engine_invalidate_callback_bridge(weft_engine *e,
                                           const void *host_entry,
                                           const char *signature)
{
    (void)e;
    (void)host_entry;
    (void)signature;
    return WEFT_OK;
}

static int g_pass = 0;
static int g_fail = 0;
static int g_skipped = 0;

#ifndef WEFT_TEST_SKIP_RETURN_CODE
#define WEFT_TEST_SKIP_RETURN_CODE 77
#endif

static int test_force_no_engine(void)
{
    const char *v = getenv("WEFT_FORCE_NO_ENGINE");
    return v != NULL && v[0] != '\0' && strcmp(v, "0") != 0;
}

static int test_force_no_zig(void)
{
    const char *v = getenv("WEFT_FORCE_NO_ZIG");
    return v != NULL && v[0] != '\0' && strcmp(v, "0") != 0;
}

static int test_zig_available(void)
{
    if (test_force_no_zig())
        return 0;
    return system("command -v zig >/dev/null 2>&1") == 0;
}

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

/* ---------------- task 3.2 red: precise stub invalidation ---------------- */

static void test_dlclose_precise_stub_invalidation_3_2(void)
{
    weft_ctx *w = weft_load(NULL);
    void *hA, *hB, *hA2;
    void *stubA;
    int rc;
    int before;

    CHECK(w != NULL);
    if (w == NULL)
        return;
    hA = weft_dlopen(w, "/mock/A.so", RTLD_NOW);
    hB = weft_dlopen(w, "/mock/B.so", RTLD_NOW);
    CHECK(hA != NULL && hB != NULL && hA != hB);
    if (hA == NULL || hB == NULL) {
        weft_unload(w);
        return;
    }
    stubA = weft_dlsym_with_signature(w, hA, "symA", "iFi");
    CHECK(stubA != NULL);
    if (stubA == NULL) {
        weft_unload(w);
        return;
    }
    CHECK(((int (*)(int))stubA)(7) == 123);

    /* Closing unrelated library B must not invalidate library A's stub. */
    CHECK_RC(weft_dlclose(w, hB), WEFT_OK);
    before = atomic_load(&g_dl_mock_call_calls);
    rc = ((int (*)(int))stubA)(7);
    CHECK(rc == 123);
    if (rc != 123)
        fprintf(stderr,
                "RED 3.2 LIF-07: closing library B invalidated library A's "
                "method stub (got %d, expected 123)\n",
                rc);
    CHECK(atomic_load(&g_dl_mock_call_calls) == before + 1);

    /* Closing one non-final reference of A must keep A's stub alive. */
    hA2 = weft_dlopen(w, "/mock/A.so", RTLD_NOW);
    CHECK(hA2 == hA);
    CHECK_RC(weft_dlclose(w, hA), WEFT_OK);
    before = atomic_load(&g_dl_mock_call_calls);
    rc = ((int (*)(int))stubA)(7);
    CHECK(rc == 123);
    if (rc != 123)
        fprintf(stderr,
                "RED 3.2 LIF-07: non-final dlclose of A invalidated A's stub "
                "(got %d, expected 123)\n",
                rc);
    CHECK(atomic_load(&g_dl_mock_call_calls) == before + 1);

    /* Final close of A must invalidate A's stub safely, without entering the
     * engine call hook. */
    CHECK_RC(weft_dlclose(w, hA2), WEFT_OK);
    before = atomic_load(&g_dl_mock_call_calls);
    rc = ((int (*)(int))stubA)(7);
    CHECK(rc == 0);
    CHECK(atomic_load(&g_dl_mock_call_calls) == before);

    /* After entire context unload, stale stub remains safe-fail. */
    CHECK_RC(weft_unload(w), WEFT_OK);
    before = atomic_load(&g_dl_mock_call_calls);
    rc = ((int (*)(int))stubA)(7);
    CHECK(rc == 0);
    CHECK(atomic_load(&g_dl_mock_call_calls) == before);
}

/* ---------------- task 3.2 red: unload with live stub / dl_api ops pin --- */

static uint64_t dl_mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static void dl_sleep_ms(int ms)
{
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}

static int dl_run_child_probe(const char *name, int (*fn)(void))
{
    pid_t pid = fork();
    int status = 0;
    uint64_t deadline;
    int timed_out = 0;

    if (pid < 0) {
        fprintf(stderr, "FAIL child probe %s: fork failed\n", name);
        return 0;
    }
    if (pid == 0) {
        int rc;
        (void)setpgid(0, 0);
        alarm(20);
        rc = fn();
        _exit(rc);
    }
    (void)setpgid(pid, pid);
    deadline = dl_mono_ms() + 15000;
    for (;;) {
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid)
            break;
        if (r < 0) {
            fprintf(stderr, "FAIL child probe %s: waitpid failed\n", name);
            return 0;
        }
        if (dl_mono_ms() >= deadline) {
            timed_out = 1;
            (void)kill(-pid, SIGKILL);
            (void)kill(pid, SIGKILL);
            (void)waitpid(pid, &status, 0);
            break;
        }
        dl_sleep_ms(1);
    }
    (void)kill(-pid, SIGKILL);
    if (timed_out) {
        fprintf(stderr, "FAIL child probe %s: timed out\n", name);
        return 0;
    }
    if (WIFEXITED(status)) {
        if (WEXITSTATUS(status) != 0) {
            fprintf(stderr, "FAIL child probe %s: exit=%d\n", name,
                    WEXITSTATUS(status));
            return 0;
        }
        return 1;
    }
    if (WIFSIGNALED(status))
        fprintf(stderr, "FAIL child probe %s: signal=%d\n", name,
                WTERMSIG(status));
    else
        fprintf(stderr, "FAIL child probe %s: abnormal status=%d\n", name,
                status);
    return 0;
}

/* LIF-07/LIF-13: a valid stub created from an opened library, with no
 * prior dlclose, must safe-fail after weft_unload and must not enter the
 * engine call hook / unloaded code. */
static int unload_live_stub_child(void)
{
    weft_ctx *w = weft_load(NULL);
    void *h;
    void *stub;
    int rc;
    int before;

    if (w == NULL)
        return 10;
    h = weft_dlopen(w, "/mock/A.so", RTLD_NOW);
    if (h == NULL) {
        weft_unload(w);
        return 11;
    }
    stub = weft_dlsym_with_signature(w, h, "live_sym", "iFi");
    if (stub == NULL) {
        weft_unload(w);
        return 12;
    }
    rc = ((int (*)(int))stub)(7);
    if (rc != 123) {
        weft_unload(w);
        return 13;
    }
    before = atomic_load(&g_dl_mock_call_calls);
    if (weft_unload(w) != WEFT_OK)
        return 14;
    rc = ((int (*)(int))stub)(7);
    if (rc != 0) {
        fprintf(stderr,
                "RED 3.2 LIF-13: stub remained callable after weft_unload "
                "(got %d, expected safe 0)\n",
                rc);
        return 15;
    }
    if (atomic_load(&g_dl_mock_call_calls) != before) {
        fprintf(stderr,
                "RED 3.2 LIF-13: stale stub entered engine call hook after "
                "weft_unload\n");
        return 16;
    }
    return 0;
}

/* LIF-17: direct dl_api ops lifecycle, independent from signature ops. */
#define DL_PIN_MAGIC 0x51A7C0DE

typedef struct dl_pin_user {
    int magic;
    int pad[7];
} dl_pin_user;

static atomic_int g_dl_pin_entered;
static atomic_int g_dl_pin_freed;
static atomic_int g_dl_pin_ok;

static void dl_pin_hook_common(void *user)
{
    dl_pin_user *u = (dl_pin_user *)user;
    uint64_t deadline;

    atomic_store_explicit(&g_dl_pin_entered, 1, memory_order_release);
    deadline = dl_mono_ms() + 200;
    while (!atomic_load_explicit(&g_dl_pin_freed, memory_order_acquire) &&
           dl_mono_ms() < deadline)
        dl_sleep_ms(1);
    if (u != NULL && u->magic == DL_PIN_MAGIC)
        atomic_store_explicit(&g_dl_pin_ok, 1, memory_order_release);
}

static int dl_pin_dlsym_hook(const weft_ctx *ctx, void *handle,
                             const char *symbol, void **out, void *user)
{
    (void)ctx;
    (void)handle;
    (void)symbol;
    if (out)
        *out = NULL;
    dl_pin_hook_common(user);
    return WEFT_ERR_NOT_FOUND;
}

static int dl_pin_dlinfo_hook(const weft_ctx *ctx, void *handle, int request,
                              void *arg, void *user)
{
    (void)ctx;
    (void)handle;
    (void)request;
    (void)arg;
    dl_pin_hook_common(user);
    return WEFT_OK;
}

typedef struct dl_pin_clear_arg {
    dl_pin_user *u;
} dl_pin_clear_arg;

static void *dl_pin_clear_thread(void *opaque)
{
    dl_pin_clear_arg *a = (dl_pin_clear_arg *)opaque;
    size_t i;

    while (!atomic_load_explicit(&g_dl_pin_entered, memory_order_acquire))
        dl_sleep_ms(1);
    /* Contract chosen for 3.4: clear_ops/error_destroy quiesce (wait for)
     * in-flight hooks that already copied ops before returning, so the caller
     * may safely release ops.user after these calls return. A blocking
     * implementation is handled by the hook's bounded 200ms wait above. */
    (void)weft_dlapi_clear_ops(NULL);
    weft_dlapi_error_destroy(NULL);
    memset(a->u, 0, sizeof(*a->u));
    free(a->u);
    for (i = 16; i <= 256; i += 16) {
        void *p = malloc(i);
        if (p != NULL)
            memset(p, 0x41, i);
    }
    atomic_store_explicit(&g_dl_pin_freed, 1, memory_order_release);
    return NULL;
}

static int dl_api_ops_pin_child(void)
{
    int mode;

    for (mode = 0; mode < 2; mode++) {
        dl_pin_user *u = (dl_pin_user *)calloc(1, sizeof(*u));
        weft_dlapi_ops ops;
        dl_pin_clear_arg ca;
        pthread_t th;
        void *handle = (void *)(uintptr_t)(0x12340 + mode);

        if (u == NULL)
            return 20;
        u->magic = DL_PIN_MAGIC;
        memset(&ops, 0, sizeof(ops));
        if (mode == 0)
            ops.dlsym = (weft_dlapi_dlsym_fn)dl_pin_dlsym_hook;
        else
            ops.dlinfo = dl_pin_dlinfo_hook;
        ops.user = u;
        if (weft_dlapi_set_ops(NULL, &ops) != WEFT_OK) {
            free(u);
            return 21;
        }
        if (weft_dlapi_register_handle(NULL, handle) != WEFT_OK) {
            free(u);
            return 22;
        }
        atomic_store(&g_dl_pin_entered, 0);
        atomic_store(&g_dl_pin_freed, 0);
        atomic_store(&g_dl_pin_ok, 0);
        ca.u = u;
        if (pthread_create(&th, NULL, dl_pin_clear_thread, &ca) != 0) {
            free(u);
            return 23;
        }
        if (mode == 0) {
            (void)weft_dlapi_dlsym(NULL, handle, "pinned_sym");
        } else {
            void *lm = NULL;
            (void)weft_dlapi_dlinfo(NULL, handle, RTLD_DI_LINKMAP, &lm);
        }
        pthread_join(th, NULL);
        if (atomic_load(&g_dl_pin_ok) != 1) {
            fprintf(stderr,
                    "RED 3.2 LIF-17: dl_api ops.user freed/changed while %s "
                    "hook in flight (no ops/user pin)\n",
                    mode == 0 ? "dlsym" : "dlinfo");
            return 24;
        }
        weft_dlapi_error_destroy(NULL);
    }
    /* Regression: a configured node with only one hook must release the
     * active_ops pin taken by copy_ops when the missing hook path returns;
     * otherwise clear_ops/error_destroy would block forever. */
    {
        weft_dlapi_ops ops;
        void *hp = (void *)(uintptr_t)0x12399;
        void *lm = NULL;
        weft_dlapi_set_ops(NULL, NULL);
        weft_dlapi_error_destroy(NULL);
        memset(&ops, 0, sizeof(ops));
        ops.dlinfo = dl_pin_dlinfo_hook;
        ops.user = (void *)(uintptr_t)0x1;
        if (weft_dlapi_set_ops(NULL, &ops) != WEFT_OK ||
            weft_dlapi_register_handle(NULL, hp) != WEFT_OK)
            return 25;
        if (weft_dlapi_dlsym(NULL, hp, "missing_hook") != NULL)
            return 26;
        if (weft_dlapi_clear_ops(NULL) != WEFT_OK)
            return 27;
        weft_dlapi_error_destroy(NULL);

        memset(&ops, 0, sizeof(ops));
        ops.dlsym = (weft_dlapi_dlsym_fn)dl_pin_dlsym_hook;
        ops.user = (void *)(uintptr_t)0x2;
        if (weft_dlapi_set_ops(NULL, &ops) != WEFT_OK ||
            weft_dlapi_register_handle(NULL, hp) != WEFT_OK)
            return 28;
        if (weft_dlapi_dlinfo(NULL, hp, RTLD_DI_LINKMAP, &lm) == WEFT_OK)
            return 29;
        if (weft_dlapi_clear_ops(NULL) != WEFT_OK)
            return 30;
        weft_dlapi_error_destroy(NULL);
    }
    return 0;
}

static void test_lif17_and_unload_stub_3_2(void)
{
    CHECK(dl_run_child_probe("unload_live_stub", unload_live_stub_child));
    CHECK(dl_run_child_probe("dl_api_ops_pin", dl_api_ops_pin_child));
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
    cfg.struct_size = sizeof(cfg);
    cfg.abi_version = WEFT_ABI_VERSION;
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
    void *lib = NULL;
    engine_api api;
    char dir[PATH_MAX];
    const char *tmp_base = getenv("TMPDIR");
    char src_path[512], so_path[512], marker_path[512];
    char cmd[2048];
    int missing = 0;

    if (test_force_no_engine()) {
        printf("[SKIP] dlclose.engine: WEFT_FORCE_NO_ENGINE is set; engine "
               "integration not run\n");
        missing = 1;
    } else {
        lib = open_engine_lib();
        if (!lib) {
            printf("[SKIP] dlclose.engine: libweft-engine.so not available "
                   "(%s)\n", dlerror());
            missing = 1;
        }
    }
    if (!test_zig_available()) {
        printf("[SKIP] dlclose.engine: zig not available (set "
               "WEFT_FORCE_NO_ZIG to force)\n");
        missing = 1;
    }
    if (missing) {
        g_skipped++;
        if (lib)
            dlclose(lib);
        return;
    }
    if (!load_engine_api(lib, &api)) {
        fprintf(stderr, "FAIL dlclose.engine: missing engine API symbols\n");
        g_fail++;
        dlclose(lib);
        return;
    }
    if (tmp_base == NULL || tmp_base[0] == '\0')
        tmp_base = "/tmp";
    if (snprintf(dir, sizeof(dir), "%s/weft_dlclose_XXXXXX", tmp_base) >=
            (int)sizeof(dir) ||
        !mkdtemp(dir)) {
        fprintf(stderr, "FAIL dlclose.engine: mkdtemp failed under %s: %s\n",
                tmp_base, strerror(errno));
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
    test_dlclose_precise_stub_invalidation_3_2();
    test_lif17_and_unload_stub_3_2();
    test_real_engine_integration();

    if (g_fail != 0) {
        fprintf(stderr, "dlclose tests: %d passed, %d failed, %d skipped\n",
                g_pass, g_fail, g_skipped);
        return 1;
    }
    printf("dlclose tests: %d passed, %d failed, %d skipped\n", g_pass,
           g_fail, g_skipped);
    return g_skipped > 0 ? WEFT_TEST_SKIP_RETURN_CODE : 0;
}
