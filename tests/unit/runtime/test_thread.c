/* Unit + real-engine integration tests for runtime thread/stack policy and
 * guest stack configuration (task 6.2b, TDD).
 *
 * Pure tests cover src/runtime/thread.c: guest_stack_size validation/defaults,
 * page alignment, guard-page layout/range, thread-local nesting depth/error
 * isolation and policy concurrency.
 *
 * Integration tests dlopen build/libweft-engine.so and use a zig-compiled
 * x86_64 guest fixture to verify configured 1MiB/8MiB guest stacks actually
 * constrain deep recursion on the main thread and lazily-created host thread
 * emulators, under interpreter and dynarec, plus concurrent/pool calls and
 * per-thread guest TLS.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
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
#include <unistd.h>

#include "runtime/thread.h"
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

/* ---------------- pure stack policy tests ---------------- */

static void test_stack_size_policy(void)
{
    char err[256];
    size_t eff = 0, guard = 0, total = 0;

    err[0] = '\0';
    CHECK_RC(weft_thread_validate_stack_size(0, err, sizeof(err)), WEFT_OK);
    CHECK(err[0] == '\0');
    CHECK_RC(weft_thread_validate_stack_size(WEFT_THREAD_STACK_MIN_SIZE, err,
                                             sizeof(err)),
             WEFT_OK);
    CHECK_RC(weft_thread_validate_stack_size(WEFT_THREAD_STACK_MAX_SIZE, err,
                                             sizeof(err)),
             WEFT_OK);
    err[0] = '\0';
    CHECK_RC(weft_thread_validate_stack_size(
                 WEFT_THREAD_STACK_MIN_SIZE - 1, err, sizeof(err)),
             WEFT_ERR_INVALID);
    CHECK(err[0] != '\0' && strstr(err, "stack") != NULL);
    err[0] = '\0';
    CHECK_RC(weft_thread_validate_stack_size(
                 WEFT_THREAD_STACK_MAX_SIZE + 1, err, sizeof(err)),
             WEFT_ERR_INVALID);
    CHECK(err[0] != '\0');

    CHECK_RC(weft_thread_effective_stack_size(0, 4096, &eff), WEFT_OK);
    CHECK(eff == WEFT_THREAD_STACK_DEFAULT_SIZE);
    CHECK_RC(weft_thread_effective_stack_size(1024 * 1024, 4096, &eff),
             WEFT_OK);
    CHECK(eff == 1024 * 1024);
    CHECK_RC(weft_thread_effective_stack_size(65537, 4096, &eff), WEFT_OK);
    CHECK(eff == ((65537u + 4095u) & ~(size_t)4095u));
    CHECK_RC(weft_thread_effective_stack_size(1024 * 1024, 16384, &eff),
             WEFT_OK);
    CHECK(eff == 1024 * 1024);
    CHECK_RC(weft_thread_effective_stack_size(64 * 1024, 16384, &eff),
             WEFT_OK);
    CHECK(eff == 64 * 1024);
    CHECK_RC(weft_thread_effective_stack_size(1024 * 1024, 0, &eff),
             WEFT_ERR_INVALID);
    CHECK_RC(weft_thread_effective_stack_size(1024 * 1024, 3000, &eff),
             WEFT_ERR_INVALID);
    CHECK_RC(weft_thread_effective_stack_size(1024 * 1024, 4096, NULL),
             WEFT_ERR_INVALID);
    CHECK_RC(weft_thread_effective_stack_size(WEFT_THREAD_STACK_MAX_SIZE,
                                              4096, &eff),
             WEFT_OK);

    CHECK_RC(weft_thread_stack_map_layout(1024 * 1024, 4096, &guard, &total),
             WEFT_OK);
    CHECK(guard == 4096 && total == 1024 * 1024 + 4096);
    CHECK_RC(weft_thread_stack_map_layout(0, 4096, &guard, &total),
             WEFT_ERR_INVALID);
    CHECK_RC(weft_thread_stack_map_layout(1024 * 1024, 0, &guard, &total),
             WEFT_ERR_INVALID);
    CHECK_RC(weft_thread_stack_map_layout(1024 * 1024, 4096, NULL, &total),
             WEFT_OK);
    CHECK(total == 1024 * 1024 + 4096);
    CHECK_RC(weft_thread_stack_map_layout(SIZE_MAX - 1, 4096, &guard, &total),
             WEFT_ERR_INVALID);
}

static void test_policy_lifecycle_and_range(void)
{
    weft_thread_policy p;
    char err[256];
    size_t guard = 0, total = 0;
    uintptr_t base = 0x10000000u;

    memset(&p, 0, sizeof(p));
    err[0] = '\0';
    CHECK_RC(weft_thread_policy_init(&p, 1024 * 1024, 4096, 8, err, sizeof(err)),
             WEFT_OK);
    CHECK(p.initialized == 1);
    CHECK(p.guest_stack_size == 1024 * 1024);
    CHECK(p.page_size == 4096);
    CHECK(p.guard_size == 4096);
    CHECK(p.map_size == 1024 * 1024 + 4096);
    CHECK(p.max_nesting_depth == 8);
    CHECK_RC(weft_thread_policy_stack_layout(&p, &guard, &total), WEFT_OK);
    CHECK(guard == p.guard_size && total == p.map_size);
    CHECK(weft_thread_policy_stack_address_usable(
              &p, base, base + p.guard_size) == 1);
    CHECK(weft_thread_policy_stack_address_usable(
              &p, base, base + p.guard_size + p.guest_stack_size - 1) == 1);
    CHECK(weft_thread_policy_stack_address_usable(&p, base, base) == 0);
    CHECK(weft_thread_policy_stack_address_usable(
              &p, base, base + p.guard_size - 1) == 0);
    CHECK(weft_thread_policy_stack_address_usable(&p, base,
                                                  base + p.map_size) == 0);
    CHECK(weft_thread_policy_stack_address_usable(&p, base,
                                                  base + p.map_size + 1) == 0);
    CHECK(weft_thread_policy_stack_address_usable(NULL, base, base + 8192) == 0);
    CHECK_RC(weft_thread_policy_stack_layout(NULL, &guard, &total),
             WEFT_ERR_INVALID);

    /* Invalid init parameters reject without leaving partial state. */
    memset(&p, 0, sizeof(p));
    CHECK_RC(weft_thread_policy_init(&p, 1024, 4096, 8, err, sizeof(err)),
             WEFT_ERR_INVALID);
    CHECK(p.initialized == 0);
    CHECK_RC(weft_thread_policy_init(&p, 1024 * 1024, 4096, 0, err,
                                     sizeof(err)),
             WEFT_ERR_INVALID);
    CHECK_RC(weft_thread_policy_init(&p, 1024 * 1024, 4096,
                                     WEFT_THREAD_MAX_NESTING_DEPTH + 1, err,
                                     sizeof(err)),
             WEFT_ERR_INVALID);
    CHECK_RC(weft_thread_policy_init(NULL, 1024 * 1024, 4096, 8, err,
                                     sizeof(err)),
             WEFT_ERR_INVALID);
    CHECK_RC(weft_thread_policy_init(&p, 0, 16384, 64, err, sizeof(err)),
             WEFT_OK);
    CHECK(p.guest_stack_size == WEFT_THREAD_STACK_DEFAULT_SIZE);
    CHECK(p.map_size == WEFT_THREAD_STACK_DEFAULT_SIZE + 16384);
    weft_thread_policy_reset(&p);
    CHECK(p.initialized == 0);
    CHECK(p.guest_stack_size == 0);
    weft_thread_policy_reset(NULL); /* idempotent */
}

/* ---------------- pure nested depth guard tests ---------------- */

static void test_nesting_basic(void)
{
    weft_thread_nesting_reset();
    CHECK(weft_thread_nesting_limit() == WEFT_THREAD_MAX_NESTING_DEPTH);
    CHECK(weft_thread_nesting_depth() == 0);
    CHECK(weft_thread_nesting_error()[0] == '\0');
    CHECK_RC(weft_thread_nesting_leave(), WEFT_ERR_INVALID);
    CHECK(strstr(weft_thread_nesting_error(), "underflow") != NULL);
    CHECK_RC(weft_thread_nesting_enter(), WEFT_OK);
    CHECK(weft_thread_nesting_depth() == 1);
    CHECK(weft_thread_nesting_error()[0] == '\0');
    CHECK_RC(weft_thread_nesting_enter(), WEFT_OK);
    CHECK(weft_thread_nesting_depth() == 2);
    CHECK_RC(weft_thread_nesting_leave(), WEFT_OK);
    CHECK(weft_thread_nesting_depth() == 1);
    CHECK_RC(weft_thread_nesting_leave(), WEFT_OK);
    CHECK(weft_thread_nesting_depth() == 0);

    CHECK_RC(weft_thread_nesting_set_limit(0), WEFT_ERR_INVALID);
    CHECK_RC(weft_thread_nesting_set_limit(WEFT_THREAD_MAX_NESTING_DEPTH + 1),
             WEFT_ERR_INVALID);
    CHECK_RC(weft_thread_nesting_set_limit(3), WEFT_OK);
    CHECK(weft_thread_nesting_limit() == 3);
    CHECK_RC(weft_thread_nesting_enter(), WEFT_OK);
    CHECK_RC(weft_thread_nesting_enter(), WEFT_OK);
    CHECK_RC(weft_thread_nesting_enter(), WEFT_OK);
    CHECK_RC(weft_thread_nesting_enter(), WEFT_ERR_BUSY);
    CHECK(weft_thread_nesting_depth() == 3);
    CHECK(strstr(weft_thread_nesting_error(), "depth") != NULL ||
          strstr(weft_thread_nesting_error(), "nest") != NULL);
    weft_thread_nesting_clear_error();
    CHECK(weft_thread_nesting_error()[0] == '\0');
    CHECK_RC(weft_thread_nesting_leave(), WEFT_OK);
    CHECK_RC(weft_thread_nesting_enter(), WEFT_OK);
    weft_thread_nesting_reset();
    CHECK(weft_thread_nesting_depth() == 0);
    CHECK(weft_thread_nesting_limit() == WEFT_THREAD_MAX_NESTING_DEPTH);
}

#define NEST_THREADS 6
typedef struct nest_arg {
    int tid;
    pthread_barrier_t *bar;
    int errors;
} nest_arg;

static void *nest_worker(void *p)
{
    nest_arg *a = (nest_arg *)p;
    size_t lim = (size_t)(2 + (a->tid % 3));
    if (weft_thread_nesting_limit() != WEFT_THREAD_MAX_NESTING_DEPTH)
        a->errors++;
    if (weft_thread_nesting_depth() != 0)
        a->errors++;
    if (weft_thread_nesting_set_limit(lim) != WEFT_OK)
        a->errors++;
    for (size_t i = 0; i < lim; ++i) {
        if (weft_thread_nesting_enter() != WEFT_OK)
            a->errors++;
        if (weft_thread_nesting_depth() != i + 1)
            a->errors++;
    }
    if (weft_thread_nesting_enter() != WEFT_ERR_BUSY)
        a->errors++;
    if (weft_thread_nesting_error()[0] == '\0')
        a->errors++;
    pthread_barrier_wait(a->bar);
    /* Another thread's operations must not change this thread's state. */
    if (weft_thread_nesting_depth() != lim)
        a->errors++;
    for (size_t i = 0; i < lim; ++i) {
        if (weft_thread_nesting_leave() != WEFT_OK)
            a->errors++;
    }
    if (weft_thread_nesting_depth() != 0)
        a->errors++;
    pthread_barrier_wait(a->bar);
    weft_thread_nesting_reset();
    return NULL;
}

static void test_nesting_thread_isolation(void)
{
    pthread_t tids[NEST_THREADS];
    nest_arg args[NEST_THREADS];
    pthread_barrier_t bar;
    int errors = 0;

    weft_thread_nesting_reset();
    CHECK_RC(weft_thread_nesting_set_limit(4), WEFT_OK);
    CHECK_RC(weft_thread_nesting_enter(), WEFT_OK);
    CHECK_RC(weft_thread_nesting_enter(), WEFT_OK);
    pthread_barrier_init(&bar, NULL, NEST_THREADS);
    for (int i = 0; i < NEST_THREADS; ++i) {
        args[i].tid = i;
        args[i].bar = &bar;
        args[i].errors = 0;
        pthread_create(&tids[i], NULL, nest_worker, &args[i]);
    }
    for (int i = 0; i < NEST_THREADS; ++i) {
        pthread_join(tids[i], NULL);
        errors += args[i].errors;
    }
    pthread_barrier_destroy(&bar);
    CHECK(errors == 0);
    /* Main thread's depth/limit are unaffected by workers. */
    CHECK(weft_thread_nesting_depth() == 2);
    CHECK(weft_thread_nesting_limit() == 4);
    weft_thread_nesting_reset();
}

/* ---------------- real engine integration ---------------- */

typedef int (*eng_init_fn)(const weft_engine_config *, weft_engine **);
typedef void (*eng_cleanup_fn)(weft_engine *);
typedef void *(*eng_dlopen_fn)(weft_engine *, const char *, int);
typedef void *(*eng_dlsym_fn)(weft_engine *, void *, const char *);
typedef int (*eng_dlclose_fn)(weft_engine *, void *);
typedef const char *(*eng_dlerror_fn)(weft_engine *);
typedef int (*eng_call_fn)(weft_engine *, void *, weft_guest_regs *);

typedef struct engine_api {
    void *lib;
    eng_init_fn init;
    eng_cleanup_fn cleanup;
    eng_dlopen_fn dlopen;
    eng_dlsym_fn dlsym;
    eng_dlclose_fn dlclose;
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
    api->dlerror = (eng_dlerror_fn)dlsym(lib, "weft_engine_dlerror");
    api->call = (eng_call_fn)dlsym(lib, "weft_engine_call");
    return api->init && api->cleanup && api->dlopen && api->dlsym &&
           api->dlclose && api->dlerror && api->call;
}

static const char *const g_guest_src =
    "#include <stdint.h>\n"
    "static __thread long g_tls;\n"
    "int test_thread_add(int a, int b) { return a + b; }\n"
    "long test_tls_set(long v) { long old = g_tls; g_tls = v; return old; }\n"
    "long test_tls_get(void) { return g_tls; }\n"
    "__attribute__((noinline)) static int rec(int depth) {\n"
    "  volatile unsigned char buf[8192];\n"
    "  for (int i = 0; i < 8192; i++) buf[i] = (unsigned char)(depth + i);\n"
    "  buf[0] = (unsigned char)depth;\n"
    "  buf[8191] = (unsigned char)(depth ^ 0xa5);\n"
    "  if (depth <= 0) return (int)buf[0] + (int)buf[8191];\n"
    "  int sub = rec(depth - 1);\n"
    "  return sub + (int)(buf[0] ^ buf[8191]);\n"
    "}\n"
    "int test_stack_depth(int depth) {\n"
    "  if (depth < 0 || depth > 1024) return -1;\n"
    "  return rec(depth);\n"
    "}\n";

static int write_file(const char *path, const char *text)
{
    FILE *fp = fopen(path, "w");
    if (!fp)
        return -1;
    fputs(text, fp);
    fclose(fp);
    return 0;
}

static int call_guest_i(const engine_api *api, weft_engine *e, void *fn,
                        int arg, int *out)
{
    weft_guest_regs r;
    memset(&r, 0, sizeof(r));
    r.rdi = (uint64_t)(int64_t)arg;
    r.rflags = 0x202;
    int rc = api->call(e, fn, &r);
    if (rc != WEFT_OK)
        return rc;
    if (out)
        *out = (int)r.rax;
    return WEFT_OK;
}

static int call_guest_ii(const engine_api *api, weft_engine *e, void *fn,
                         int a, int b, int *out)
{
    weft_guest_regs r;
    memset(&r, 0, sizeof(r));
    r.rdi = (uint64_t)(int64_t)a;
    r.rsi = (uint64_t)(int64_t)b;
    r.rflags = 0x202;
    int rc = api->call(e, fn, &r);
    if (rc != WEFT_OK)
        return rc;
    if (out)
        *out = (int)r.rax;
    return WEFT_OK;
}

typedef struct probe_ctx {
    const engine_api *api;
    weft_engine *e;
    void *fn;
    int depth;
    int ok;
} probe_ctx;

static void *probe_thread(void *p)
{
    probe_ctx *ctx = (probe_ctx *)p;
    int out = 0;
    ctx->ok = (call_guest_i(ctx->api, ctx->e, ctx->fn, ctx->depth, &out) ==
                   WEFT_OK &&
               out >= 0);
    return NULL;
}

/* mode: 0 = main thread direct; 1 = lazily created host thread */
static int run_stack_probe_child(const engine_api *api, const char *guest_so,
                                 size_t stack_size, int dynarec, int depth,
                                 int mode)
{
    pid_t pid = fork();
    int status = 0;
    if (pid < 0)
        return -1;
    if (pid == 0) {
        weft_engine_config cfg;
        weft_engine *e = NULL;
        void *h = NULL, *fn = NULL;
        int rc = 0;
        alarm(20);
        memset(&cfg, 0, sizeof(cfg));
        cfg.dynarec = dynarec;
        cfg.exit_policy = WEFT_EXIT_LINUX;
        cfg.guest_stack_size = stack_size;
        if (api->init(&cfg, &e) != WEFT_OK || !e)
            _exit(2);
        h = api->dlopen(e, guest_so, RTLD_NOW);
        if (!h)
            _exit(3);
        fn = api->dlsym(e, h, "test_stack_depth");
        if (!fn)
            _exit(4);
        if (mode == 0) {
            int out = 0;
            if (call_guest_i(api, e, fn, depth, &out) != WEFT_OK || out < 0)
                rc = 5;
        } else {
            pthread_t tid;
            probe_ctx ctx;
            memset(&ctx, 0, sizeof(ctx));
            ctx.api = api;
            ctx.e = e;
            ctx.fn = fn;
            ctx.depth = depth;
            if (pthread_create(&tid, NULL, probe_thread, &ctx) != 0)
                rc = 6;
            else {
                pthread_join(tid, NULL);
                if (!ctx.ok)
                    rc = 7;
            }
        }
        api->dlclose(e, h);
        api->cleanup(e);
        _exit(rc);
    }
    if (waitpid(pid, &status, 0) != pid)
        return -1;
    if (WIFSIGNALED(status))
        return 128 + WTERMSIG(status);
    if (WIFEXITED(status))
        return WEXITSTATUS(status);
    return -1;
}

/* Host thread pool created before engine init; each worker lazily creates an
 * emu and exercises TLS/arithmetic concurrently. */
typedef struct pool_arg_outer {
    pthread_barrier_t *bar;
    const engine_api *api;
    weft_engine *e;
    void *add_fn;
    void *set_fn;
    void *get_fn;
    int tid;
    int errors;
} pool_arg_outer;

static void *pool_worker(void *p)
{
    pool_arg_outer *a = (pool_arg_outer *)p;
    pthread_barrier_wait(a->bar);
    long expected = 1000L + (long)a->tid * 77L;
    weft_guest_regs r;
    memset(&r, 0, sizeof(r));
    r.rdi = (uint64_t)(int64_t)expected;
    r.rflags = 0x202;
    if (a->api->call(a->e, a->set_fn, &r) != WEFT_OK ||
        (long)r.rax != 0)
        a->errors++;
    memset(&r, 0, sizeof(r));
    r.rflags = 0x202;
    if (a->api->call(a->e, a->get_fn, &r) != WEFT_OK ||
        (long)r.rax != expected)
        a->errors++;
    for (int i = 0; i < 200; ++i) {
        int x = a->tid * 1000 + i;
        int out = 0;
        if (call_guest_ii(a->api, a->e, a->add_fn, x, -x + 7, &out) !=
                WEFT_OK ||
            out != 7) {
            a->errors++;
            break;
        }
    }
    return NULL;
}

static int run_pool_child2(const engine_api *api, const char *guest_so,
                           int dynarec)
{
    pid_t pid = fork();
    int status = 0;
    if (pid < 0)
        return -1;
    if (pid == 0) {
        enum { NT = 4 };
        pthread_barrier_t bar;
        pthread_t tids[NT];
        pool_arg_outer args[NT];
        weft_engine_config cfg;
        weft_engine *e = NULL;
        void *h = NULL, *add_fn = NULL, *set_fn = NULL, *get_fn = NULL;

        alarm(20);
        pthread_barrier_init(&bar, NULL, NT + 1);
        for (int i = 0; i < NT; ++i) {
            memset(&args[i], 0, sizeof(args[i]));
            args[i].bar = &bar;
            args[i].api = api;
            args[i].tid = i;
            if (pthread_create(&tids[i], NULL, pool_worker, &args[i]) != 0)
                _exit(2);
        }
        memset(&cfg, 0, sizeof(cfg));
        cfg.dynarec = dynarec;
        cfg.exit_policy = WEFT_EXIT_LINUX;
        cfg.guest_stack_size = 8u * 1024u * 1024u;
        if (api->init(&cfg, &e) != WEFT_OK || !e)
            _exit(3);
        h = api->dlopen(e, guest_so, RTLD_NOW);
        if (!h)
            _exit(4);
        add_fn = api->dlsym(e, h, "test_thread_add");
        set_fn = api->dlsym(e, h, "test_tls_set");
        get_fn = api->dlsym(e, h, "test_tls_get");
        if (!add_fn || !set_fn || !get_fn)
            _exit(5);
        for (int i = 0; i < NT; ++i) {
            args[i].e = e;
            args[i].add_fn = add_fn;
            args[i].set_fn = set_fn;
            args[i].get_fn = get_fn;
        }
        pthread_barrier_wait(&bar);
        int errors = 0;
        for (int i = 0; i < NT; ++i) {
            pthread_join(tids[i], NULL);
            errors += args[i].errors;
        }
        api->dlclose(e, h);
        api->cleanup(e);
        pthread_barrier_destroy(&bar);
        _exit(errors == 0 ? 0 : 6);
    }
    if (waitpid(pid, &status, 0) != pid)
        return -1;
    if (WIFSIGNALED(status))
        return 128 + WTERMSIG(status);
    if (WIFEXITED(status))
        return WEXITSTATUS(status);
    return -1;
}

static void test_real_engine_integration(void)
{
    void *lib = open_engine_lib();
    engine_api api;
    char dir[] = "/tmp/weft_thread_XXXXXX";
    char src_path[512], so_path[512], cmd[2048];
    int rc;

    if (system("command -v zig >/dev/null 2>&1") != 0) {
        printf("[SKIP] runtime.thread: zig not available\n");
        return;
    }
    if (!lib) {
        printf("[SKIP] runtime.thread: libweft-engine.so not available (%s)\n",
               dlerror());
        return;
    }
    if (!load_engine_api(lib, &api)) {
        fprintf(stderr, "FAIL runtime.thread: missing engine API symbols\n");
        g_fail++;
        dlclose(lib);
        return;
    }
    if (!mkdtemp(dir)) {
        fprintf(stderr, "FAIL runtime.thread: mkdtemp failed: %s\n",
                strerror(errno));
        g_fail++;
        dlclose(lib);
        return;
    }
    snprintf(src_path, sizeof(src_path), "%s/guest_thread.c", dir);
    snprintf(so_path, sizeof(so_path), "%s/libguest_thread.so", dir);
    if (write_file(src_path, g_guest_src) != 0) {
        g_fail++;
        rmdir(dir);
        dlclose(lib);
        return;
    }
    snprintf(cmd, sizeof(cmd),
             "zig cc -target x86_64-linux-gnu -shared -fPIC -O2 -o '%s' '%s'",
             so_path, src_path);
    if (system(cmd) != 0) {
        g_fail++;
        unlink(src_path);
        rmdir(dir);
        dlclose(lib);
        return;
    }

    /* Main thread interpreter/dynarec: 1MiB shallow OK, deep fails; 8MiB OK. */
    for (int dyn = 0; dyn <= 1; ++dyn) {
        rc = run_stack_probe_child(&api, so_path, 1024u * 1024u, dyn, 32, 0);
        CHECK(rc == 0);
        rc = run_stack_probe_child(&api, so_path, 1024u * 1024u, dyn, 300, 0);
        CHECK(rc != 0);
        rc = run_stack_probe_child(&api, so_path, 8u * 1024u * 1024u, dyn,
                                   300, 0);
        CHECK(rc == 0);
    }
    /* Host thread lazily created emu must use the same configured stack size. */
    rc = run_stack_probe_child(&api, so_path, 1024u * 1024u, 1, 300, 1);
    CHECK(rc != 0);
    rc = run_stack_probe_child(&api, so_path, 8u * 1024u * 1024u, 1, 300, 1);
    CHECK(rc == 0);
    rc = run_stack_probe_child(&api, so_path, 1024u * 1024u, 0, 300, 1);
    CHECK(rc != 0);
    rc = run_stack_probe_child(&api, so_path, 8u * 1024u * 1024u, 0, 300, 1);
    CHECK(rc == 0);

    /* Pre-existing host thread pool lazily creates per-thread emus. */
    for (int dyn = 0; dyn <= 1; ++dyn)
        CHECK(run_pool_child2(&api, so_path, dyn) == 0);

    unlink(so_path);
    unlink(src_path);
    rmdir(dir);
    dlclose(lib);
}

int main(void)
{
    test_stack_size_policy();
    test_policy_lifecycle_and_range();
    test_nesting_basic();
    test_nesting_thread_isolation();
    test_real_engine_integration();

    if (g_fail != 0) {
        fprintf(stderr, "runtime thread tests: %d passed, %d failed\n", g_pass,
                g_fail);
        return 1;
    }
    printf("runtime thread tests: %d passed, %d failed\n", g_pass, g_fail);
    return 0;
}
