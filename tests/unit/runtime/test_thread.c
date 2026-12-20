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
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "runtime/thread.h"
#include "weft_engine.h"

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
typedef int (*eng_dlinfo_fn)(weft_engine *, void *, int, void *);
typedef const char *(*eng_dlerror_fn)(weft_engine *);
typedef int (*eng_call_fn)(weft_engine *, void *, weft_guest_regs *);
typedef void *(*eng_make_bridge_fn)(weft_engine *, const void *, const char *,
                                    uint32_t);
typedef int (*eng_set_resolver_fn)(weft_engine *, void *, void *);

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
    eng_make_bridge_fn make_bridge;
    eng_set_resolver_fn set_resolver;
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
    api->make_bridge = (eng_make_bridge_fn)dlsym(
        lib, "weft_engine_make_callback_bridge");
    api->set_resolver = (eng_set_resolver_fn)dlsym(
        lib, "weft_engine_set_symbol_resolver");
    return api->init && api->cleanup && api->dlopen && api->dlsym &&
           api->dlclose && api->dlinfo && api->dlerror && api->call &&
           api->make_bridge && api->set_resolver;
}

static const char *const g_guest_src =
    "#include <pthread.h>\n"
    "#include <stdint.h>\n"
    "#include <time.h>\n"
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
    "}\n"
    "static void *huge_worker(void *p) { int *ran = (int *)p; if (ran) *ran = 1; return NULL; }\n"
    "int test_huge_stack(uint64_t stacksize) {\n"
    "  pthread_attr_t attr; pthread_t tid; int ran = 0; int rc;\n"
    "  rc = pthread_attr_init(&attr);\n"
    "  if (rc != 0) return rc;\n"
    "  rc = pthread_attr_setstacksize(&attr, (size_t)stacksize);\n"
    "  if (rc == 0) {\n"
    "    rc = pthread_create(&tid, &attr, huge_worker, &ran);\n"
    "    if (rc == 0) pthread_join(tid, NULL);\n"
    "  }\n"
    "  pthread_attr_destroy(&attr);\n"
    "  if (rc != 0) return rc;\n"
    "  return ran ? 0 : 9001;\n"
    "}\n"
    "static void tls_cleanup_dtor(void *p) { if (p) *(volatile int *)p = 0x5a5a; }\n"
    "extern int __cxa_thread_atexit_impl(void (*)(void *), void *, void *);\n"
    "int test_register_tls_cleanup(int *out) {\n"
    "  if (out) *out = 0;\n"
    "  return __cxa_thread_atexit_impl(tls_cleanup_dtor, out, 0);\n"
    "}\n"
    "#include <sched.h>\n"
    "#include <string.h>\n"
    "static void guest_worker_dtor(void *p) { if (p) *(volatile int *)p = 0x6b6b; }\n"
    "struct guest_worker_arg { int *out; int iters; };\n"
    "static struct guest_worker_arg g_guest_worker_args[4];\n"
    "static void *guest_worker_main(void *p) {\n"
    "  struct guest_worker_arg *a = (struct guest_worker_arg *)p;\n"
    "  for (int i = 0; i < a->iters; i++) sched_yield();\n"
    "  __cxa_thread_atexit_impl(guest_worker_dtor, a->out, 0);\n"
    "  for (int i = 0; i < a->iters; i++) sched_yield();\n"
    "  return NULL;\n"
    "}\n"
    "int test_spawn_guest_workers(int *out0, int *out1, int *out2, int iters) {\n"
    "  pthread_attr_t attr; int rc; int *outs[3]; pthread_t t;\n"
    "  outs[0] = out0; outs[1] = out1; outs[2] = out2;\n"
    "  rc = pthread_attr_init(&attr); if (rc) return rc;\n"
    "  rc = pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);\n"
    "  if (rc) { pthread_attr_destroy(&attr); return rc; }\n"
    "  for (int i = 0; i < 3; i++) {\n"
    "    g_guest_worker_args[i].out = outs[i];\n"
    "    g_guest_worker_args[i].iters = iters > 0 ? iters : 1;\n"
    "    rc = pthread_create(&t, &attr, guest_worker_main, &g_guest_worker_args[i]);\n"
    "    if (rc) break;\n"
    "  }\n"
    "  pthread_attr_destroy(&attr);\n"
    "  return rc;\n"
    "}\n"
    "static char boundary_dummy_stack[64];\n"
    "int test_attr_setstack_boundary(uint64_t size, uint64_t *out_get) {\n"
    "  pthread_attr_t attr; int rc; void *addr = NULL; size_t sz = 0;\n"
    "  rc = pthread_attr_init(&attr); if (rc) return rc;\n"
    "  rc = pthread_attr_setstack(&attr, boundary_dummy_stack, (size_t)size);\n"
    "  if (rc == 0) {\n"
    "    if (pthread_attr_getstack(&attr, &addr, &sz) != 0) rc = 9002;\n"
    "    else if (out_get) *out_get = (uint64_t)sz;\n"
    "  }\n"
    "  pthread_attr_destroy(&attr);\n"
    "  return rc;\n"
    "}\n"
    "int test_attr_setstacksize_rc(uint64_t size) {\n"
    "  pthread_attr_t attr; int rc;\n"
    "  rc = pthread_attr_init(&attr); if (rc) return rc;\n"
    "  rc = pthread_attr_setstacksize(&attr, (size_t)size);\n"
    "  pthread_attr_destroy(&attr);\n"
    "  return rc;\n"
    "}\n"
    "int test_failed_create_cleanup(int *ran) {\n"
    "  pthread_attr_t attr; pthread_t tid; int rc;\n"
    "  if (ran) *ran = 0;\n"
    "  rc = pthread_attr_init(&attr); if (rc) return rc;\n"
    "  rc = pthread_attr_setstack(&attr, boundary_dummy_stack,\n"
    "                             (size_t)1024u * 1024u * 1024u);\n"
    "  if (rc == 0) {\n"
    "    rc = pthread_create(&tid, &attr, huge_worker, ran);\n"
    "    if (rc == 0) pthread_join(tid, NULL);\n"
    "  } else {\n"
    "    rc = -1000 - rc;\n"
    "  }\n"
    "  pthread_attr_destroy(&attr);\n"
    "  return rc;\n"
    "}\n"
    "int test_failed_create_guarded(int *ran) {\n"
    "  pthread_attr_t attr; pthread_t tid; int rc;\n"
    "  if (ran) *ran = 0;\n"
    "  rc = pthread_attr_init(&attr); if (rc) return rc;\n"
    "  rc = pthread_attr_setstacksize(&attr, (size_t)64u * 1024u * 1024u);\n"
    "  if (rc == 0) {\n"
    "    rc = pthread_create(&tid, &attr, huge_worker, ran);\n"
    "    if (rc == 0) pthread_join(tid, NULL);\n"
    "  }\n"
    "  pthread_attr_destroy(&attr);\n"
    "  return rc;\n"
    "}\n"
    "struct slow_worker_arg { int *dtor_count; volatile int *started; volatile int *finished; int ms; };\n"
    "static struct slow_worker_arg g_slow_arg;\n"
    "static void slow_worker_dtor(void *p) { if (p) (*(volatile int *)p)++; }\n"
    "static void *slow_worker_main(void *p) {\n"
    "  struct slow_worker_arg *a = (struct slow_worker_arg *)p;\n"
    "  __cxa_thread_atexit_impl(slow_worker_dtor, a->dtor_count, 0);\n"
    "  if (a->started) *a->started = 1;\n"
    "  struct timespec ts; ts.tv_sec = a->ms / 1000; ts.tv_nsec = (long)(a->ms % 1000) * 1000000L;\n"
    "  nanosleep(&ts, NULL);\n"
    "  if (a->finished) *a->finished = 1;\n"
    "  return NULL;\n"
    "}\n"
    "int test_spawn_slow_worker(int *dtor_count, volatile int *started, volatile int *finished, int ms) {\n"
    "  pthread_attr_t attr; pthread_t tid; int rc;\n"
    "  if (dtor_count) *dtor_count = 0;\n"
    "  if (started) *started = 0;\n"
    "  if (finished) *finished = 0;\n"
    "  g_slow_arg.dtor_count = dtor_count;\n"
    "  g_slow_arg.started = started;\n"
    "  g_slow_arg.finished = finished;\n"
    "  g_slow_arg.ms = ms;\n"
    "  rc = pthread_attr_init(&attr); if (rc) return rc;\n"
    "  rc = pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);\n"
    "  if (rc == 0)\n"
    "    rc = pthread_create(&tid, &attr, slow_worker_main, &g_slow_arg);\n"
    "  pthread_attr_destroy(&attr);\n"
    "  return rc;\n"
    "}\n"
    "int test_sleep_with_start(int ms, volatile int *started) {\n"
    "  if (started) *started = 1;\n"
    "  struct timespec ts; ts.tv_sec = ms / 1000; ts.tv_nsec = (long)(ms % 1000) * 1000000L;\n"
    "  nanosleep(&ts, NULL);\n"
    "  return 321;\n"
    "}\n"
    "static int *g_fini_dtor_marker;\n"
    "static void fini_registered_dtor(void *p) { if (p) (*(volatile int *)p)++; }\n"
    "__attribute__((destructor)) static void guest_fini_register_tls(void) {\n"
    "  if (g_fini_dtor_marker) __cxa_thread_atexit_impl(fini_registered_dtor, g_fini_dtor_marker, 0);\n"
    "}\n"
    "int test_register_dtor_in_fini(int *marker) {\n"
    "  if (marker) *marker = 0;\n"
    "  g_fini_dtor_marker = marker;\n"
    "  return 0;\n"
    "}\n";

static const char *const g_gnuunique_src =
    "#include <stdint.h>\n"
    "static int *g_marker;\n"
    "static void unique_tls_dtor(void *p) { if (p) (*(volatile int *)p)++; }\n"
    "extern int __cxa_thread_atexit_impl(void (*)(void *), void *, void *);\n"
    "int test_unique_register(int *out) {\n"
    "  if (out) *out = 0;\n"
    "  g_marker = out;\n"
    "  return __cxa_thread_atexit_impl(unique_tls_dtor, out, 0);\n"
    "}\n"
    "int test_unique_value(void) { return 42; }\n"
    "__asm__(\".globl weft_unique_anchor\\n\"\n"
    "        \".type weft_unique_anchor, @gnu_unique_object\\n\"\n"
    "        \".data\\n\"\n"
    "        \"weft_unique_anchor:\\n\"\n"
    "        \".long 42\\n\");\n";

static const char *const g_gthread_src =
    "#include <stddef.h>\n"
    "#include <stdint.h>\n"
    "#include <dlfcn.h>\n"
    "static volatile int g_gthread_ran;\n"
    "static void *g_gthread_worker(void *p) { (void)p; g_gthread_ran = 1; return NULL; }\n"
    "typedef void *(*gthread_create_full_fn)(void *(*)(void *), void *, unsigned long, int, int, int, void *);\n"
    "typedef void *(*gthread_join_fn)(void *);\n"
    "int test_gthread_create_full(uint64_t stack, int *ran) {\n"
    "  void *lib; gthread_create_full_fn fn; gthread_join_fn join; void *th;\n"
    "  if (ran) *ran = 0;\n"
    "  g_gthread_ran = 0;\n"
    "  lib = dlopen(\"libglib-2.0.so.0\", RTLD_NOW);\n"
    "  if (!lib) return 1001;\n"
    "  fn = (gthread_create_full_fn)dlsym(lib, \"g_thread_create_full\");\n"
    "  if (!fn) return 1002;\n"
    "  join = (gthread_join_fn)dlsym(lib, \"g_thread_join\");\n"
    "  th = fn(g_gthread_worker, NULL, (unsigned long)stack, 1, 0, 0, NULL);\n"
    "  if (th && join) join(th);\n"
    "  if (ran) *ran = g_gthread_ran;\n"
    "  return th ? 0 : 1;\n"
    "}\n";

static const char *const g_cb_src =
    "#include <stddef.h>\n"
    "#include <stdint.h>\n"
    "#include <time.h>\n"
    "extern int probe_host_cb(int);\n"
    "extern int __cxa_thread_atexit_impl(void (*)(void *), void *, void *);\n"
    "int guest_cb_add(int a, int b) { return a + b; }\n"
    "int target_fn(int x) { return x + 10; }\n"
    "int guest_sleep_then_host_cb(int ms, volatile int *started) {\n"
    "  if (started) *started = 1;\n"
    "  struct timespec ts; ts.tv_sec = ms / 1000; ts.tv_nsec = (long)(ms % 1000) * 1000000L;\n"
    "  nanosleep(&ts, NULL);\n"
    "  return probe_host_cb(7);\n"
    "}\n"
    "static void cb_tls_dtor(void *p) { int r = probe_host_cb(5); if (p) *(volatile int *)p = r; }\n"
    "int guest_register_tls_host_cb(int *marker) {\n"
    "  if (marker) *marker = 0;\n"
    "  return __cxa_thread_atexit_impl(cb_tls_dtor, marker, 0);\n"
    "}\n"
    "static int *g_fini_marker;\n"
    "int guest_register_fini_host_cb(int *marker) {\n"
    "  if (marker) *marker = 0;\n"
    "  g_fini_marker = marker;\n"
    "  return 0;\n"
    "}\n"
    "__attribute__((destructor)) static void cb_fini_dtor(void) {\n"
    "  if (g_fini_marker) { int r = probe_host_cb(5); *(volatile int *)g_fini_marker = r; }\n"
    "}\n";

static const char *const g_dep_src =
    "#include <stdint.h>\n"
    "extern int __cxa_thread_atexit_impl(void (*)(void *), void *, void *);\n"
    "static void dep_dtor(void *p) { if (p) (*(volatile int *)p)++; }\n"
    "int dep_register_dtor(int *out) {\n"
    "  if (out) *out = 0;\n"
    "  return __cxa_thread_atexit_impl(dep_dtor, out, 0);\n"
    "}\n"
    "int dep_add(int a, int b) { return a + b; }\n";

static const char *const g_dep_main_src =
    "static int *g_fini_dep_marker;\n"
    "extern int dep_register_dtor(int *out);\n"
    "int test_dep_register(int *out) { return dep_register_dtor(out); }\n"
    "int test_main_add(int a, int b) { return a + b; }\n"
    "int test_main_set_fini_dep_marker(int *out) { if (out) *out = 0; g_fini_dep_marker = out; return 0; }\n"
    "__attribute__((destructor)) static void main_fini_register_dep_tls(void) {\n"
    "  if (g_fini_dep_marker) dep_register_dtor(g_fini_dep_marker);\n"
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
        cfg.struct_size = sizeof(cfg);
        cfg.abi_version = WEFT_ABI_VERSION;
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

static long long huge_monotonic_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

static int run_huge_stack_child(const engine_api *api, const char *guest_so,
                                uint64_t stack_size)
{
    const int timeout_ms = 20000;
    pid_t pid = fork();
    int status = 0;
    int timed_out = 0;
    long long deadline;

    if (pid < 0)
        return -1;
    if (pid == 0) {
        weft_engine_config cfg;
        weft_engine *e = NULL;
        void *h = NULL, *fn = NULL;
        weft_guest_regs r;
        int rc;

        (void)setpgid(0, 0);
        alarm(20);
        memset(&cfg, 0, sizeof(cfg));
        cfg.struct_size = sizeof(cfg);
        cfg.abi_version = WEFT_ABI_VERSION;
        cfg.dynarec = -1;
        cfg.exit_policy = WEFT_EXIT_LINUX;
        if (api->init(&cfg, &e) != WEFT_OK || !e)
            _exit(2);
        h = api->dlopen(e, guest_so, RTLD_NOW);
        if (!h)
            _exit(3);
        fn = api->dlsym(e, h, "test_huge_stack");
        if (!fn)
            _exit(4);
        memset(&r, 0, sizeof(r));
        r.rdi = stack_size;
        r.rflags = 0x202;
        rc = api->call(e, fn, &r);
        if (rc != WEFT_OK)
            _exit(5);
        {
            int ret = (int)r.rax;
            if (ret == 0) {
                fprintf(stderr,
                        "runtime_thread 6.5 RED: pthread_create accepted/"
                        "truncated huge stacksize 0x%llx and ran the worker\n",
                        (unsigned long long)stack_size);
                _exit(1);
            }
            if (ret != EINVAL && ret != ENOMEM && ret != EAGAIN) {
                fprintf(stderr,
                        "runtime_thread 6.5: huge stacksize 0x%llx returned "
                        "unexpected error %d\n",
                        (unsigned long long)stack_size, ret);
                _exit(6);
            }
        }
        api->dlclose(e, h);
        api->cleanup(e);
        _exit(0);
    }
    (void)setpgid(pid, pid);
    deadline = huge_monotonic_ms() + timeout_ms;
    for (;;) {
        pid_t got = waitpid(pid, &status, WNOHANG);
        if (got == pid)
            break;
        if (got < 0) {
            if (errno == EINTR)
                continue;
            (void)kill(-pid, SIGKILL);
            return -1;
        }
        if (huge_monotonic_ms() >= deadline) {
            timed_out = 1;
            (void)kill(-pid, SIGKILL);
            (void)kill(pid, SIGKILL);
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
                ;
            (void)kill(-pid, SIGKILL);
            break;
        }
        {
            struct timespec pause_ts = {0, 10 * 1000 * 1000};
            nanosleep(&pause_ts, NULL);
        }
    }
    if (timed_out) {
        fprintf(stderr,
                "runtime_thread 6.5: huge stacksize 0x%llx child timed out "
                "after %dms (process group killed)\n",
                (unsigned long long)stack_size, timeout_ms);
        return -2;
    }
    if (WIFSIGNALED(status))
        return 1000 + WTERMSIG(status);
    if (WIFEXITED(status))
        return WEXITSTATUS(status);
    return -1;
}

/* Task 6.7 red/green contract: current-thread guest TLS destructors must run
 * while the guest DSO is still mapped, before engine cleanup closes DSOs. */
static int run_tls_cleanup_order_child(const engine_api *api,
                                       const char *guest_so)
{
    pid_t pid = fork();
    int status = 0;

    if (pid < 0)
        return -1;
    if (pid == 0) {
        weft_engine_config cfg;
        weft_engine *e = NULL;
        void *h = NULL, *fn = NULL;
        weft_guest_regs r;
        int out = 0;
        int rc;

        alarm(15);
        memset(&cfg, 0, sizeof(cfg));
        cfg.struct_size = sizeof(cfg);
        cfg.abi_version = WEFT_ABI_VERSION;
        cfg.dynarec = -1;
        cfg.exit_policy = WEFT_EXIT_LINUX;
        if (api->init(&cfg, &e) != WEFT_OK || !e)
            _exit(2);
        h = api->dlopen(e, guest_so, RTLD_NOW);
        if (!h)
            _exit(3);
        fn = api->dlsym(e, h, "test_register_tls_cleanup");
        if (!fn)
            _exit(4);
        memset(&r, 0, sizeof(r));
        r.rdi = (uint64_t)(uintptr_t)&out;
        r.rflags = 0x202;
        rc = api->call(e, fn, &r);
        if (rc != WEFT_OK || (int)r.rax != 0 || out != 0)
            _exit(5);
        api->cleanup(e);
        _exit(out == 0x5a5a ? 0 : 6);
    }
    if (waitpid(pid, &status, 0) != pid)
        return -1;
    if (WIFSIGNALED(status))
        return 1000 + WTERMSIG(status);
    if (WIFEXITED(status))
        return WEXITSTATUS(status);
    return -1;
}

static int call_guest_4(const engine_api *api, weft_engine *e, void *fn,
                        uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                        uint64_t *out)
{
    weft_guest_regs r;
    memset(&r, 0, sizeof(r));
    r.rdi = a0;
    r.rsi = a1;
    r.rdx = a2;
    r.rcx = a3;
    r.rflags = 0x202;
    int rc = api->call(e, fn, &r);
    if (rc != WEFT_OK)
        return rc;
    if (out)
        *out = r.rax;
    return WEFT_OK;
}

/* Task 6.7 review fix: multiple host threads exit concurrently (running
 * their own guest TLS destructors) while engine cleanup waits for them
 * before unmapping the DSO. */
struct mt_cleanup_state {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    const engine_api *api;
    weft_engine *e;
    void *fn;
    int phase;
    int registered;
    int errors;
    int nt;
    int markers[8];
};

struct mt_cleanup_arg {
    struct mt_cleanup_state *st;
    int idx;
};

static void *mt_cleanup_worker(void *opaque)
{
    struct mt_cleanup_arg *a = (struct mt_cleanup_arg *)opaque;
    struct mt_cleanup_state *st = a->st;
    weft_guest_regs r;

    pthread_mutex_lock(&st->mu);
    while (st->phase < 1)
        pthread_cond_wait(&st->cv, &st->mu);
    pthread_mutex_unlock(&st->mu);

    memset(&r, 0, sizeof(r));
    r.rdi = (uint64_t)(uintptr_t)&st->markers[a->idx];
    r.rflags = 0x202;
    int rc = st->api->call(st->e, st->fn, &r);
    int bad = (rc != WEFT_OK || (int)r.rax != 0);

    pthread_mutex_lock(&st->mu);
    if (bad)
        st->errors++;
    st->registered++;
    pthread_cond_broadcast(&st->cv);
    while (st->phase < 2)
        pthread_cond_wait(&st->cv, &st->mu);
    pthread_mutex_unlock(&st->mu);
    /* Returning runs this worker's guest TLS destructor on this thread. */
    return NULL;
}

static int run_mt_tls_cleanup_concurrent_child(const engine_api *api,
                                               const char *guest_so)
{
    pid_t pid = fork();
    int status = 0;
    if (pid < 0)
        return -1;
    if (pid == 0) {
        enum { NT = 4 };
        pthread_t tids[NT];
        struct mt_cleanup_arg args[NT];
        struct mt_cleanup_state st;
        weft_engine_config cfg;
        weft_engine *e = NULL;
        void *h = NULL;
        int rc = 0;

        alarm(20);
        memset(&st, 0, sizeof(st));
        memset(&cfg, 0, sizeof(cfg));
        cfg.struct_size = sizeof(cfg);
        cfg.abi_version = WEFT_ABI_VERSION;
        cfg.dynarec = -1;
        cfg.exit_policy = WEFT_EXIT_LINUX;
        pthread_mutex_init(&st.mu, NULL);
        pthread_cond_init(&st.cv, NULL);
        st.api = api;
        st.nt = NT;
        if (api->init(&cfg, &e) != WEFT_OK || !e)
            _exit(2);
        h = api->dlopen(e, guest_so, RTLD_NOW);
        if (!h)
            _exit(3);
        st.e = e;
        st.fn = api->dlsym(e, h, "test_register_tls_cleanup");
        if (!st.fn)
            _exit(4);
        for (int i = 0; i < NT; ++i) {
            args[i].st = &st;
            args[i].idx = i;
            st.markers[i] = -1;
            if (pthread_create(&tids[i], NULL, mt_cleanup_worker,
                               &args[i]) != 0)
                _exit(5);
        }
        pthread_mutex_lock(&st.mu);
        st.phase = 1;
        pthread_cond_broadcast(&st.cv);
        while (st.registered < NT)
            pthread_cond_wait(&st.cv, &st.mu);
        pthread_mutex_unlock(&st.mu);

        /* Release workers to exit and start engine cleanup concurrently. */
        pthread_mutex_lock(&st.mu);
        st.phase = 2;
        pthread_cond_broadcast(&st.cv);
        pthread_mutex_unlock(&st.mu);
        api->cleanup(e);
        e = NULL;

        for (int i = 0; i < NT; ++i)
            pthread_join(tids[i], NULL);
        if (st.errors != 0)
            rc = 6;
        for (int i = 0; i < NT; ++i) {
            if (st.markers[i] != 0x5a5a) {
                fprintf(stderr,
                        "runtime_thread 6.7 fix: worker %d TLS dtor marker "
                        "0x%x (expected 0x5a5a)\n",
                        i, st.markers[i]);
                rc = 7;
            }
        }
        pthread_cond_destroy(&st.cv);
        pthread_mutex_destroy(&st.mu);
        _exit(rc);
    }
    if (waitpid(pid, &status, 0) != pid)
        return -1;
    if (WIFSIGNALED(status))
        return 1000 + WTERMSIG(status);
    if (WIFEXITED(status))
        return WEXITSTATUS(status);
    return -1;
}

/* Guest-created detached pthreads still running guest code/exit while
 * engine cleanup must wait for them and their own TLS destructors. */
static int run_guest_worker_cleanup_child(const engine_api *api,
                                          const char *guest_so)
{
    pid_t pid = fork();
    int status = 0;
    if (pid < 0)
        return -1;
    if (pid == 0) {
        weft_engine_config cfg;
        weft_engine *e = NULL;
        void *h = NULL;
        void *fn = NULL;
        uint64_t rax = 0;
        int rc = 0;
        int markers[3] = {-1, -1, -1};

        alarm(20);
        memset(&cfg, 0, sizeof(cfg));
        cfg.struct_size = sizeof(cfg);
        cfg.abi_version = WEFT_ABI_VERSION;
        cfg.dynarec = -1;
        cfg.exit_policy = WEFT_EXIT_LINUX;
        if (api->init(&cfg, &e) != WEFT_OK || !e)
            _exit(2);
        h = api->dlopen(e, guest_so, RTLD_NOW);
        if (!h)
            _exit(3);
        fn = api->dlsym(e, h, "test_spawn_guest_workers");
        if (!fn)
            _exit(4);
        if (call_guest_4(api, e, fn,
                         (uint64_t)(uintptr_t)&markers[0],
                         (uint64_t)(uintptr_t)&markers[1],
                         (uint64_t)(uintptr_t)&markers[2],
                         5000u, &rax) != WEFT_OK ||
            (int)rax != 0)
            _exit(5);
        /* Workers are likely still yielding/exiting; cleanup must quiesce
         * them on their own threads before closing the DSO. */
        api->cleanup(e);
        e = NULL;
        for (int i = 0; i < 3; ++i) {
            if (markers[i] != 0x6b6b) {
                fprintf(stderr,
                        "runtime_thread 6.7 fix: guest worker %d TLS dtor "
                        "marker 0x%x (expected 0x6b6b)\n",
                        i, markers[i]);
                rc = 6;
            }
        }
        _exit(rc);
    }
    if (waitpid(pid, &status, 0) != pid)
        return -1;
    if (WIFSIGNALED(status))
        return 1000 + WTERMSIG(status);
    if (WIFEXITED(status))
        return WEXITSTATUS(status);
    return -1;
}

/* Stack attribute boundary tests: >1GiB rejected before int/size truncation,
 * 1GiB and INT_MAX checks remain explicit, and explicit GetStackSize values
 * are validated by my_pthread_create. */
static int run_stack_boundary_child(const engine_api *api,
                                    const char *guest_so)
{
    pid_t pid = fork();
    int status = 0;
    if (pid < 0)
        return -1;
    if (pid == 0) {
        weft_engine_config cfg;
        weft_engine *e = NULL;
        void *h = NULL;
        void *fn_boundary = NULL, *fn_setstacksize = NULL;
        uint64_t rax = 0, got = 0;
        int rc = 0;
        const uint64_t one_gib = (uint64_t)1024u * 1024u * 1024u;

        alarm(20);
        memset(&cfg, 0, sizeof(cfg));
        cfg.struct_size = sizeof(cfg);
        cfg.abi_version = WEFT_ABI_VERSION;
        cfg.dynarec = -1;
        cfg.exit_policy = WEFT_EXIT_LINUX;
        if (api->init(&cfg, &e) != WEFT_OK || !e)
            _exit(2);
        h = api->dlopen(e, guest_so, RTLD_NOW);
        if (!h)
            _exit(3);
        fn_boundary = api->dlsym(e, h, "test_attr_setstack_boundary");
        fn_setstacksize = api->dlsym(e, h, "test_attr_setstacksize_rc");
        if (!fn_boundary || !fn_setstacksize)
            _exit(4);

        if (call_guest_4(api, e, fn_boundary, one_gib,
                         (uint64_t)(uintptr_t)&got, 0, 0, &rax) != WEFT_OK ||
            (int)rax != 0 || got != one_gib) {
            fprintf(stderr,
                    "runtime_thread 6.7 fix: 1GiB setstack rejected/get=%llu "
                    "rc=%d\n",
                    (unsigned long long)got, (int)rax);
            rc = 5;
        }
        got = 0x1234;
        if (call_guest_4(api, e, fn_boundary, (uint64_t)INT_MAX,
                         (uint64_t)(uintptr_t)&got, 0, 0, &rax) != WEFT_OK ||
            (int)rax != EINVAL || got != 0x1234) {
            fprintf(stderr,
                    "runtime_thread 6.7 fix: INT_MAX setstack expected EINVAL "
                    "(rc=%d got=%llu)\n",
                    (int)rax, (unsigned long long)got);
            rc = 6;
        }
        if (call_guest_4(api, e, fn_boundary, (uint64_t)4 << 30, 0, 0, 0,
                         &rax) != WEFT_OK ||
            (int)rax != EINVAL) {
            fprintf(stderr,
                    "runtime_thread 6.7 fix: 4GiB setstack expected EINVAL "
                    "(rc=%d)\n",
                    (int)rax);
            rc = 7;
        }
        if (call_guest_4(api, e, fn_boundary,
                         ((uint64_t)4 << 30) + (64u << 10), 0, 0, 0,
                         &rax) != WEFT_OK ||
            (int)rax != EINVAL) {
            fprintf(stderr,
                    "runtime_thread 6.7 fix: 4GiB+64K setstack expected EINVAL "
                    "(rc=%d)\n",
                    (int)rax);
            rc = 8;
        }
        if (call_guest_4(api, e, fn_setstacksize, one_gib, 0, 0, 0,
                         &rax) != WEFT_OK ||
            (int)rax != 0) {
            fprintf(stderr,
                    "runtime_thread 6.7 fix: 1GiB setstacksize expected 0 "
                    "(rc=%d)\n",
                    (int)rax);
            rc = 9;
        }
        if (call_guest_4(api, e, fn_setstacksize, (uint64_t)INT_MAX, 0, 0, 0,
                         &rax) != WEFT_OK ||
            (int)rax != EINVAL) {
            fprintf(stderr,
                    "runtime_thread 6.7 fix: INT_MAX setstacksize expected "
                    "EINVAL (rc=%d)\n",
                    (int)rax);
            rc = 10;
        }
        api->dlclose(e, h);
        api->cleanup(e);
        _exit(rc);
    }
    if (waitpid(pid, &status, 0) != pid)
        return -1;
    if (WIFSIGNALED(status))
        return 1000 + WTERMSIG(status);
    if (WIFEXITED(status))
        return WEXITSTATUS(status);
    return -1;
}

static long long proc_vm_size_bytes(void)
{
    FILE *fp = fopen("/proc/self/statm", "r");
    long pages = 0;
    if (!fp)
        return -1;
    if (fscanf(fp, "%ld", &pages) != 1)
        pages = -1;
    fclose(fp);
    if (pages < 0)
        return -1;
    long ps = sysconf(_SC_PAGESIZE);
    return (long long)pages * (long long)(ps > 0 ? ps : 4096);
}

/* pthread_create failure path must roll back registry and free emu/et/stack.
 * Force the host pthread_create to fail after emulation setup using a 1GiB
 * host stack attribute under a tight RLIMIT_AS (guest emu uses the explicit
 * stack, so the failure happens inside host pthread_create). */
static int run_failed_create_cleanup_child(const engine_api *api,
                                           const char *guest_so)
{
    pid_t pid = fork();
    int status = 0;
    if (pid < 0)
        return -1;
    if (pid == 0) {
        weft_engine_config cfg;
        weft_engine *e = NULL;
        void *h = NULL;
        void *fn_fail = NULL, *fn_ok = NULL;
        struct rlimit old_lim, low_lim;
        long long vm;
        int rc = 0;

        alarm(25);
        memset(&cfg, 0, sizeof(cfg));
        cfg.struct_size = sizeof(cfg);
        cfg.abi_version = WEFT_ABI_VERSION;
        cfg.dynarec = -1;
        cfg.exit_policy = WEFT_EXIT_LINUX;
        if (api->init(&cfg, &e) != WEFT_OK || !e)
            _exit(2);
        h = api->dlopen(e, guest_so, RTLD_NOW);
        if (!h)
            _exit(3);
        fn_fail = api->dlsym(e, h, "test_failed_create_cleanup");
        fn_ok = api->dlsym(e, h, "test_huge_stack");
        if (!fn_fail || !fn_ok)
            _exit(4);
        if (getrlimit(RLIMIT_AS, &old_lim) != 0)
            _exit(5);
        vm = proc_vm_size_bytes();
        if (vm <= 0)
            _exit(6);
        low_lim = old_lim;
        low_lim.rlim_cur = (rlim_t)vm + (rlim_t)(128u * 1024u * 1024u);
        if (old_lim.rlim_max != RLIM_INFINITY &&
            low_lim.rlim_cur > old_lim.rlim_max)
            low_lim.rlim_cur = old_lim.rlim_max;
        if (low_lim.rlim_cur <= (rlim_t)vm)
            _exit(7);
        if (setrlimit(RLIMIT_AS, &low_lim) != 0)
            _exit(8);
        for (int i = 0; i < 8; ++i) {
            int ran = -1;
            uint64_t r = 0;
            if (call_guest_4(api, e, fn_fail,
                             (uint64_t)(uintptr_t)&ran, 0, 0, 0,
                             &r) != WEFT_OK) {
                rc = 9;
                break;
            }
            int create_rc = (int)r;
            if (create_rc == 0 || ran == 1) {
                fprintf(stderr,
                        "runtime_thread 6.7 fix: forced pthread_create "
                        "failure unexpectedly succeeded (rc=%d ran=%d)\n",
                        create_rc, ran);
                rc = 10;
                break;
            }
            if (create_rc < 0) {
                fprintf(stderr,
                        "runtime_thread 6.7 fix: attr setup failed under "
                        "limit rc=%d\n", create_rc);
                rc = 11;
                break;
            }
            if (ran != 0) {
                rc = 12;
                break;
            }
        }
        (void)setrlimit(RLIMIT_AS, &old_lim);
        if (rc == 0) {
            /* Registry/emulator must still be usable after failed creates. */
            uint64_t r = 0;
            if (call_guest_4(api, e, fn_ok,
                             (uint64_t)2u * 1024u * 1024u, 0, 0, 0,
                             &r) != WEFT_OK || (int)r != 0) {
                fprintf(stderr,
                        "runtime_thread 6.7 fix: thread create after failure "
                        "rollback failed rc=%d\n", (int)r);
                rc = 13;
            }
        }
        api->cleanup(e);
        _exit(rc);
    }
    if (waitpid(pid, &status, 0) != pid)
        return -1;
    if (WIFSIGNALED(status))
        return 1000 + WTERMSIG(status);
    if (WIFEXITED(status))
        return WEXITSTATUS(status);
    return -1;
}

static int wait_host_flag(volatile int *flag, int expected, int timeout_ms)
{
    struct timespec start, now;
    clock_gettime(CLOCK_MONOTONIC, &start);
    for (;;) {
        if (__atomic_load_n(flag, __ATOMIC_ACQUIRE) == expected)
            return 0;
        clock_gettime(CLOCK_MONOTONIC, &now);
        long long elapsed = (long long)(now.tv_sec - start.tv_sec) * 1000LL +
                            (long long)(now.tv_nsec - start.tv_nsec) / 1000000LL;
        if (elapsed >= timeout_ms)
            return -1;
        struct timespec ts = {0, 5 * 1000 * 1000};
        nanosleep(&ts, NULL);
    }
}

/* Slow guest worker: engine dlclose/cleanup must return BUSY and preserve
 * DSO/emu/cleanup state; after worker exits TLS dtor runs once and retry
 * succeeds. */
static int run_slow_worker_busy_operations_child(const engine_api *api,
                                                 const char *guest_so)
{
    pid_t pid = fork();
    int status = 0;
    if (pid < 0)
        return -1;
    if (pid == 0) {
        weft_engine_config cfg;
        weft_engine *e = NULL;
        void *h = NULL;
        void *spawn_fn = NULL, *add_fn = NULL;
        volatile int started = 0, finished = 0;
        int dtor_count = 0;
        uint64_t rax = 0;
        int rc = 0;

        alarm(30);
        memset(&cfg, 0, sizeof(cfg));
        cfg.struct_size = sizeof(cfg);
        cfg.abi_version = WEFT_ABI_VERSION;
        cfg.dynarec = -1;
        cfg.exit_policy = WEFT_EXIT_LINUX;
        if (api->init(&cfg, &e) != WEFT_OK || !e)
            _exit(2);
        h = api->dlopen(e, guest_so, RTLD_NOW);
        if (!h)
            _exit(3);
        spawn_fn = api->dlsym(e, h, "test_spawn_slow_worker");
        add_fn = api->dlsym(e, h, "test_thread_add");
        if (!spawn_fn || !add_fn)
            _exit(4);

        /* (a) dlclose BUSY + handle still works + retry succeeds. */
        dtor_count = 0;
        if (call_guest_4(api, e, spawn_fn,
                         (uint64_t)(uintptr_t)&dtor_count,
                         (uint64_t)(uintptr_t)&started,
                         (uint64_t)(uintptr_t)&finished, 3000u,
                         &rax) != WEFT_OK || (int)rax != 0)
            _exit(5);
        if (wait_host_flag(&started, 1, 3000) != 0)
            _exit(6);
        int drc = api->dlclose(e, h);
        if (drc != WEFT_ERR_BUSY) {
            fprintf(stderr,
                    "runtime_thread 6.7+6.9 fix: dlclose with slow worker "
                    "returned %d (expected BUSY)\n", drc);
            _exit(7);
        }
        if (dtor_count != 0) {
            fprintf(stderr,
                    "runtime_thread 6.7+6.9 fix: dlclose BUSY executed TLS "
                    "dtor early (count=%d)\n", dtor_count);
            _exit(8);
        }
        /* Handle/DSO/engine must still be usable after BUSY. */
        {
            int out = 0;
            if (call_guest_ii(api, e, add_fn, 20, 22, &out) != WEFT_OK ||
                out != 42) {
                fprintf(stderr,
                        "runtime_thread 6.7+6.9 fix: handle unusable after "
                        "dlclose BUSY\n");
                _exit(9);
            }
        }
        if (wait_host_flag(&finished, 1, 7000) != 0 ||
            wait_host_flag(&dtor_count, 1, 3000) != 0 || dtor_count != 1) {
            fprintf(stderr,
                    "runtime_thread 6.7+6.9 fix: slow worker dtor did not run "
                    "once (finished=%d dtor=%d)\n", finished, dtor_count);
            _exit(10);
        }
        drc = api->dlclose(e, h);
        if (drc != WEFT_OK) {
            fprintf(stderr,
                    "runtime_thread 6.7+6.9 fix: dlclose retry failed rc=%d\n",
                    drc);
            _exit(11);
        }
        if (dtor_count != 1) {
            fprintf(stderr,
                    "runtime_thread 6.7+6.9 fix: TLS dtor count %d after "
                    "final close (expected 1)\n", dtor_count);
            _exit(12);
        }

        /* (b) Engine cleanup BUSY rollback + retry on a second slow worker. */
        h = api->dlopen(e, guest_so, RTLD_NOW);
        if (!h)
            _exit(13);
        spawn_fn = api->dlsym(e, h, "test_spawn_slow_worker");
        add_fn = api->dlsym(e, h, "test_thread_add");
        if (!spawn_fn || !add_fn)
            _exit(14);
        dtor_count = 0;
        started = finished = 0;
        if (call_guest_4(api, e, spawn_fn,
                         (uint64_t)(uintptr_t)&dtor_count,
                         (uint64_t)(uintptr_t)&started,
                         (uint64_t)(uintptr_t)&finished, 3000u,
                         &rax) != WEFT_OK || (int)rax != 0)
            _exit(15);
        if (wait_host_flag(&started, 1, 3000) != 0)
            _exit(16);
        api->cleanup(e); /* void API: must abort with BUSY, not free state */
        {
            int out = 0;
            if (call_guest_ii(api, e, add_fn, 40, 2, &out) != WEFT_OK ||
                out != 42) {
                fprintf(stderr,
                        "runtime_thread 6.7+6.9 fix: engine cleanup BUSY did "
                        "not roll back usable engine state\n");
                _exit(17);
            }
        }
        if (wait_host_flag(&finished, 1, 7000) != 0 ||
            wait_host_flag(&dtor_count, 1, 3000) != 0 || dtor_count != 1) {
            fprintf(stderr,
                    "runtime_thread 6.7+6.9 fix: cleanup retry dtor count=%d "
                    "finished=%d\n", dtor_count, finished);
            _exit(18);
        }
        api->cleanup(e);
        if (dtor_count != 1) {
            fprintf(stderr,
                    "runtime_thread 6.7+6.9 fix: cleanup retry dtor count=%d "
                    "(expected 1)\n", dtor_count);
            _exit(19);
        }
        _exit(rc);
    }
    if (waitpid(pid, &status, 0) != pid)
        return -1;
    if (WIFSIGNALED(status))
        return 1000 + WTERMSIG(status);
    if (WIFEXITED(status))
        return WEXITSTATUS(status);
    return -1;
}

/* Repeated dlopen / NODELETE / needed-dependency final-close TLS cleanup. */
static int run_nonfinal_and_final_dlclose_child(const engine_api *api,
                                                const char *guest_so,
                                                const char *dep_so,
                                                const char *main_so)
{
    pid_t pid = fork();
    int status = 0;
    if (pid < 0)
        return -1;
    if (pid == 0) {
        weft_engine_config cfg;
        weft_engine *e = NULL;
        int out = 0;
        uint64_t rax = 0;

        alarm(25);
        memset(&cfg, 0, sizeof(cfg));
        cfg.struct_size = sizeof(cfg);
        cfg.abi_version = WEFT_ABI_VERSION;
        cfg.dynarec = -1;
        cfg.exit_policy = WEFT_EXIT_LINUX;
        if (api->init(&cfg, &e) != WEFT_OK || !e)
            _exit(2);

        /* repeated dlopen twice: first close must NOT run TLS dtor. */
        void *h1 = api->dlopen(e, guest_so, RTLD_NOW);
        void *h2 = h1 ? api->dlopen(e, guest_so, RTLD_NOW) : NULL;
        if (!h1 || !h2)
            _exit(3);
        void *reg = api->dlsym(e, h1, "test_register_tls_cleanup");
        void *add = api->dlsym(e, h1, "test_thread_add");
        if (!reg || !add)
            _exit(4);
        out = -1;
        if (call_guest_4(api, e, reg, (uint64_t)(uintptr_t)&out, 0, 0, 0,
                         &rax) != WEFT_OK || (int)rax != 0 || out != 0)
            _exit(5);
        if (api->dlclose(e, h1) != WEFT_OK || out != 0) {
            fprintf(stderr,
                    "runtime_thread 6.7+6.9 fix: non-final dlclose ran/dropped "
                    "TLS dtor early (out=%x)\n", out);
            _exit(6);
        }
        {
            int sum = 0;
            if (call_guest_ii(api, e, add, 1, 2, &sum) != WEFT_OK || sum != 3)
                _exit(7);
        }
        if (api->dlclose(e, h2) != WEFT_OK || out != 0x5a5a) {
            fprintf(stderr,
                    "runtime_thread 6.7+6.9 fix: final repeated close did not "
                    "run TLS dtor once (out=%x)\n", out);
            _exit(8);
        }

        /* NODELETE: public dlclose must not run/drop TLS dtor; engine cleanup
         * must still execute it exactly once before unmapping. */
        void *hn = api->dlopen(e, guest_so, RTLD_NOW | RTLD_NODELETE);
        if (!hn)
            _exit(9);
        reg = api->dlsym(e, hn, "test_register_tls_cleanup");
        add = api->dlsym(e, hn, "test_thread_add");
        if (!reg || !add)
            _exit(10);
        out = -1;
        if (call_guest_4(api, e, reg, (uint64_t)(uintptr_t)&out, 0, 0, 0,
                         &rax) != WEFT_OK || (int)rax != 0 || out != 0)
            _exit(11);
        if (api->dlclose(e, hn) != WEFT_OK || out != 0) {
            fprintf(stderr,
                    "runtime_thread 6.7+6.9 fix: NODELETE dlclose ran/dropped "
                    "TLS dtor early (out=%x)\n", out);
            _exit(12);
        }
        {
            int sum = 0;
            if (call_guest_ii(api, e, add, 3, 4, &sum) != WEFT_OK || sum != 7)
                _exit(13);
        }
        api->cleanup(e);
        e = NULL;
        if (out != 0x5a5a) {
            fprintf(stderr,
                    "runtime_thread 6.7+6.9 fix: NODELETE unload TLS dtor "
                    "out=%x\n", out);
            _exit(14);
        }

        /* Needed dependency: closing dep handle while main references it must
         * not run dep TLS dtor; final main close must unload both and run the
         * dep dtor exactly once. */
        if (api->init(&cfg, &e) != WEFT_OK || !e)
            _exit(15);
        void *hd = api->dlopen(e, dep_so, RTLD_NOW);
        void *hm = api->dlopen(e, main_so, RTLD_NOW);
        if (!hd || !hm)
            _exit(16);
        void *dep_reg = api->dlsym(e, hm, "test_dep_register");
        if (!dep_reg)
            _exit(17);
        int dep_count = -1;
        if (call_guest_4(api, e, dep_reg,
                         (uint64_t)(uintptr_t)&dep_count, 0, 0, 0,
                         &rax) != WEFT_OK || (int)rax != 0 || dep_count != 0)
            _exit(18);
        if (api->dlclose(e, hd) != WEFT_OK || dep_count != 0) {
            fprintf(stderr,
                    "runtime_thread 6.7+6.9 fix: dependency non-final close "
                    "ran TLS dtor early (count=%d)\n", dep_count);
            _exit(19);
        }
        if (api->dlclose(e, hm) != WEFT_OK || dep_count != 1) {
            fprintf(stderr,
                    "runtime_thread 6.7+6.9 fix: main final close dependency "
                    "TLS dtor count=%d (expected 1)\n", dep_count);
            _exit(20);
        }
        api->cleanup(e);
        e = NULL;

        /* Main ELF fini registers a TLS dtor belonging to needed dep ELF
         * (cross-ELF back-registration); deferred unmap + rerun must execute
         * it while dep is still mapped. */
        if (api->init(&cfg, &e) != WEFT_OK || !e)
            _exit(21);
        hd = api->dlopen(e, dep_so, RTLD_NOW);
        hm = api->dlopen(e, main_so, RTLD_NOW);
        if (!hd || !hm)
            _exit(22);
        void *set_fini = api->dlsym(e, hm,
                                    "test_main_set_fini_dep_marker");
        if (!set_fini)
            _exit(23);
        dep_count = -1;
        if (call_guest_4(api, e, set_fini,
                         (uint64_t)(uintptr_t)&dep_count, 0, 0, 0,
                         &rax) != WEFT_OK || (int)rax != 0 || dep_count != 0)
            _exit(24);
        if (api->dlclose(e, hd) != WEFT_OK || dep_count != 0)
            _exit(25);
        if (api->dlclose(e, hm) != WEFT_OK || dep_count != 1) {
            fprintf(stderr,
                    "runtime_thread 6.9 fix: cross-ELF fini dep TLS dtor "
                    "count=%d (expected 1)\n", dep_count);
            _exit(26);
        }
        api->cleanup(e);
        _exit(0);
    }
    if (waitpid(pid, &status, 0) != pid)
        return -1;
    if (WIFSIGNALED(status))
        return 1000 + WTERMSIG(status);
    if (WIFEXITED(status))
        return WEXITSTATUS(status);
    return -1;
}

/* Owned guarded-stack branch of pthread_create failure rollback. */
static int run_failed_guarded_cleanup_child(const engine_api *api,
                                            const char *guest_so)
{
    pid_t pid = fork();
    int status = 0;
    if (pid < 0)
        return -1;
    if (pid == 0) {
        weft_engine_config cfg;
        weft_engine *e = NULL;
        void *h = NULL;
        void *fn_fail = NULL, *fn_ok = NULL;
        struct rlimit old_lim, low_lim;
        uint64_t rax = 0;
        int rc = 0;

        alarm(25);
        memset(&cfg, 0, sizeof(cfg));
        cfg.struct_size = sizeof(cfg);
        cfg.abi_version = WEFT_ABI_VERSION;
        cfg.dynarec = -1;
        cfg.exit_policy = WEFT_EXIT_LINUX;
        if (api->init(&cfg, &e) != WEFT_OK || !e)
            _exit(2);
        h = api->dlopen(e, guest_so, RTLD_NOW);
        if (!h)
            _exit(3);
        fn_fail = api->dlsym(e, h, "test_failed_create_guarded");
        fn_ok = api->dlsym(e, h, "test_huge_stack");
        if (!fn_fail || !fn_ok)
            _exit(4);
        if (getrlimit(RLIMIT_AS, &old_lim) != 0)
            _exit(5);
        long long baseline = proc_vm_size_bytes();
        if (baseline <= 0)
            _exit(6);
        low_lim = old_lim;
        /* 64MiB guest guarded stack succeeds; second 64MiB host stack fails
         * with ~32MiB headroom under this limit. */
        low_lim.rlim_cur = (rlim_t)baseline + (rlim_t)(96u * 1024u * 1024u);
        if (old_lim.rlim_max != RLIM_INFINITY &&
            low_lim.rlim_cur > old_lim.rlim_max)
            low_lim.rlim_cur = old_lim.rlim_max;
        if (low_lim.rlim_cur <= (rlim_t)baseline)
            _exit(7);
        for (int i = 0; i < 3 && rc == 0; ++i) {
            int ran = -1;
            if (setrlimit(RLIMIT_AS, &low_lim) != 0)
                _exit(8);
            if (call_guest_4(api, e, fn_fail,
                             (uint64_t)(uintptr_t)&ran, 0, 0, 0,
                             &rax) != WEFT_OK) {
                rc = 9;
                break;
            }
            (void)setrlimit(RLIMIT_AS, &old_lim);
            int create_rc = (int)rax;
            if (create_rc == 0 || ran != 0) {
                fprintf(stderr,
                        "runtime_thread 6.7+6.9 fix: guarded-stack failure "
                        "unexpectedly succeeded (rc=%d ran=%d)\n",
                        create_rc, ran);
                rc = 10;
                break;
            }
            long long after = proc_vm_size_bytes();
            if (after <= 0 || after > baseline + 8LL * 1024LL * 1024LL) {
                fprintf(stderr,
                        "runtime_thread 6.7+6.9 fix: guarded-stack failure "
                        "leaked VM (baseline=%lld after=%lld)\n",
                        baseline, after);
                rc = 11;
                break;
            }
        }
        (void)setrlimit(RLIMIT_AS, &old_lim);
        if (rc == 0) {
            uint64_t r = 0;
            if (call_guest_4(api, e, fn_ok,
                             (uint64_t)2u * 1024u * 1024u, 0, 0, 0,
                             &r) != WEFT_OK || (int)r != 0) {
                fprintf(stderr,
                        "runtime_thread 6.7+6.9 fix: thread create after "
                        "guarded failure failed rc=%d\n", (int)r);
                rc = 12;
            }
        }
        api->cleanup(e);
        _exit(rc);
    }
    if (waitpid(pid, &status, 0) != pid)
        return -1;
    if (WIFSIGNALED(status))
        return 1000 + WTERMSIG(status);
    if (WIFEXITED(status))
        return WEXITSTATUS(status);
    return -1;
}

/* DSO fini/destructor registers its own TLS destructor; must run after fini
 * and before unmap (both explicit dlclose and engine cleanup closeAll path). */
static int run_fini_tls_cleanup_child(const engine_api *api,
                                      const char *guest_so)
{
    pid_t pid = fork();
    int status = 0;
    if (pid < 0)
        return -1;
    if (pid == 0) {
        weft_engine_config cfg;
        weft_engine *e = NULL;
        void *h = NULL;
        void *fn = NULL;
        uint64_t rax = 0;
        int marker = -1;
        alarm(20);
        memset(&cfg, 0, sizeof(cfg));
        cfg.struct_size = sizeof(cfg);
        cfg.abi_version = WEFT_ABI_VERSION;
        cfg.dynarec = -1;
        cfg.exit_policy = WEFT_EXIT_LINUX;

        if (api->init(&cfg, &e) != WEFT_OK || !e)
            _exit(2);
        h = api->dlopen(e, guest_so, RTLD_NOW);
        if (!h)
            _exit(3);
        fn = api->dlsym(e, h, "test_register_dtor_in_fini");
        if (!fn)
            _exit(4);
        if (call_guest_4(api, e, fn, (uint64_t)(uintptr_t)&marker, 0, 0, 0,
                         &rax) != WEFT_OK || (int)rax != 0 || marker != 0)
            _exit(5);
        if (api->dlclose(e, h) != WEFT_OK)
            _exit(6);
        if (marker != 1) {
            fprintf(stderr,
                    "runtime_thread 6.9 fix: fini-registered TLS dtor marker=%d "
                    "after dlclose (expected 1)\n", marker);
            _exit(7);
        }
        api->cleanup(e);
        if (marker != 1)
            _exit(8);

        e = NULL;
        h = NULL;
        if (api->init(&cfg, &e) != WEFT_OK || !e)
            _exit(9);
        h = api->dlopen(e, guest_so, RTLD_NOW);
        if (!h)
            _exit(10);
        fn = api->dlsym(e, h, "test_register_dtor_in_fini");
        if (!fn)
            _exit(11);
        marker = -1;
        if (call_guest_4(api, e, fn, (uint64_t)(uintptr_t)&marker, 0, 0, 0,
                         &rax) != WEFT_OK || (int)rax != 0 || marker != 0)
            _exit(12);
        api->cleanup(e); /* closeAllDLOpened path */
        if (marker != 1) {
            fprintf(stderr,
                    "runtime_thread 6.9 fix: fini-registered TLS dtor marker=%d "
                    "after engine cleanup (expected 1)\n", marker);
            _exit(13);
        }
        _exit(0);
    }
    if (waitpid(pid, &status, 0) != pid)
        return -1;
    if (WIFSIGNALED(status))
        return 1000 + WTERMSIG(status);
    if (WIFEXITED(status))
        return WEXITSTATUS(status);
    return -1;
}

/* STB_GNU_UNIQUE DSO: public dlclose must not execute/remove TLS dtor early;
 * final engine cleanup executes it exactly once. */
static int run_gnuunique_tls_child(const engine_api *api,
                                   const char *gnuunique_so)
{
    pid_t pid = fork();
    int status = 0;
    if (pid < 0)
        return -1;
    if (pid == 0) {
        weft_engine_config cfg;
        weft_engine *e = NULL;
        void *h = NULL;
        void *reg = NULL, *val = NULL;
        uint64_t rax = 0;
        int marker = -1;
        alarm(20);
        memset(&cfg, 0, sizeof(cfg));
        cfg.struct_size = sizeof(cfg);
        cfg.abi_version = WEFT_ABI_VERSION;
        cfg.dynarec = -1;
        cfg.exit_policy = WEFT_EXIT_LINUX;
        if (api->init(&cfg, &e) != WEFT_OK || !e)
            _exit(2);
        h = api->dlopen(e, gnuunique_so, RTLD_NOW);
        if (!h)
            _exit(3);
        reg = api->dlsym(e, h, "test_unique_register");
        val = api->dlsym(e, h, "test_unique_value");
        if (!reg || !val)
            _exit(4);
        {
            weft_guest_regs r;
            memset(&r, 0, sizeof(r));
            r.rflags = 0x202;
            if (api->call(e, val, &r) != WEFT_OK || (int)r.rax != 42)
                _exit(5);
        }
        if (call_guest_4(api, e, reg, (uint64_t)(uintptr_t)&marker, 0, 0, 0,
                         &rax) != WEFT_OK || (int)rax != 0 || marker != 0)
            _exit(6);
        if (api->dlclose(e, h) != WEFT_OK)
            _exit(7);
        if (marker != 0) {
            fprintf(stderr,
                    "runtime_thread 6.9 fix: GNU_UNIQUE dlclose ran TLS dtor "
                    "early (marker=%d)\n", marker);
            _exit(8);
        }
        {
            weft_guest_regs r;
            memset(&r, 0, sizeof(r));
            r.rflags = 0x202;
            if (api->call(e, val, &r) != WEFT_OK || (int)r.rax != 42) {
                fprintf(stderr,
                        "runtime_thread 6.9 fix: GNU_UNIQUE DSO unmapped on "
                        "public dlclose\n");
                _exit(9);
            }
        }
        api->cleanup(e);
        if (marker != 1) {
            fprintf(stderr,
                    "runtime_thread 6.9 fix: GNU_UNIQUE unload TLS dtor "
                    "marker=%d (expected 1)\n", marker);
            _exit(10);
        }
        _exit(0);
    }
    if (waitpid(pid, &status, 0) != pid)
        return -1;
    if (WIFSIGNALED(status))
        return 1000 + WTERMSIG(status);
    if (WIFEXITED(status))
        return WEXITSTATUS(status);
    return -1;
}

struct active_call_ctx {
    const engine_api *api;
    weft_engine *e;
    void *fn;
    volatile int *started;
    int ms;
    long ret;
    int call_rc;
};

static void *active_call_worker(void *opaque)
{
    struct active_call_ctx *a = (struct active_call_ctx *)opaque;
    weft_guest_regs r;
    memset(&r, 0, sizeof(r));
    r.rdi = (uint64_t)(a->ms > 0 ? a->ms : 3000);
    r.rsi = (uint64_t)(uintptr_t)a->started;
    r.rflags = 0x202;
    a->call_rc = a->api->call(a->e, a->fn, &r);
    a->ret = (long)r.rax;
    return NULL;
}

static const engine_api *g_ucb_api = NULL;
static weft_engine *g_ucb_e = NULL;
static void *g_ucb_add = NULL;
static void *g_ucb_bridge = NULL;
static int g_ucb_cb_count = 0;
static int g_ucb_last_arg = -1;
static int g_ucb_last_ret = -1;
static int g_ucb_nested_ret = -1;
static int g_ucb_nested_calls = 0;
static pthread_mutex_t g_ucb_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_ucb_cv = PTHREAD_COND_INITIALIZER;
static int g_ucb_block_enabled = 0;
static int g_ucb_entered = 0;
static int g_ucb_release = 0;
static void *g_ucb_reentrant_handle = NULL;
static void *g_ucb_reentrant_handle2 = NULL;
static int g_ucb_reentrant_rc = -999;
static int g_ucb_reentrant_rc2 = -999;

static int unit_host_cb(int x)
{
    if (g_ucb_block_enabled) {
        if (g_ucb_reentrant_handle && g_ucb_api && g_ucb_e) {
            void *rh = g_ucb_reentrant_handle;
            g_ucb_reentrant_handle = NULL;
            g_ucb_reentrant_rc = g_ucb_api->dlclose(g_ucb_e, rh);
        }
        if (g_ucb_reentrant_handle2 && g_ucb_api && g_ucb_e) {
            void *rh = g_ucb_reentrant_handle2;
            g_ucb_reentrant_handle2 = NULL;
            g_ucb_reentrant_rc2 = g_ucb_api->dlclose(g_ucb_e, rh);
        }
        pthread_mutex_lock(&g_ucb_mu);
        g_ucb_entered = 1;
        pthread_cond_broadcast(&g_ucb_cv);
        while (!g_ucb_release)
            pthread_cond_wait(&g_ucb_cv, &g_ucb_mu);
        pthread_mutex_unlock(&g_ucb_mu);
    }
    g_ucb_cb_count++;
    g_ucb_last_arg = x;
    if (g_ucb_api && g_ucb_e && g_ucb_add) {
        weft_guest_regs r;
        memset(&r, 0, sizeof(r));
        r.rdi = 3;
        r.rsi = 4;
        r.rflags = 0x202;
        if (g_ucb_api->call(g_ucb_e, g_ucb_add, &r) == WEFT_OK) {
            g_ucb_nested_ret = (int)r.rax;
            g_ucb_nested_calls++;
        }
    }
    g_ucb_last_ret = x + 1;
    return g_ucb_last_ret;
}

static int unit_symbol_resolver(void *user, const char *name,
                                const char *requester,
                                weft_symbol_kind kind, uintptr_t *out_addr,
                                uintptr_t *out_end, size_t *out_size,
                                char *errbuf, size_t errlen)
{
    (void)user;
    (void)requester;
    (void)kind;
    (void)out_end;
    (void)out_size;
    (void)errbuf;
    (void)errlen;
    if (name && strcmp(name, "probe_host_cb") == 0 && g_ucb_bridge) {
        if (out_addr)
            *out_addr = (uintptr_t)g_ucb_bridge;
        return WEFT_OK;
    }
    return WEFT_ERR_NOT_FOUND;
}

static void reset_unit_cb_state(const engine_api *api, weft_engine *e,
                                void *add)
{
    g_ucb_api = api;
    g_ucb_e = e;
    g_ucb_add = add;
    g_ucb_cb_count = 0;
    g_ucb_last_arg = -1;
    g_ucb_last_ret = -1;
    g_ucb_nested_ret = -1;
    g_ucb_nested_calls = 0;
    pthread_mutex_lock(&g_ucb_mu);
    g_ucb_block_enabled = 0;
    g_ucb_entered = 0;
    g_ucb_release = 0;
    g_ucb_reentrant_handle = NULL;
    g_ucb_reentrant_handle2 = NULL;
    g_ucb_reentrant_rc = -999;
    g_ucb_reentrant_rc2 = -999;
    pthread_mutex_unlock(&g_ucb_mu);
}

struct unit_iso_arg {
    const engine_api *api;
    weft_engine *e;
    const char *target_path;
    const char *other_path;
    void *other_handle;
    void *target_entry;
    int target_open_rejected;
    int target_sym_rejected;
    int other_sym_ok;
    int other_open_ok;
    void *other_open_handle;
    int target_root_rc;
    uint64_t target_root_rax;
};

static void *unit_iso_worker(void *opaque)
{
    struct unit_iso_arg *a = (struct unit_iso_arg *)opaque;
    void *h;
    void *p;

    pthread_mutex_lock(&g_ucb_mu);
    while (!g_ucb_entered)
        pthread_cond_wait(&g_ucb_cv, &g_ucb_mu);
    pthread_mutex_unlock(&g_ucb_mu);

    h = a->api->dlopen(a->e, a->target_path, RTLD_NOW);
    a->target_open_rejected = (h == NULL);
    if (h)
        (void)a->api->dlclose(a->e, h);
    p = a->api->dlsym(a->e, NULL, "target_fn");
    a->target_sym_rejected = (p == NULL);
    p = a->api->dlsym(a->e, a->other_handle, "test_thread_add");
    a->other_sym_ok = (p != NULL);
    h = a->api->dlopen(a->e, a->other_path, RTLD_NOW);
    a->other_open_ok = (h != NULL);
    a->other_open_handle = h;
    if (a->target_entry) {
        weft_guest_regs r;
        memset(&r, 0, sizeof(r));
        r.rdi = 1;
        r.rax = 123;
        r.rflags = 0x202;
        a->target_root_rc = a->api->call(a->e, a->target_entry, &r);
        a->target_root_rax = r.rax;
    }

    pthread_mutex_lock(&g_ucb_mu);
    g_ucb_release = 1;
    pthread_cond_broadcast(&g_ucb_cv);
    pthread_mutex_unlock(&g_ucb_mu);
    return NULL;
}

static int run_callback_reservation_unit_child(const engine_api *api,
                                               const char *cb_so,
                                               const char *other_so)
{
    pid_t pid = fork();
    int status = 0;
    if (pid < 0)
        return -1;
    if (pid == 0) {
        weft_engine_config cfg;
        weft_engine *e = NULL;
        void *h = NULL, *add = NULL, *reg = NULL;
        int timeout_ms = 2000;
        alarm(30);
        memset(&cfg, 0, sizeof(cfg));
        cfg.struct_size = sizeof(cfg);
        cfg.abi_version = WEFT_ABI_VERSION;
        cfg.dynarec = -1;
        cfg.exit_policy = WEFT_EXIT_LINUX;

        /* (1) active call sleep 500ms then host_cb(7)->8 with nested guest
         * call allowed during dlclose reservation/wait. */
        if (api->init(&cfg, &e) != WEFT_OK || !e)
            _exit(2);
        g_ucb_bridge = api->make_bridge(e, (const void *)unit_host_cb, "iFi", 1);
        if (!g_ucb_bridge)
            _exit(3);
        if (api->set_resolver(e, (void *)unit_symbol_resolver, NULL) != WEFT_OK)
            _exit(4);
        h = api->dlopen(e, cb_so, RTLD_NOW);
        if (!h)
            _exit(5);
        add = api->dlsym(e, h, "guest_cb_add");
        void *sleep_fn = api->dlsym(e, h, "guest_sleep_then_host_cb");
        if (!add || !sleep_fn)
            _exit(6);
        reset_unit_cb_state(api, e, add);
        struct active_call_ctx ac;
        memset(&ac, 0, sizeof(ac));
        ac.api = api;
        ac.e = e;
        ac.fn = sleep_fn;
        ac.started = &(volatile int){0};
        ac.ms = 500;
        pthread_t tid;
        if (pthread_create(&tid, NULL, active_call_worker, &ac) != 0)
            _exit(7);
        if (wait_host_flag(ac.started, 1, 3000) != 0)
            _exit(8);
        if (api->dlclose(e, h) != WEFT_OK)
            _exit(9);
        pthread_join(tid, NULL);
        if (ac.call_rc != WEFT_OK || ac.ret != 8 || g_ucb_cb_count != 1 ||
            g_ucb_last_arg != 7 || g_ucb_last_ret != 8 ||
            g_ucb_nested_calls != 1 || g_ucb_nested_ret != 7) {
            fprintf(stderr,
                    "runtime_thread 6.7 fix: active callback reservation "
                    "ret=%ld cb=%d nested=%d/%d\n",
                    ac.ret, g_ucb_cb_count, g_ucb_nested_calls,
                    g_ucb_nested_ret);
            _exit(10);
        }
        api->cleanup(e);

        /* (2) fini destructor calls host_cb(5)->6 + nested guest call during
         * explicit dlclose. */
        e = NULL;
        h = add = reg = NULL;
        if (api->init(&cfg, &e) != WEFT_OK || !e)
            _exit(11);
        g_ucb_bridge = api->make_bridge(e, (const void *)unit_host_cb, "iFi", 1);
        if (!g_ucb_bridge ||
            api->set_resolver(e, (void *)unit_symbol_resolver, NULL) != WEFT_OK)
            _exit(12);
        h = api->dlopen(e, cb_so, RTLD_NOW);
        if (!h)
            _exit(13);
        add = api->dlsym(e, h, "guest_cb_add");
        reg = api->dlsym(e, h, "guest_register_fini_host_cb");
        if (!add || !reg)
            _exit(14);
        reset_unit_cb_state(api, e, add);
        int marker = -1;
        uint64_t rax = 0;
        if (call_guest_4(api, e, reg, (uint64_t)(uintptr_t)&marker, 0, 0, 0,
                         &rax) != WEFT_OK || marker != 0)
            _exit(15);
        if (api->dlclose(e, h) != WEFT_OK)
            _exit(16);
        if (marker != 6 || g_ucb_cb_count != 1 || g_ucb_last_arg != 5 ||
            g_ucb_last_ret != 6 || g_ucb_nested_calls != 1 ||
            g_ucb_nested_ret != 7) {
            fprintf(stderr,
                    "runtime_thread 6.7 fix: fini host callback marker=%d "
                    "cb=%d nested=%d/%d\n",
                    marker, g_ucb_cb_count, g_ucb_nested_calls,
                    g_ucb_nested_ret);
            _exit(17);
        }
        api->cleanup(e);

        /* (3) TLS dtor calls host_cb + nested guest call during engine
         * cleanup closeAll path. */
        e = NULL;
        h = add = reg = NULL;
        if (api->init(&cfg, &e) != WEFT_OK || !e)
            _exit(18);
        g_ucb_bridge = api->make_bridge(e, (const void *)unit_host_cb, "iFi", 1);
        if (!g_ucb_bridge ||
            api->set_resolver(e, (void *)unit_symbol_resolver, NULL) != WEFT_OK)
            _exit(19);
        h = api->dlopen(e, cb_so, RTLD_NOW);
        if (!h)
            _exit(20);
        add = api->dlsym(e, h, "guest_cb_add");
        reg = api->dlsym(e, h, "guest_register_tls_host_cb");
        if (!add || !reg)
            _exit(21);
        reset_unit_cb_state(api, e, add);
        marker = -1;
        rax = 0;
        if (call_guest_4(api, e, reg, (uint64_t)(uintptr_t)&marker, 0, 0, 0,
                         &rax) != WEFT_OK || marker != 0)
            _exit(22);
        api->cleanup(e);
        if (marker != 6 || g_ucb_cb_count != 1 || g_ucb_last_arg != 5 ||
            g_ucb_last_ret != 6 || g_ucb_nested_calls != 1 ||
            g_ucb_nested_ret != 7) {
            fprintf(stderr,
                    "runtime_thread 6.7 fix: TLS host callback marker=%d cb=%d "
                    "nested=%d/%d\n",
                    marker, g_ucb_cb_count, g_ucb_nested_calls,
                    g_ucb_nested_ret);
            _exit(23);
        }

        /* (4) During a blocking fini host callback, engine-level dlopen of the
         * unloading target path and global dlsym must fail closed; another
         * handle/path still resolves/opens; after callback target reloads. */
        e = NULL;
        h = add = reg = NULL;
        if (api->init(&cfg, &e) != WEFT_OK || !e)
            _exit(24);
        g_ucb_bridge = api->make_bridge(e, (const void *)unit_host_cb, "iFi", 1);
        if (!g_ucb_bridge ||
            api->set_resolver(e, (void *)unit_symbol_resolver, NULL) != WEFT_OK)
            _exit(25);
        h = api->dlopen(e, cb_so, RTLD_NOW | RTLD_GLOBAL);
        if (!h)
            _exit(26);
        void *other = api->dlopen(e, other_so, RTLD_NOW);
        void *other2 = api->dlopen(e, other_so, RTLD_NOW);
        if (!other || !other2 || other != other2)
            _exit(27);
        add = api->dlsym(e, h, "guest_cb_add");
        reg = api->dlsym(e, h, "guest_register_fini_host_cb");
        void *target_entry = api->dlsym(e, h, "target_fn");
        void *other_add = api->dlsym(e, other, "test_thread_add");
        if (!add || !reg || !target_entry || !other_add)
            _exit(28);
        reset_unit_cb_state(api, e, add);
        marker = -1;
        rax = 0;
        if (call_guest_4(api, e, reg, (uint64_t)(uintptr_t)&marker, 0, 0, 0,
                         &rax) != WEFT_OK || marker != 0)
            _exit(29);
        pthread_mutex_lock(&g_ucb_mu);
        g_ucb_block_enabled = 1;
        g_ucb_entered = 0;
        g_ucb_release = 0;
        g_ucb_reentrant_handle = h;
        g_ucb_reentrant_handle2 = other;
        g_ucb_reentrant_rc = -999;
        g_ucb_reentrant_rc2 = -999;
        pthread_mutex_unlock(&g_ucb_mu);
        struct unit_iso_arg iso;
        memset(&iso, 0, sizeof(iso));
        iso.api = api;
        iso.e = e;
        iso.target_path = cb_so;
        iso.other_path = other_so;
        iso.other_handle = other;
        iso.target_entry = target_entry;
        iso.target_root_rc = WEFT_OK;
        iso.target_root_rax = 0;
        pthread_t iso_tid;
        if (pthread_create(&iso_tid, NULL, unit_iso_worker, &iso) != 0)
            _exit(30);
        if (api->dlclose(e, h) != WEFT_OK) {
            pthread_mutex_lock(&g_ucb_mu);
            g_ucb_release = 1;
            pthread_cond_broadcast(&g_ucb_cv);
            pthread_mutex_unlock(&g_ucb_mu);
            pthread_join(iso_tid, NULL);
            _exit(31);
        }
        pthread_join(iso_tid, NULL);
        if (!iso.target_open_rejected || !iso.target_sym_rejected ||
            !iso.other_sym_ok || !iso.other_open_ok || marker != 6 ||
            g_ucb_cb_count != 1 || g_ucb_reentrant_rc != WEFT_ERR_BUSY ||
            g_ucb_reentrant_rc2 != WEFT_ERR_BUSY ||
            iso.target_root_rc == WEFT_OK || iso.target_root_rax == 11) {
            fprintf(stderr,
                    "runtime_thread 6.9 fix: unloading isolation/reentry "
                    "open_rej=%d sym_rej=%d other_sym=%d other_open=%d "
                    "marker=%d cb=%d reentrant_rc=%d reentrant_rc2=%d "
                    "root_rc=%d root_rax=%llu\n",
                    iso.target_open_rejected, iso.target_sym_rejected,
                    iso.other_sym_ok, iso.other_open_ok, marker,
                    g_ucb_cb_count, g_ucb_reentrant_rc,
                    g_ucb_reentrant_rc2, iso.target_root_rc,
                    (unsigned long long)iso.target_root_rax);
            _exit(32);
        }
        {
            int out = 0;
            if (call_guest_ii(api, e, other_add, 20, 22, &out) != WEFT_OK ||
                out != 42)
                _exit(36);
        }
        /* Reentrant nelfs==0 close must not consume B's refcount; helper
         * opened one extra ref, then the two initial refs close normally. */
        if (iso.other_open_handle &&
            api->dlclose(e, iso.other_open_handle) != WEFT_OK)
            _exit(33);
        {
            int out = 0;
            if (call_guest_ii(api, e, other_add, 20, 22, &out) != WEFT_OK ||
                out != 42)
                _exit(37);
        }
        if (api->dlclose(e, other) != WEFT_OK)
            _exit(38);
        {
            int out = 0;
            if (call_guest_ii(api, e, other_add, 20, 22, &out) != WEFT_OK ||
                out != 42)
                _exit(39);
        }
        if (api->dlclose(e, other) != WEFT_OK)
            _exit(40);
        void *fresh = api->dlopen(e, cb_so, RTLD_NOW);
        void *fresh_fn = fresh ? api->dlsym(e, fresh, "target_fn") : NULL;
        int out_val = 0;
        if (!fresh || !fresh_fn ||
            call_guest_ii(api, e, fresh_fn, 5, 0, &out_val) != WEFT_OK ||
            out_val != 15)
            _exit(34);
        if (api->dlclose(e, fresh) != WEFT_OK)
            _exit(35);
        api->cleanup(e);
        (void)timeout_ms;
        _exit(0);
    }
    if (waitpid(pid, &status, 0) != pid)
        return -1;
    if (WIFSIGNALED(status))
        return 1000 + WTERMSIG(status);
    if (WIFEXITED(status))
        return WEXITSTATUS(status);
    return -1;
}

struct unit_cancel_arg {
    const engine_api *api;
    weft_engine *e;
    void *handle;
    int req;
    int rc;
};

static void *unit_cancel_worker(void *opaque)
{
    struct unit_cancel_arg *a = (struct unit_cancel_arg *)opaque;
    int timeout = 2000;
    a->rc = a->api->dlinfo(a->e, a->handle, a->req, &timeout);
    return NULL;
}

struct unit_nonowner_dlopen_arg {
    const engine_api *api;
    weft_engine *e;
    const char *path;
    void *handle;
};

static void *unit_nonowner_dlopen_worker(void *opaque)
{
    struct unit_nonowner_dlopen_arg *a =
        (struct unit_nonowner_dlopen_arg *)opaque;
    a->handle = a->api->dlopen(a->e, a->path, RTLD_NOW);
    return NULL;
}

/* reservation must be released on all engine dlclose exits (non-final after
 * concurrent dlopen, and fail-closed helper errors/OOM). */
static int run_reservation_release_child(const engine_api *api,
                                         const char *guest_so)
{
    pid_t pid = fork();
    int status = 0;
    if (pid < 0)
        return -1;
    if (pid == 0) {
        enum {
            DI_PREFLIGHT_DLCLOSE = 0x57454602,
            DI_CANCEL_DLCLOSE = 0x57454603,
            DI_PREFLIGHT_UNLOAD = 0x57454601,
            DI_CANCEL_UNLOAD = 0x57454604
        };
        weft_engine_config cfg;
        weft_engine *e = NULL;
        void *h = NULL, *add = NULL;
        int timeout = 2000;
        uint64_t rax = 0;
        alarm(20);
        memset(&cfg, 0, sizeof(cfg));
        cfg.struct_size = sizeof(cfg);
        cfg.abi_version = WEFT_ABI_VERSION;
        cfg.dynarec = -1;
        cfg.exit_policy = WEFT_EXIT_LINUX;
        if (api->init(&cfg, &e) != WEFT_OK || !e)
            _exit(2);
        h = api->dlopen(e, guest_so, RTLD_NOW);
        if (!h)
            _exit(3);
        add = api->dlsym(e, h, "test_thread_add");
        if (!add)
            _exit(4);
        /* Preflight reservation then concurrent dlopen changes refcount =>
         * engine dlclose computes empty final set and must release reservation. */
        if (api->dlinfo(e, h, DI_PREFLIGHT_DLCLOSE, &timeout) != WEFT_OK)
            _exit(5);
        void *h2 = api->dlopen(e, guest_so, RTLD_NOW);
        if (!h2)
            _exit(6);
        if (api->dlclose(e, h) != WEFT_OK)
            _exit(7);
        int out = 0;
        if (call_guest_ii(api, e, add, 2, 3, &out) != WEFT_OK || out != 5) {
            fprintf(stderr,
                    "runtime_thread 6.7 fix: reservation leaked after "
                    "non-final dlclose\n");
            _exit(8);
        }
        /* OOM fail-closed: preflight returns NOMEM, no reservation leak. */
        if (api->dlinfo(e, h2, DI_CANCEL_DLCLOSE, &timeout) != WEFT_OK)
            _exit(9);
        setenv("WEFT_TEST_FORCE_OOM_DLCLOSE_FINAL_ELFS", "1", 1);
        int oom_rc = api->dlclose(e, h2);
        unsetenv("WEFT_TEST_FORCE_OOM_DLCLOSE_FINAL_ELFS");
        if (oom_rc != WEFT_ERR_NOMEM) {
            fprintf(stderr,
                    "runtime_thread 6.7 fix: final_elfs OOM returned %d "
                    "(expected NOMEM)\n", oom_rc);
            _exit(10);
        }
        out = 0;
        if (call_guest_ii(api, e, add, 4, 5, &out) != WEFT_OK || out != 9)
            _exit(11);
        if (api->dlclose(e, h2) != WEFT_OK)
            _exit(12);
        /* Unload preflight reservation rejects new root calls; cancel restores
         * them; a reserved cleanup commits and clears the gate. */
        h = api->dlopen(e, guest_so, RTLD_NOW);
        if (!h)
            _exit(13);
        add = api->dlsym(e, h, "test_thread_add");
        if (!add)
            _exit(14);
        if (api->dlinfo(e, (void *)1, DI_PREFLIGHT_UNLOAD, &timeout) != WEFT_OK)
            _exit(15);
        out = 0;
        if (call_guest_ii(api, e, add, 1, 1, &out) == WEFT_OK) {
            fprintf(stderr,
                    "runtime_thread 6.7 fix: new root call entered while unload "
                    "reservation active\n");
            _exit(16);
        }
        struct unit_cancel_arg uca;
        memset(&uca, 0, sizeof(uca));
        uca.api = api;
        uca.e = e;
        uca.handle = (void *)1;
        uca.req = DI_CANCEL_UNLOAD;
        uca.rc = WEFT_OK;
        pthread_t uctid;
        if (pthread_create(&uctid, NULL, unit_cancel_worker, &uca) != 0)
            _exit(63);
        pthread_join(uctid, NULL);
        if (uca.rc == WEFT_OK) {
            fprintf(stderr,
                    "runtime_thread 6.9 fix: cross-thread CANCEL_UNLOAD "
                    "succeeded\n");
            _exit(64);
        }
        out = 0;
        if (call_guest_ii(api, e, add, 1, 1, &out) == WEFT_OK) {
            fprintf(stderr,
                    "runtime_thread 6.9 fix: cross-thread cancel cleared "
                    "unload reservation\n");
            _exit(65);
        }
        if (api->dlinfo(e, (void *)1, DI_CANCEL_UNLOAD, &timeout) != WEFT_OK)
            _exit(17);
        out = 0;
        if (call_guest_ii(api, e, add, 1, 1, &out) != WEFT_OK || out != 2)
            _exit(18);
        if (api->dlinfo(e, (void *)1, DI_PREFLIGHT_UNLOAD, &timeout) != WEFT_OK)
            _exit(19);
        api->cleanup(e);
        (void)rax;
        _exit(0);
    }
    if (waitpid(pid, &status, 0) != pid)
        return -1;
    if (WIFSIGNALED(status))
        return 1000 + WTERMSIG(status);
    if (WIFEXITED(status))
        return WEXITSTATUS(status);
    return -1;
}

/* Other host thread executing a guest call (nanosleep stub) while main
 * dlclose/cleanup: must return BUSY without unmapping DSO; retry succeeds. */
static int run_active_call_busy_child(const engine_api *api,
                                      const char *guest_so)
{
    pid_t pid = fork();
    int status = 0;
    if (pid < 0)
        return -1;
    if (pid == 0) {
        weft_engine_config cfg;
        weft_engine *e = NULL;
        void *h = NULL, *sleep_fn = NULL, *add_fn = NULL;
        volatile int started = 0;
        struct active_call_ctx ac;
        pthread_t tid;
        int rc = 0;
        alarm(30);
        memset(&cfg, 0, sizeof(cfg));
        cfg.struct_size = sizeof(cfg);
        cfg.abi_version = WEFT_ABI_VERSION;
        cfg.dynarec = -1;
        cfg.exit_policy = WEFT_EXIT_LINUX;
        if (api->init(&cfg, &e) != WEFT_OK || !e)
            _exit(2);
        h = api->dlopen(e, guest_so, RTLD_NOW);
        if (!h)
            _exit(3);
        sleep_fn = api->dlsym(e, h, "test_sleep_with_start");
        add_fn = api->dlsym(e, h, "test_thread_add");
        if (!sleep_fn || !add_fn)
            _exit(4);
        memset(&ac, 0, sizeof(ac));
        ac.api = api;
        ac.e = e;
        ac.fn = sleep_fn;
        ac.started = &started;
        if (pthread_create(&tid, NULL, active_call_worker, &ac) != 0)
            _exit(5);
        if (wait_host_flag(&started, 1, 3000) != 0)
            _exit(6);
        int drc = api->dlclose(e, h);
        if (drc != WEFT_ERR_BUSY) {
            fprintf(stderr,
                    "runtime_thread 6.9 fix: dlclose during active guest call "
                    "returned %d (expected BUSY)\n", drc);
            _exit(7);
        }
        {
            int out = 0;
            if (call_guest_ii(api, e, add_fn, 20, 1, &out) != WEFT_OK ||
                out != 21) {
                fprintf(stderr,
                        "runtime_thread 6.9 fix: handle unusable after active "
                        "call BUSY\n");
                _exit(8);
            }
        }
        pthread_join(tid, NULL);
        if (ac.call_rc != WEFT_OK || ac.ret != 321) {
            fprintf(stderr,
                    "runtime_thread 6.9 fix: active call result rc=%d ret=%ld\n",
                    ac.call_rc, ac.ret);
            _exit(9);
        }
        if (api->dlclose(e, h) != WEFT_OK)
            _exit(10);
        api->cleanup(e);

        /* Engine cleanup with active guest call must BUSY-rollback. */
        e = NULL;
        h = NULL;
        sleep_fn = add_fn = NULL;
        started = 0;
        if (api->init(&cfg, &e) != WEFT_OK || !e)
            _exit(11);
        h = api->dlopen(e, guest_so, RTLD_NOW);
        if (!h)
            _exit(12);
        sleep_fn = api->dlsym(e, h, "test_sleep_with_start");
        add_fn = api->dlsym(e, h, "test_thread_add");
        if (!sleep_fn || !add_fn)
            _exit(13);
        memset(&ac, 0, sizeof(ac));
        ac.api = api;
        ac.e = e;
        ac.fn = sleep_fn;
        ac.started = &started;
        if (pthread_create(&tid, NULL, active_call_worker, &ac) != 0)
            _exit(14);
        if (wait_host_flag(&started, 1, 3000) != 0)
            _exit(15);
        api->cleanup(e); /* must abort BUSY and preserve usable engine */
        {
            int out = 0;
            if (call_guest_ii(api, e, add_fn, 30, 5, &out) != WEFT_OK ||
                out != 35) {
                fprintf(stderr,
                        "runtime_thread 6.9 fix: engine cleanup active-call "
                        "BUSY did not roll back\n");
                _exit(16);
            }
        }
        pthread_join(tid, NULL);
        if (ac.call_rc != WEFT_OK || ac.ret != 321)
            _exit(17);
        api->cleanup(e);
        _exit(rc);
    }
    if (waitpid(pid, &status, 0) != pid)
        return -1;
    if (WIFSIGNALED(status))
        return 1000 + WTERMSIG(status);
    if (WIFEXITED(status))
        return WEXITSTATUS(status);
    return -1;
}

/* Preflight reservation blocks new guest calls until commit; cancel releases
 * them; a reserved final dlclose cannot second-guess BUSY after preflight. */
static int run_preflight_reservation_child(const engine_api *api,
                                           const char *guest_so)
{
    pid_t pid = fork();
    int status = 0;
    if (pid < 0)
        return -1;
    if (pid == 0) {
        enum {
            DI_PREFLIGHT_DLCLOSE = 0x57454602,
            DI_CANCEL_DLCLOSE = 0x57454603
        };
        weft_engine_config cfg;
        weft_engine *e = NULL;
        void *h = NULL, *add = NULL;
        int timeout = 2000;
        int out = 0;
        alarm(20);
        memset(&cfg, 0, sizeof(cfg));
        cfg.struct_size = sizeof(cfg);
        cfg.abi_version = WEFT_ABI_VERSION;
        cfg.dynarec = -1;
        cfg.exit_policy = WEFT_EXIT_LINUX;
        if (api->init(&cfg, &e) != WEFT_OK || !e)
            _exit(2);
        h = api->dlopen(e, guest_so, RTLD_NOW);
        if (!h)
            _exit(3);
        add = api->dlsym(e, h, "test_thread_add");
        if (!add)
            _exit(4);
        if (api->dlinfo(e, h, DI_PREFLIGHT_DLCLOSE, &timeout) != WEFT_OK)
            _exit(5);
        out = 0;
        if (call_guest_ii(api, e, add, 1, 2, &out) == WEFT_OK) {
            fprintf(stderr,
                    "runtime_thread 6.9 fix: new guest call entered while "
                    "dlclose reservation active\n");
            _exit(6);
        }
        {
            struct unit_nonowner_dlopen_arg da;
            memset(&da, 0, sizeof(da));
            da.api = api;
            da.e = e;
            da.path = guest_so;
            da.handle = (void *)0x1;
            pthread_t dtid;
            if (pthread_create(&dtid, NULL, unit_nonowner_dlopen_worker, &da) !=
                0)
                _exit(66);
            pthread_join(dtid, NULL);
            if (da.handle != NULL) {
                fprintf(stderr,
                        "runtime_thread 6.9 fix: non-owner same-path engine "
                        "dlopen succeeded during reservation\n");
                _exit(67);
            }
        }
        struct unit_cancel_arg ca;
        memset(&ca, 0, sizeof(ca));
        ca.api = api;
        ca.e = e;
        ca.handle = h;
        ca.req = DI_CANCEL_DLCLOSE;
        ca.rc = WEFT_OK;
        pthread_t ctid;
        if (pthread_create(&ctid, NULL, unit_cancel_worker, &ca) != 0)
            _exit(60);
        pthread_join(ctid, NULL);
        if (ca.rc == WEFT_OK) {
            fprintf(stderr,
                    "runtime_thread 6.9 fix: cross-thread CANCEL_DLCLOSE "
                    "succeeded\n");
            _exit(61);
        }
        out = 0;
        if (call_guest_ii(api, e, add, 1, 2, &out) == WEFT_OK) {
            fprintf(stderr,
                    "runtime_thread 6.9 fix: cross-thread cancel cleared "
                    "dlclose reservation\n");
            _exit(62);
        }
        if (api->dlinfo(e, h, DI_CANCEL_DLCLOSE, &timeout) != WEFT_OK)
            _exit(7);
        out = 0;
        if (call_guest_ii(api, e, add, 1, 2, &out) != WEFT_OK || out != 3)
            _exit(8);
        if (api->dlinfo(e, h, DI_PREFLIGHT_DLCLOSE, &timeout) != WEFT_OK)
            _exit(9);
        if (api->dlclose(e, h) != WEFT_OK) {
            fprintf(stderr,
                    "runtime_thread 6.9 fix: reserved final dlclose failed/"
                    "returned BUSY\n");
            _exit(10);
        }
        api->cleanup(e);
        _exit(0);
    }
    if (waitpid(pid, &status, 0) != pid)
        return -1;
    if (WIFSIGNALED(status))
        return 1000 + WTERMSIG(status);
    if (WIFEXITED(status))
        return WEXITSTATUS(status);
    return -1;
}

/* >64 ELF unload chain: exercises dynamic final-unload set (old fixed 64
 * output overflowed and skipped final TLS cleanup). */
static int run_large_unload_chain_child(const engine_api *api)
{
    enum { CHAIN = 65 };
    pid_t pid = fork();
    int status = 0;
    if (pid < 0)
        return -1;
    if (pid == 0) {
        char dir[512];
        char src[512], so[512], prev_so[512], cmd[2048], srcbuf[1024];
        const char *tmp_base = getenv("TMPDIR");
        uint64_t rax = 0;
        weft_engine_config cfg;
        weft_engine *e = NULL;
        void *h = NULL, *fn = NULL;
        int marker = -1;
        alarm(90);
        if (!tmp_base || !tmp_base[0])
            tmp_base = "/tmp";
        snprintf(dir, sizeof(dir), "%s/weft_chain_XXXXXX", tmp_base);
        if (!mkdtemp(dir))
            _exit(2);
        for (int i = 0; i < CHAIN; ++i) {
            snprintf(src, sizeof(src), "%s/chain_%d.c", dir, i);
            snprintf(so, sizeof(so), "%s/libchain_%d.so", dir, i);
            if (i == 0) {
                snprintf(srcbuf, sizeof(srcbuf),
                         "int chain_fn_0(void){return 1;}\n");
            } else if (i == CHAIN - 1) {
                snprintf(srcbuf, sizeof(srcbuf),
                         "extern int chain_fn_%d(void);\n"
                         "int chain_fn_%d(void){return chain_fn_%d();}\n"
                         "extern int __cxa_thread_atexit_impl(void(*)(void*),void*,void*);\n"
                         "static void chain_dtor(void*p){if(p)(*(volatile int*)p)++;}\n"
                         "int test_chain_register(int *out){if(out)*out=0;return __cxa_thread_atexit_impl(chain_dtor,out,0);}\n",
                         i - 1, i, i - 1);
            } else {
                snprintf(srcbuf, sizeof(srcbuf),
                         "extern int chain_fn_%d(void);\n"
                         "int chain_fn_%d(void){return chain_fn_%d();}\n",
                         i - 1, i, i - 1);
            }
            if (write_file(src, srcbuf) != 0)
                _exit(3);
            if (i == 0) {
                snprintf(cmd, sizeof(cmd),
                         "zig cc -target x86_64-linux-gnu -shared -fPIC -O2 "
                         "-o '%s' '%s'", so, src);
            } else {
                snprintf(prev_so, sizeof(prev_so), "%s/libchain_%d.so",
                         dir, i - 1);
                snprintf(cmd, sizeof(cmd),
                         "cd '%s' && zig cc -target x86_64-linux-gnu -shared "
                         "-fPIC -O2 -o '%s' '%s' -L'%s' -Wl,--no-as-needed "
                         "-lchain_%d -Wl,-rpath,'$ORIGIN'",
                         dir, so, src, dir, i - 1);
                (void)prev_so;
            }
            if (system(cmd) != 0)
                _exit(4);
        }
        memset(&cfg, 0, sizeof(cfg));
        cfg.struct_size = sizeof(cfg);
        cfg.abi_version = WEFT_ABI_VERSION;
        cfg.dynarec = -1;
        cfg.exit_policy = WEFT_EXIT_LINUX;
        if (api->init(&cfg, &e) != WEFT_OK || !e)
            _exit(5);
        snprintf(so, sizeof(so), "%s/libchain_%d.so", dir, CHAIN - 1);
        h = api->dlopen(e, so, RTLD_NOW);
        if (!h)
            _exit(6);
        fn = api->dlsym(e, h, "test_chain_register");
        if (!fn)
            _exit(7);
        if (call_guest_4(api, e, fn, (uint64_t)(uintptr_t)&marker, 0, 0, 0,
                         &rax) != WEFT_OK || (int)rax != 0 || marker != 0)
            _exit(8);
        if (api->dlclose(e, h) != WEFT_OK) {
            fprintf(stderr,
                    "runtime_thread 6.9 fix: >64 ELF chain dlclose failed\n");
            _exit(9);
        }
        if (marker != 1) {
            fprintf(stderr,
                    "runtime_thread 6.9 fix: >64 ELF chain TLS dtor marker=%d "
                    "(expected 1)\n", marker);
            _exit(10);
        }
        api->cleanup(e);
        for (int i = 0; i < CHAIN; ++i) {
            snprintf(src, sizeof(src), "%s/chain_%d.c", dir, i);
            snprintf(so, sizeof(so), "%s/libchain_%d.so", dir, i);
            unlink(src);
            unlink(so);
        }
        rmdir(dir);
        _exit(marker == 1 ? 0 : 11);
    }
    if (waitpid(pid, &status, 0) != pid)
        return -1;
    if (WIFSIGNALED(status))
        return 1000 + WTERMSIG(status);
    if (WIFEXITED(status))
        return WEXITSTATUS(status);
    return -1;
}

static int test_glib_policy(void *user, const char *path, const char *name)
{
    static const char *const wrapped[] = {
        "libc.so", "libm.so", "libpthread.so", "libdl.so", "librt.so",
        "libresolv.so", "libutil.so", "libglib-2.0.so", "libgthread-2.0.so",
        NULL
    };
    const char *src = (path && path[0]) ? path : name;
    const char *base;
    const char *slash;
    size_t nlen;
    (void)user;
    if (!src)
        return -1;
    slash = strrchr(src, '/');
    base = slash ? slash + 1 : src;
    nlen = strlen(base);
    for (int i = 0; wrapped[i]; ++i) {
        size_t tlen = strlen(wrapped[i]);
        if (nlen >= tlen && strncmp(base, wrapped[i], tlen) == 0 &&
            (nlen == tlen || base[tlen] == '.'))
            return 1;
    }
    return 0;
}

/* GThread creation path validates size_t stack before truncation: 4GiB and
 * 4GiB+small must fail without running worker; normal stack still works. */
static int run_gthread_stack_boundary_child(const engine_api *api,
                                            const char *guest_so)
{
    pid_t pid = fork();
    int status = 0;
    if (pid < 0)
        return -1;
    if (pid == 0) {
        weft_engine_config cfg;
        weft_engine *e = NULL;
        void *h = NULL;
        void *fn = NULL;
        uint64_t rax = 0;
        int rc = 0;
        const uint64_t bad[] = {
            (uint64_t)4 << 30,
            ((uint64_t)4 << 30) + (64u << 10),
            (uint64_t)INT_MAX,
            (uint64_t)3 << 30,
        };

        alarm(20);
        memset(&cfg, 0, sizeof(cfg));
        cfg.struct_size = sizeof(cfg);
        cfg.abi_version = WEFT_ABI_VERSION;
        cfg.dynarec = -1;
        cfg.exit_policy = WEFT_EXIT_LINUX;
        cfg.library_policy = test_glib_policy;
        cfg.library_policy_user = NULL;
        if (api->init(&cfg, &e) != WEFT_OK || !e)
            _exit(2);
        h = api->dlopen(e, guest_so, RTLD_NOW);
        if (!h)
            _exit(3);
        fn = api->dlsym(e, h, "test_gthread_create_full");
        if (!fn)
            _exit(4);
        for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i) {
            int ran = -1;
            if (call_guest_4(api, e, fn, bad[i],
                             (uint64_t)(uintptr_t)&ran, 0, 0,
                             &rax) != WEFT_OK) {
                rc = 5;
                break;
            }
            if ((int)rax == 0 || ran != 0) {
                fprintf(stderr,
                        "runtime_thread 6.7 fix: GThread stack 0x%llx "
                        "accepted/ran worker (rc=%d ran=%d)\n",
                        (unsigned long long)bad[i], (int)rax, ran);
                rc = 6;
                break;
            }
            if ((int)rax == 1001 || (int)rax == 1002) {
                fprintf(stderr,
                        "runtime_thread 6.7 fix: GThread fixture failed to "
                        "resolve glib (%d)\n", (int)rax);
                rc = 7;
                break;
            }
        }
        if (rc == 0) {
            int ran = -1;
            if (call_guest_4(api, e, fn, (uint64_t)2u * 1024u * 1024u,
                             (uint64_t)(uintptr_t)&ran, 0, 0,
                             &rax) != WEFT_OK || (int)rax != 0 || ran != 1) {
                fprintf(stderr,
                        "runtime_thread 6.7 fix: valid GThread create failed "
                        "(rc=%d ran=%d)\n",
                        (int)rax, ran);
                rc = 8;
            }
        }
        api->dlclose(e, h);
        api->cleanup(e);
        _exit(rc);
    }
    if (waitpid(pid, &status, 0) != pid)
        return -1;
    if (WIFSIGNALED(status))
        return 1000 + WTERMSIG(status);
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
        cfg.struct_size = sizeof(cfg);
        cfg.abi_version = WEFT_ABI_VERSION;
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

/* ------------------------------------------------------------------------- */
/* Task 2.7 red contract: per-thread emulator lifetime across reload/exit    */
/* ------------------------------------------------------------------------- */

static void groom_freed_context_heap(void)
{
    static const size_t sizes[] = {
        256, 512, 1024, 2048, 4096, 8192, 12288, 13584, 16384, 32768, 65536
    };
    size_t round;

    for (round = 0; round < sizeof(sizes) / sizeof(sizes[0]); ++round) {
        int i;
        for (i = 0; i < 96; ++i) {
            void *p = malloc(sizes[round]);
            if (p)
                memset(p, 0xA5, sizes[round]);
        }
    }
}

struct reload_worker_state {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    const engine_api *api;
    int phase;
    int stop;
    int ready;
    int done;
    int errors;
    int nt;
    weft_engine *e_old;
    void *add_old;
    void *set_old;
    void *get_old;
    weft_engine *e_new;
    void *add_new;
    void *get_new;
};

struct reload_worker_arg {
    struct reload_worker_state *state;
    int tid;
};

static void *reload_worker_main(void *opaque)
{
    struct reload_worker_arg *arg = (struct reload_worker_arg *)opaque;
    struct reload_worker_state *st = arg->state;
    const engine_api *api;
    weft_engine *e;
    void *add_fn, *set_fn, *get_fn;
    int tid = arg->tid;
    int bad = 0;
    weft_guest_regs r;

    pthread_mutex_lock(&st->mu);
    while (st->phase < 1 && !st->stop)
        pthread_cond_wait(&st->cv, &st->mu);
    if (st->stop) {
        pthread_mutex_unlock(&st->mu);
        return NULL;
    }
    api = st->api;
    e = st->e_old;
    add_fn = st->add_old;
    set_fn = st->set_old;
    get_fn = st->get_old;
    pthread_mutex_unlock(&st->mu);

    memset(&r, 0, sizeof(r));
    r.rdi = (uint64_t)(int64_t)(1000L + (long)tid);
    r.rflags = 0x202;
    if (api->call(e, set_fn, &r) != WEFT_OK || r.rax != 0)
        bad = 1;
    memset(&r, 0, sizeof(r));
    r.rflags = 0x202;
    if (api->call(e, get_fn, &r) != WEFT_OK ||
        (long)r.rax != 1000L + (long)tid)
        bad = 1;
    {
        int out = 0;
        if (call_guest_ii(api, e, add_fn, tid, 5, &out) != WEFT_OK ||
            out != tid + 5)
            bad = 1;
    }

    pthread_mutex_lock(&st->mu);
    if (bad)
        st->errors++;
    st->ready++;
    pthread_cond_broadcast(&st->cv);
    while (st->phase < 2 && !st->stop)
        pthread_cond_wait(&st->cv, &st->mu);
    if (st->stop) {
        pthread_mutex_unlock(&st->mu);
        return NULL;
    }
    api = st->api;
    e = st->e_new;
    add_fn = st->add_new;
    get_fn = st->get_new;
    pthread_mutex_unlock(&st->mu);

    bad = 0;
    /* A reloaded engine must give this long-lived host thread a fresh emu
     * bound to the new context (guest TLS starts at zero). */
    memset(&r, 0, sizeof(r));
    r.rflags = 0x202;
    if (api->call(e, get_fn, &r) != WEFT_OK || r.rax != 0)
        bad = 1;
    {
        int out = 0;
        if (call_guest_ii(api, e, add_fn, tid, 5, &out) != WEFT_OK ||
            out != tid + 5)
            bad = 1;
    }

    pthread_mutex_lock(&st->mu);
    if (bad)
        st->errors++;
    st->done++;
    pthread_cond_broadcast(&st->cv);
    while (st->phase < 3 && !st->stop)
        pthread_cond_wait(&st->cv, &st->mu);
    pthread_mutex_unlock(&st->mu);
    return NULL;
}

static int run_tls_reload_child(const engine_api *api, const char *guest_so)
{
    pid_t pid = fork();
    int status = 0;

    if (pid < 0)
        return -1;
    if (pid == 0) {
        enum { NT = 3 };
        pthread_t tids[NT];
        struct reload_worker_arg args[NT];
        struct reload_worker_state st;
        weft_engine_config cfg;
        weft_engine *e1 = NULL, *e2 = NULL;
        void *h1 = NULL, *h2 = NULL;
        int i, rc = 0;
        int setup_ok = 1;

        alarm(10);
        memset(&st, 0, sizeof(st));
        memset(&cfg, 0, sizeof(cfg));
        cfg.struct_size = sizeof(cfg);
        cfg.abi_version = WEFT_ABI_VERSION;
        cfg.dynarec = -1;
        cfg.exit_policy = WEFT_EXIT_LINUX;
        pthread_mutex_init(&st.mu, NULL);
        pthread_cond_init(&st.cv, NULL);
        st.api = api;
        st.nt = NT;

        /* Thread pool exists before the engine is initialized. */
        for (i = 0; i < NT; ++i) {
            args[i].state = &st;
            args[i].tid = i;
            if (pthread_create(&tids[i], NULL, reload_worker_main,
                               &args[i]) != 0) {
                setup_ok = 0;
                break;
            }
        }
        if (!setup_ok)
            _exit(2);
        if (api->init(&cfg, &e1) != WEFT_OK || !e1)
            _exit(3);
        h1 = api->dlopen(e1, guest_so, RTLD_NOW);
        if (!h1)
            _exit(4);
        st.e_old = e1;
        st.add_old = api->dlsym(e1, h1, "test_thread_add");
        st.set_old = api->dlsym(e1, h1, "test_tls_set");
        st.get_old = api->dlsym(e1, h1, "test_tls_get");
        if (!st.add_old || !st.set_old || !st.get_old)
            _exit(5);

        pthread_mutex_lock(&st.mu);
        st.phase = 1;
        pthread_cond_broadcast(&st.cv);
        while (st.ready < NT)
            pthread_cond_wait(&st.cv, &st.mu);
        pthread_mutex_unlock(&st.mu);

        /* Last unload while workers are alive but not inside guest calls. */
        api->dlclose(e1, h1);
        api->cleanup(e1);
        e1 = NULL;
        groom_freed_context_heap();

        if (api->init(&cfg, &e2) != WEFT_OK || !e2)
            _exit(6);
        h2 = api->dlopen(e2, guest_so, RTLD_NOW);
        if (!h2)
            _exit(7);
        st.e_new = e2;
        st.add_new = api->dlsym(e2, h2, "test_thread_add");
        st.get_new = api->dlsym(e2, h2, "test_tls_get");
        if (!st.add_new || !st.get_new)
            _exit(8);

        pthread_mutex_lock(&st.mu);
        st.phase = 2;
        pthread_cond_broadcast(&st.cv);
        while (st.done < NT)
            pthread_cond_wait(&st.cv, &st.mu);
        pthread_mutex_unlock(&st.mu);

        api->dlclose(e2, h2);
        api->cleanup(e2);
        e2 = NULL;

        pthread_mutex_lock(&st.mu);
        st.phase = 3;
        pthread_cond_broadcast(&st.cv);
        pthread_mutex_unlock(&st.mu);
        for (i = 0; i < NT; ++i)
            pthread_join(tids[i], NULL);
        if (st.errors != 0)
            rc = 9;

        pthread_cond_destroy(&st.cv);
        pthread_mutex_destroy(&st.mu);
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

struct exit_worker_state {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    const engine_api *api;
    weft_engine *e;
    void *add_fn;
    int phase;
    int entered;
    int errors;
    int nt;
};

struct exit_worker_arg {
    struct exit_worker_state *state;
    int tid;
};

static void *exit_after_unload_worker(void *opaque)
{
    struct exit_worker_arg *arg = (struct exit_worker_arg *)opaque;
    struct exit_worker_state *st = arg->state;
    int out = 0;

    pthread_mutex_lock(&st->mu);
    while (st->phase < 1)
        pthread_cond_wait(&st->cv, &st->mu);
    pthread_mutex_unlock(&st->mu);

    if (call_guest_ii(st->api, st->e, st->add_fn, arg->tid, 5, &out) !=
            WEFT_OK ||
        out != arg->tid + 5) {
        pthread_mutex_lock(&st->mu);
        st->errors++;
        pthread_mutex_unlock(&st->mu);
    }

    pthread_mutex_lock(&st->mu);
    st->entered++;
    pthread_cond_broadcast(&st->cv);
    while (st->phase < 2)
        pthread_cond_wait(&st->cv, &st->mu);
    pthread_mutex_unlock(&st->mu);

    /* Thread exits only after engine cleanup released the old context. */
    return NULL;
}

static int run_tls_exit_after_unload_child(const engine_api *api,
                                           const char *guest_so)
{
    pid_t pid = fork();
    int status = 0;

    if (pid < 0)
        return -1;
    if (pid == 0) {
        enum { NT = 3 };
        pthread_t tids[NT];
        struct exit_worker_arg args[NT];
        struct exit_worker_state st;
        weft_engine_config cfg;
        weft_engine *e = NULL;
        void *h = NULL;
        int i, rc = 0;

        alarm(10);
        memset(&st, 0, sizeof(st));
        memset(&cfg, 0, sizeof(cfg));
        cfg.struct_size = sizeof(cfg);
        cfg.abi_version = WEFT_ABI_VERSION;
        cfg.dynarec = -1;
        cfg.exit_policy = WEFT_EXIT_LINUX;
        pthread_mutex_init(&st.mu, NULL);
        pthread_cond_init(&st.cv, NULL);
        st.api = api;
        st.nt = NT;

        if (api->init(&cfg, &e) != WEFT_OK || !e)
            _exit(2);
        h = api->dlopen(e, guest_so, RTLD_NOW);
        if (!h)
            _exit(3);
        st.e = e;
        st.add_fn = api->dlsym(e, h, "test_thread_add");
        if (!st.add_fn)
            _exit(4);

        for (i = 0; i < NT; ++i) {
            args[i].state = &st;
            args[i].tid = i;
            if (pthread_create(&tids[i], NULL, exit_after_unload_worker,
                               &args[i]) != 0)
                _exit(5);
        }
        pthread_mutex_lock(&st.mu);
        st.phase = 1;
        pthread_cond_broadcast(&st.cv);
        while (st.entered < NT)
            pthread_cond_wait(&st.cv, &st.mu);
        pthread_mutex_unlock(&st.mu);

        api->dlclose(e, h);
        api->cleanup(e);
        e = NULL;
        groom_freed_context_heap();

        pthread_mutex_lock(&st.mu);
        st.phase = 2;
        pthread_cond_broadcast(&st.cv);
        pthread_mutex_unlock(&st.mu);
        for (i = 0; i < NT; ++i)
            pthread_join(tids[i], NULL);
        if (st.errors != 0)
            rc = 6;

        pthread_cond_destroy(&st.cv);
        pthread_mutex_destroy(&st.mu);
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

struct key_probe_result {
    int cycles_failed;
    int capacity;
};

static int measure_available_pthread_keys(void)
{
    pthread_key_t keys[2048];
    int cap = 0;
    int i;

    while (cap < (int)(sizeof(keys) / sizeof(keys[0])) &&
           pthread_key_create(&keys[cap], NULL) == 0)
        cap++;
    for (i = 0; i < cap; ++i)
        pthread_key_delete(keys[i]);
    return cap;
}

static int run_key_capacity_probe(const engine_api *api, int cycles,
                                  struct key_probe_result *out)
{
    int fds[2];
    pid_t pid;
    int status = 0;
    ssize_t got;

    memset(out, 0, sizeof(*out));
    if (pipe(fds) != 0)
        return -1;
    pid = fork();
    if (pid < 0) {
        close(fds[0]);
        close(fds[1]);
        return -1;
    }
    if (pid == 0) {
        struct key_probe_result r;
        weft_engine_config cfg;
        int i;

        close(fds[0]);
        alarm(40);
        memset(&r, 0, sizeof(r));
        memset(&cfg, 0, sizeof(cfg));
        cfg.struct_size = sizeof(cfg);
        cfg.abi_version = WEFT_ABI_VERSION;
        cfg.dynarec = 0;
        cfg.exit_policy = WEFT_EXIT_LINUX;
        for (i = 0; i < cycles; ++i) {
            weft_engine *e = NULL;
            if (api->init(&cfg, &e) != WEFT_OK || !e) {
                r.cycles_failed++;
                break;
            }
            api->cleanup(e);
        }
        r.capacity = measure_available_pthread_keys();
        (void)write(fds[1], &r, sizeof(r));
        close(fds[1]);
        _exit(0);
    }
    close(fds[1]);
    got = read(fds[0], out, sizeof(*out));
    close(fds[0]);
    if (waitpid(pid, &status, 0) != pid)
        return -1;
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
        return -1;
    return got == (ssize_t)sizeof(*out) ? 0 : -1;
}

struct wrapped_window_close_arg {
    const engine_api *api;
    weft_engine *e;
    void *h;
    int rc;
};

static void *wrapped_window_close_worker(void *opaque)
{
    struct wrapped_window_close_arg *a =
        (struct wrapped_window_close_arg *)opaque;
    a->rc = a->api->dlclose(a->e, a->h);
    return NULL;
}

/* r8 wrapped unloading window: while wrapped fini is blocked before
 * FreeBridge/unloading clear, FIND_OWNER and root engine_call to the bridge
 * address must fail closed through the unloading snapshot. */
/* r9 reverse fini TLS registration: main A destructor hands a function in A to
 * dependency B; B's destructor registers that A function as a TLS destructor.
 * The unload chain must keep A mapped until after all fini callbacks and run
 * the destructor exactly once. */
static int run_reverse_fini_tls_child(const engine_api *api)
{
    pid_t pid = fork();
    int status = 0;
    if (pid < 0)
        return -1;
    if (pid == 0) {
        char dir[512], dep_src[600], main_src[600];
        char dep_so[600], main_so[600], cmd[3000];
        const char *tmp_base = getenv("TMPDIR");
        weft_engine_config cfg;
        weft_engine *e = NULL;
        void *h = NULL, *fn = NULL;
        uint64_t rax = 0;
        int marker = 0;

        alarm(30);
        if (!tmp_base || !tmp_base[0])
            tmp_base = "/tmp";
        snprintf(dir, sizeof(dir), "%s/weft_revtls_XXXXXX", tmp_base);
        if (!mkdtemp(dir))
            _exit(2);
        snprintf(dep_src, sizeof(dep_src), "%s/dep.c", dir);
        snprintf(main_src, sizeof(main_src), "%s/main.c", dir);
        snprintf(dep_so, sizeof(dep_so), "%s/libreverse_dep.so", dir);
        snprintf(main_so, sizeof(main_so), "%s/libreverse_main.so", dir);
        if (write_file(dep_src,
                       "extern int __cxa_thread_atexit_impl(void(*)(void*),void*,void*);\n"
                       "static void (*g_cb)(void*); static void* g_arg;\n"
                       "void dep_set_dtor(void (*cb)(void*), void* a){g_cb=cb;g_arg=a;}\n"
                       "__attribute__((destructor)) static void dep_fini(void){\n"
                       "  if(g_cb) (void)__cxa_thread_atexit_impl(g_cb,g_arg,0);\n"
                       "}\n") != 0 ||
            write_file(main_src,
                       "extern void dep_set_dtor(void(*)(void*),void*);\n"
                       "static int* g_marker;\n"
                       "static void main_tls_dtor(void* p){(void)p;if(g_marker)(*g_marker)++;}\n"
                       "__attribute__((destructor)) static void main_fini(void){\n"
                       "  dep_set_dtor(main_tls_dtor,g_marker);\n"
                       "}\n"
                       "void main_prepare(int* m){g_marker=m;}\n") != 0)
            _exit(3);
        snprintf(cmd, sizeof(cmd),
                 "cd '%s' && zig cc -target x86_64-linux-gnu -shared -fPIC "
                 "-O2 -Wl,-soname,libreverse_dep.so -o '%s' '%s'",
                 dir, dep_so, dep_src);
        if (system(cmd) != 0)
            _exit(4);
        snprintf(cmd, sizeof(cmd),
                 "cd '%s' && zig cc -target x86_64-linux-gnu -shared -fPIC "
                 "-O2 -Wl,-soname,libreverse_main.so -o '%s' '%s' "
                 "-L. -Wl,--no-as-needed -l:libreverse_dep.so -Wl,--as-needed "
                 "-Wl,-rpath,'$ORIGIN'",
                 dir, main_so, main_src);
        if (system(cmd) != 0)
            _exit(5);

        memset(&cfg, 0, sizeof(cfg));
        cfg.struct_size = sizeof(cfg);
        cfg.abi_version = WEFT_ABI_VERSION;
        cfg.dynarec = -1;
        cfg.exit_policy = WEFT_EXIT_LINUX;
        if (api->init(&cfg, &e) != WEFT_OK || !e)
            _exit(6);
        h = api->dlopen(e, main_so, RTLD_NOW);
        if (!h)
            _exit(7);
        fn = api->dlsym(e, h, "main_prepare");
        if (!fn)
            _exit(8);
        if (call_guest_4(api, e, fn, (uint64_t)(uintptr_t)&marker, 0, 0, 0,
                         &rax) != WEFT_OK)
            _exit(9);
        if (api->dlclose(e, h) != WEFT_OK)
            _exit(10);
        if (marker != 1) {
            fprintf(stderr,
                    "runtime_thread 6.9 fix: reverse fini TLS dtor marker=%d "
                    "(expected 1)\n", marker);
            _exit(11);
        }
        api->cleanup(e);
        if (marker != 1)
            _exit(12);
        unlink(dep_src);
        unlink(main_src);
        unlink(dep_so);
        unlink(main_so);
        rmdir(dir);
        _exit(0);
    }
    if (waitpid(pid, &status, 0) != pid)
        return -1;
    if (WIFSIGNALED(status))
        return 1000 + WTERMSIG(status);
    if (WIFEXITED(status))
        return WEXITSTATUS(status);
    return -1;
}

static int run_wrapped_unloading_window_child(const engine_api *api)
{
    pid_t pid = fork();
    int status = 0;
    if (pid < 0)
        return -1;
    if (pid == 0) {
        weft_engine_config cfg;
        weft_engine *e = NULL;
        void *h = NULL;
        void *bridge = NULL;
        void *owner = (void *)0x1;
        weft_guest_regs regs;
        pthread_t th;
        struct wrapped_window_close_arg arg;

        alarm(20);
        setenv("WEFT_TEST_WRAPPED_POST_FREE_DELAY_MS", "800", 1);
        memset(&cfg, 0, sizeof(cfg));
        cfg.struct_size = sizeof(cfg);
        cfg.abi_version = WEFT_ABI_VERSION;
        cfg.dynarec = 0;
        cfg.exit_policy = WEFT_EXIT_LINUX;
        if (api->init(&cfg, &e) != WEFT_OK || !e)
            _exit(2);
        h = api->dlopen(e, "librt.so.1", RTLD_NOW | RTLD_GLOBAL);
        if (!h) {
            api->cleanup(e);
            _exit(77);
        }
        bridge = api->dlsym(e, h, "clock_nanosleep");
        if (!bridge) {
            api->dlclose(e, h);
            api->cleanup(e);
            _exit(3);
        }
        memset(&arg, 0, sizeof(arg));
        arg.api = api;
        arg.e = e;
        arg.h = h;
        arg.rc = -999;
        if (pthread_create(&th, NULL, wrapped_window_close_worker, &arg) != 0)
            _exit(4);
        usleep(150 * 1000);
        /* r12: direct engine early-return paths (invalid handle / NULL /
         * not-initialized) must never clear the active commit snapshot owned
         * by the closing worker. */
        int invalid_rc = api->dlclose(e, (void *)(uintptr_t)0xdead1);
        int null_rc = api->dlclose(e, NULL);
        memset(&regs, 0, sizeof(regs));
        regs.rflags = 0x202;
        int call_rc = api->call(e, bridge, &regs);
        int find_rc = api->dlinfo(e, bridge, 0x57454605, &owner);
        pthread_join(th, NULL);
        unsetenv("WEFT_TEST_WRAPPED_POST_FREE_DELAY_MS");
        if (invalid_rc != WEFT_ERR_INVALID || null_rc != WEFT_ERR_INVALID ||
            call_rc != WEFT_ERR_NOT_INIT || regs.rax != 0 ||
            find_rc != WEFT_ERR_BUSY || arg.rc != WEFT_OK) {
            api->cleanup(e);
            _exit(5);
        }
        /* After commit cleanup, reloading the same wrapped library must get
         * a fresh bridge/handle normally. */
        h = api->dlopen(e, "librt.so.1", RTLD_NOW | RTLD_GLOBAL);
        if (!h) {
            api->cleanup(e);
            _exit(6);
        }
        bridge = api->dlsym(e, h, "clock_nanosleep");
        if (!bridge || api->dlclose(e, h) != WEFT_OK) {
            api->cleanup(e);
            _exit(7);
        }
        api->cleanup(e);
        _exit(0);
    }
    if (waitpid(pid, &status, 0) != pid)
        return -1;
    if (WIFSIGNALED(status))
        return 1000 + WTERMSIG(status);
    if (WIFEXITED(status))
        return WEXITSTATUS(status);
    return -1;
}

struct cancel_snapshot_arg {
    const engine_api *api;
    weft_engine *e;
    void *h;
    int rc;
};

static void *cancel_snapshot_rollback_worker(void *opaque)
{
    struct cancel_snapshot_arg *a = (struct cancel_snapshot_arg *)opaque;
    a->rc = a->api->dlinfo(a->e, a->h, 0x57454607, NULL);
    return NULL;
}

/* r11 CANCEL_DLCLOSE idempotent call during an active rollback commit must
 * not clear the commit snapshot protecting the post-FreeBridge window. */
static int run_cancel_snapshot_window_child(const engine_api *api)
{
    pid_t pid = fork();
    int status = 0;
    if (pid < 0)
        return -1;
    if (pid == 0) {
        weft_engine_config cfg;
        weft_engine *e = NULL;
        void *h = NULL, *bridge = NULL;
        void *owner = (void *)0x1;
        weft_guest_regs regs;
        pthread_t th;
        struct cancel_snapshot_arg arg;
        int timeout_ms = 1000;

        alarm(20);
        setenv("WEFT_TEST_WRAPPED_POST_FREE_DELAY_MS", "800", 1);
        memset(&cfg, 0, sizeof(cfg));
        cfg.struct_size = sizeof(cfg);
        cfg.abi_version = WEFT_ABI_VERSION;
        cfg.dynarec = 0;
        cfg.exit_policy = WEFT_EXIT_LINUX;
        if (api->init(&cfg, &e) != WEFT_OK || !e)
            _exit(2);
        h = api->dlopen(e, "librt.so.1", RTLD_NOW | RTLD_GLOBAL);
        if (!h) {
            api->cleanup(e);
            _exit(77);
        }
        bridge = api->dlsym(e, h, "clock_nanosleep");
        if (!bridge) {
            api->cleanup(e);
            _exit(3);
        }
        memset(&arg, 0, sizeof(arg));
        arg.api = api;
        arg.e = e;
        arg.h = h;
        arg.rc = -999;
        if (pthread_create(&th, NULL, cancel_snapshot_rollback_worker, &arg) !=
            0)
            _exit(4);
        usleep(150 * 1000);
        /* No dlclose reservation exists (rollback uses its own reservation),
         * so this is the idempotent CANCEL_DLCLOSE branch. */
        int cancel_rc = api->dlinfo(e, NULL, 0x57454603, &timeout_ms);
        memset(&regs, 0, sizeof(regs));
        regs.rflags = 0x202;
        int call_rc = api->call(e, bridge, &regs);
        int find_rc = api->dlinfo(e, bridge, 0x57454605, &owner);
        pthread_join(th, NULL);
        unsetenv("WEFT_TEST_WRAPPED_POST_FREE_DELAY_MS");
        api->cleanup(e);
        if (cancel_rc != WEFT_OK || call_rc != WEFT_ERR_NOT_INIT ||
            regs.rax != 0 || find_rc != WEFT_ERR_BUSY || arg.rc != WEFT_OK)
            _exit(5);
        _exit(0);
    }
    if (waitpid(pid, &status, 0) != pid)
        return -1;
    if (WIFSIGNALED(status))
        return 1000 + WTERMSIG(status);
    if (WIFEXITED(status))
        return WEXITSTATUS(status);
    return -1;
}

struct cancel_owner_race_arg {
    const engine_api *api;
    weft_engine *e;
    void *h;
    int rollback_mode;
    int rc;
    int busy_tries;
};

static void *cancel_owner_race_worker(void *opaque)
{
    struct cancel_owner_race_arg *a = (struct cancel_owner_race_arg *)opaque;
    a->rc = -999;
    if (a->rollback_mode) {
        a->rc = a->api->dlinfo(a->e, a->h, 0x57454607, NULL);
        return NULL;
    }
    for (int i = 0; i < 5000; ++i) {
        int rc = a->api->dlclose(a->e, a->h);
        if (rc == WEFT_OK) {
            a->rc = WEFT_OK;
            return NULL;
        }
        if (rc == WEFT_ERR_BUSY) {
            a->busy_tries++;
            usleep(1000);
            continue;
        }
        a->rc = rc;
        return NULL;
    }
    a->rc = WEFT_ERR_BUSY;
    return NULL;
}

/* r12 snapshot ownership: an owner CANCEL clears only its own reservation and
 * snapshot, atomically while holding lifecycle_lock. A concurrent new final
 * close/rollback that installs its own snapshot must keep its post-FreeBridge
 * protection until commit completion. */
static int run_cancel_owner_race_child(const engine_api *api, int rollback_mode)
{
    pid_t pid = fork();
    int status = 0;
    if (pid < 0)
        return -1;
    if (pid == 0) {
        weft_engine_config cfg;
        weft_engine *e = NULL;
        void *h = NULL, *h_res = NULL, *bridge = NULL;
        void *owner = (void *)0x1;
        weft_guest_regs regs;
        pthread_t th;
        struct cancel_owner_race_arg arg;
        int timeout = 2000;

        alarm(20);
        setenv("WEFT_TEST_WRAPPED_POST_FREE_DELAY_MS", "1200", 1);
        setenv("WEFT_TEST_CANCEL_CLEANUP_DELAY_MS", "300", 1);
        memset(&cfg, 0, sizeof(cfg));
        cfg.struct_size = sizeof(cfg);
        cfg.abi_version = WEFT_ABI_VERSION;
        cfg.dynarec = 0;
        cfg.exit_policy = WEFT_EXIT_LINUX;
        if (api->init(&cfg, &e) != WEFT_OK || !e)
            _exit(2);
        h = api->dlopen(e, "librt.so.1", RTLD_NOW | RTLD_GLOBAL);
        if (!h) {
            api->cleanup(e);
            _exit(77);
        }
        bridge = api->dlsym(e, h, "clock_nanosleep");
        if (!bridge) {
            api->cleanup(e);
            _exit(3);
        }
        h_res = h;
        if (rollback_mode) {
            /* Rollback on a different handle waits for the external
             * reservation instead of taking the same-reservation non-final
             * path. */
            h_res = api->dlopen(e, "libm.so.6", RTLD_NOW | RTLD_GLOBAL);
            if (!h_res) {
                api->cleanup(e);
                _exit(77);
            }
        }
        /* Install preflight reservation + its owned snapshot. */
        if (api->dlinfo(e, h_res, 0x57454602, &timeout) != WEFT_OK) {
            api->cleanup(e);
            _exit(4);
        }
        memset(&arg, 0, sizeof(arg));
        arg.api = api;
        arg.e = e;
        arg.h = h;
        arg.rollback_mode = rollback_mode;
        arg.rc = -999;
        if (pthread_create(&th, NULL, cancel_owner_race_worker, &arg) != 0)
            _exit(5);
        usleep(20 * 1000);
        /* Owner CANCEL clears the reservation and old snapshot atomically,
         * then pauses (test hook) while the worker starts a new final
         * close/rollback and installs its own snapshot. */
        int cancel_rc = api->dlinfo(e, h_res, 0x57454603, &timeout);
        int invalid_rc = api->dlclose(e, (void *)(uintptr_t)0xdead2);
        memset(&regs, 0, sizeof(regs));
        regs.rflags = 0x202;
        int call_rc = api->call(e, bridge, &regs);
        int find_rc = api->dlinfo(e, bridge, 0x57454605, &owner);
        pthread_join(th, NULL);
        unsetenv("WEFT_TEST_WRAPPED_POST_FREE_DELAY_MS");
        unsetenv("WEFT_TEST_CANCEL_CLEANUP_DELAY_MS");
        int close_res_rc = WEFT_OK;
        if (rollback_mode)
            close_res_rc = api->dlclose(e, h_res);
        api->cleanup(e);
        int expect_invalid =
            rollback_mode ? WEFT_ERR_BUSY : WEFT_ERR_INVALID;
        if (cancel_rc != WEFT_OK || invalid_rc != expect_invalid ||
            call_rc != WEFT_ERR_NOT_INIT || regs.rax != 0 ||
            find_rc != WEFT_ERR_BUSY || arg.rc != WEFT_OK ||
            close_res_rc != WEFT_OK) {
            fprintf(stderr,
                    "runtime_thread r12: cancel owner race mode=%d "
                    "cancel=%d invalid=%d call=%d rax=%llu find=%d worker=%d "
                    "busy=%d close_res=%d\n",
                    rollback_mode, cancel_rc, invalid_rc, call_rc,
                    (unsigned long long)regs.rax, find_rc, arg.rc,
                    arg.busy_tries, close_res_rc);
            _exit(6);
        }
        _exit(0);
    }
    if (waitpid(pid, &status, 0) != pid)
        return -1;
    if (WIFSIGNALED(status))
        return 1000 + WTERMSIG(status);
    if (WIFEXITED(status))
        return WEXITSTATUS(status);
    return -1;
}

static void test_tls_lifecycle_red_contract(const engine_api *api,
                                            const char *guest_so)
{
    int rc;
    struct key_probe_result base, after;
    int cycles = 64;

    /* (1) A long-lived host thread calls guest, the process unloads/reloads
     * on another thread, then the old thread calls guest again. The current
     * engine reuses its TLS emu pointing at the freed old context. */
    rc = run_tls_reload_child(api, guest_so);
    if (rc != 0) {
        fprintf(stderr,
                "runtime_thread 2.7 RED: pool reload after unload failed "
                "(rc=%d; expected fresh per-thread emu for new context)\n",
                rc);
    }
    CHECK(rc == 0);

    /* (2) A host thread exits after the engine context was freed; its pthread
     * key destructor must not run cleanup on the dangling emu/context. */
    rc = run_tls_exit_after_unload_child(api, guest_so);
    if (rc != 0) {
        fprintf(stderr,
                "runtime_thread 2.7 RED: thread exit after engine cleanup "
                "failed (rc=%d; destructor touched released context)\n",
                rc);
    }
    CHECK(rc == 0);

    /* (3) Repeated init/cleanup cycles leak a pthread key each time. Compare
     * remaining key capacity against a same-process baseline child. */
    rc = run_key_capacity_probe(api, 0, &base);
    if (rc != 0 || base.cycles_failed != 0) {
        fprintf(stderr, "runtime_thread 2.7 probe: baseline key probe failed\n");
    }
    rc = run_key_capacity_probe(api, cycles, &after);
    if (rc != 0 || after.cycles_failed != 0) {
        fprintf(stderr,
                "runtime_thread 2.7 probe: %d engine cycles failed (%d)\n",
                cycles, after.cycles_failed);
    }
    if (base.capacity > 0 && after.capacity + 4 < base.capacity) {
        fprintf(stderr,
                "runtime_thread 2.7 RED: %d engine init/cleanup cycles leaked "
                "pthread keys (baseline capacity=%d, after=%d)\n",
                cycles, base.capacity, after.capacity);
    }
    CHECK(base.capacity > 0);
    CHECK(after.cycles_failed == 0);
    CHECK(after.capacity + 4 >= base.capacity);
}

static void test_real_engine_integration(void)
{
    void *lib = NULL;
    engine_api api;
    char dir[512];
    char src_path[512], so_path[512], cmd[2048];
    char gthread_src_path[512], gthread_so_path[512];
    char dep_src_path[512], dep_so_path[512];
    char dep_main_src_path[512], dep_main_so_path[512];
    char gnuunique_src_path[512], gnuunique_so_path[512];
    char cb_src_path[512], cb_so_path[512];
    const char *tmp_base;
    int rc;
    int missing = 0;

    if (test_force_no_engine()) {
        printf("[SKIP] runtime.thread: WEFT_FORCE_NO_ENGINE is set; engine "
               "integration not run\n");
        missing = 1;
    } else {
        lib = open_engine_lib();
        if (!lib) {
            printf("[SKIP] runtime.thread: libweft-engine.so not available "
                   "(%s)\n", dlerror());
            missing = 1;
        }
    }
    if (!test_zig_available()) {
        printf("[SKIP] runtime.thread: zig not available (set "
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
        fprintf(stderr, "FAIL runtime.thread: missing engine API symbols\n");
        g_fail++;
        dlclose(lib);
        return;
    }
    tmp_base = getenv("TMPDIR");
    if (!tmp_base || !tmp_base[0])
        tmp_base = "/tmp";
    snprintf(dir, sizeof(dir), "%s/weft_thread_XXXXXX", tmp_base);
    if (!mkdtemp(dir)) {
        fprintf(stderr, "FAIL runtime.thread: mkdtemp failed: %s\n",
                strerror(errno));
        g_fail++;
        dlclose(lib);
        return;
    }
    snprintf(src_path, sizeof(src_path), "%s/guest_thread.c", dir);
    snprintf(so_path, sizeof(so_path), "%s/libguest_thread.so", dir);
    snprintf(gthread_src_path, sizeof(gthread_src_path), "%s/guest_gthread.c",
             dir);
    snprintf(gthread_so_path, sizeof(gthread_so_path),
             "%s/libguest_gthread.so", dir);
    snprintf(dep_src_path, sizeof(dep_src_path), "%s/guest_dep.c", dir);
    snprintf(dep_so_path, sizeof(dep_so_path), "%s/libguest_dep.so", dir);
    snprintf(dep_main_src_path, sizeof(dep_main_src_path), "%s/guest_depmain.c",
             dir);
    snprintf(dep_main_so_path, sizeof(dep_main_so_path),
             "%s/libguest_depmain.so", dir);
    snprintf(gnuunique_src_path, sizeof(gnuunique_src_path),
             "%s/guest_gnuunique.c", dir);
    snprintf(gnuunique_so_path, sizeof(gnuunique_so_path),
             "%s/libguest_gnuunique.so", dir);
    snprintf(cb_src_path, sizeof(cb_src_path), "%s/guest_cb.c", dir);
    snprintf(cb_so_path, sizeof(cb_so_path), "%s/libguest_cb.so", dir);
    if (write_file(src_path, g_guest_src) != 0 ||
        write_file(gthread_src_path, g_gthread_src) != 0 ||
        write_file(dep_src_path, g_dep_src) != 0 ||
        write_file(dep_main_src_path, g_dep_main_src) != 0 ||
        write_file(gnuunique_src_path, g_gnuunique_src) != 0 ||
        write_file(cb_src_path, g_cb_src) != 0) {
        g_fail++;
        unlink(src_path);
        unlink(gthread_src_path);
        unlink(dep_src_path);
        unlink(dep_main_src_path);
        unlink(gnuunique_src_path);
        unlink(cb_src_path);
        rmdir(dir);
        dlclose(lib);
        return;
    }
    snprintf(cmd, sizeof(cmd),
             "zig cc -target x86_64-linux-gnu -shared -fPIC -O2 -pthread "
             "-o '%s' '%s'",
             so_path, src_path);
    if (system(cmd) != 0) {
        g_fail++;
        unlink(src_path);
        unlink(gthread_src_path);
        rmdir(dir);
        dlclose(lib);
        return;
    }
    snprintf(cmd, sizeof(cmd),
             "zig cc -target x86_64-linux-gnu -shared -fPIC -O2 -pthread "
             "-o '%s' '%s'",
             gthread_so_path, gthread_src_path);
    if (system(cmd) != 0) {
        g_fail++;
        unlink(src_path);
        unlink(so_path);
        unlink(gthread_src_path);
        unlink(dep_src_path);
        unlink(dep_main_src_path);
        rmdir(dir);
        dlclose(lib);
        return;
    }
    snprintf(cmd, sizeof(cmd),
             "zig cc -target x86_64-linux-gnu -shared -fPIC -O2 -pthread "
             "-o '%s' '%s'",
             dep_so_path, dep_src_path);
    if (system(cmd) != 0) {
        g_fail++;
        unlink(src_path);
        unlink(so_path);
        unlink(gthread_src_path);
        unlink(gthread_so_path);
        unlink(dep_src_path);
        unlink(dep_main_src_path);
        rmdir(dir);
        dlclose(lib);
        return;
    }
    snprintf(cmd, sizeof(cmd),
             "cd '%s' && zig cc -target x86_64-linux-gnu -shared -fPIC -O2 "
             "-pthread -o '%s' '%s' -L'%s' -Wl,--no-as-needed -lguest_dep "
             "-Wl,-rpath,'$ORIGIN'",
             dir, dep_main_so_path, dep_main_src_path, dir);
    if (system(cmd) != 0) {
        g_fail++;
        unlink(src_path);
        unlink(so_path);
        unlink(gthread_src_path);
        unlink(gthread_so_path);
        unlink(dep_src_path);
        unlink(dep_so_path);
        unlink(dep_main_src_path);
        unlink(gnuunique_src_path);
        rmdir(dir);
        dlclose(lib);
        return;
    }
    snprintf(cmd, sizeof(cmd),
             "zig cc -target x86_64-linux-gnu -shared -fPIC -O2 -pthread "
             "-o '%s' '%s'",
             gnuunique_so_path, gnuunique_src_path);
    if (system(cmd) != 0) {
        g_fail++;
        unlink(src_path);
        unlink(so_path);
        unlink(gthread_src_path);
        unlink(gthread_so_path);
        unlink(dep_src_path);
        unlink(dep_so_path);
        unlink(dep_main_src_path);
        unlink(dep_main_so_path);
        unlink(gnuunique_src_path);
        unlink(gnuunique_so_path);
        unlink(cb_src_path);
        rmdir(dir);
        dlclose(lib);
        return;
    }
    snprintf(cmd, sizeof(cmd),
             "zig cc -target x86_64-linux-gnu -shared -fPIC -O2 -pthread "
             "-o '%s' '%s'",
             cb_so_path, cb_src_path);
    if (system(cmd) != 0) {
        g_fail++;
        unlink(src_path);
        unlink(so_path);
        unlink(gthread_src_path);
        unlink(gthread_so_path);
        unlink(dep_src_path);
        unlink(dep_so_path);
        unlink(dep_main_src_path);
        unlink(dep_main_so_path);
        unlink(gnuunique_src_path);
        unlink(gnuunique_so_path);
        unlink(cb_src_path);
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

    /* Task 6.5 red contract: huge guest pthread stack attributes must be
     * rejected instead of truncating through int and creating a thread. */
    {
        static const uint64_t huge_sizes[] = {
            (uint64_t)3 << 30,
            (uint64_t)4 << 30,
            ((uint64_t)4 << 30) + (64u << 10),
            ((uint64_t)4 << 30) + (1024u << 10),
            UINT64_MAX,
        };
        size_t i;
        for (i = 0; i < sizeof(huge_sizes) / sizeof(huge_sizes[0]); i++) {
            rc = run_huge_stack_child(&api, so_path, huge_sizes[i]);
            CHECK(rc == 0);
        }
    }

    /* Task 6.7: run current-thread TLS destructors before closing DSOs. */
    rc = run_tls_cleanup_order_child(&api, so_path);
    if (rc != 0) {
        fprintf(stderr,
                "runtime_thread 6.7 RED: current-thread TLS destructor did not "
                "run while guest DSO was mapped (rc=%d)\n", rc);
    }
    CHECK(rc == 0);

    /* Task 6.7 review fix: owner-thread TLS destructors during concurrent
     * host thread exit / guest worker exit / engine cleanup. */
    rc = run_mt_tls_cleanup_concurrent_child(&api, so_path);
    if (rc != 0)
        fprintf(stderr, "runtime_thread 6.7 fix: mt TLS cleanup race rc=%d\n",
                rc);
    CHECK(rc == 0);
    rc = run_guest_worker_cleanup_child(&api, so_path);
    if (rc != 0)
        fprintf(stderr, "runtime_thread 6.7 fix: guest worker cleanup rc=%d\n",
                rc);
    CHECK(rc == 0);

    /* Task 6.7 review fix: size_t stack validation boundaries and failure
     * path rollback. */
    rc = run_stack_boundary_child(&api, so_path);
    if (rc != 0)
        fprintf(stderr, "runtime_thread 6.7 fix: stack boundary rc=%d\n", rc);
    CHECK(rc == 0);
    rc = run_failed_create_cleanup_child(&api, so_path);
    if (rc != 0)
        fprintf(stderr, "runtime_thread 6.7 fix: failed create cleanup rc=%d\n",
                rc);
    CHECK(rc == 0);
    rc = run_failed_guarded_cleanup_child(&api, so_path);
    if (rc != 0)
        fprintf(stderr,
                "runtime_thread 6.7+6.9 fix: failed guarded cleanup rc=%d\n",
                rc);
    CHECK(rc == 0);
    rc = run_slow_worker_busy_operations_child(&api, so_path);
    if (rc != 0)
        fprintf(stderr,
                "runtime_thread 6.7+6.9 fix: slow worker BUSY retry rc=%d\n",
                rc);
    CHECK(rc == 0);
    rc = run_nonfinal_and_final_dlclose_child(&api, so_path, dep_so_path,
                                              dep_main_so_path);
    if (rc != 0)
        fprintf(stderr,
                "runtime_thread 6.7+6.9 fix: final/non-final dlclose rc=%d\n",
                rc);
    CHECK(rc == 0);
    rc = run_fini_tls_cleanup_child(&api, so_path);
    if (rc != 0)
        fprintf(stderr, "runtime_thread 6.9 fix: fini TLS cleanup rc=%d\n",
                rc);
    CHECK(rc == 0);
    rc = run_reverse_fini_tls_child(&api);
    if (rc != 0)
        fprintf(stderr,
                "runtime_thread 6.9 fix: reverse fini TLS cleanup rc=%d\n",
                rc);
    CHECK(rc == 0);
    rc = run_gnuunique_tls_child(&api, gnuunique_so_path);
    if (rc != 0)
        fprintf(stderr, "runtime_thread 6.9 fix: GNU_UNIQUE TLS rc=%d\n", rc);
    CHECK(rc == 0);
    rc = run_active_call_busy_child(&api, so_path);
    if (rc != 0)
        fprintf(stderr,
                "runtime_thread 6.7+6.9 fix: active guest call BUSY rc=%d\n",
                rc);
    CHECK(rc == 0);
    rc = run_preflight_reservation_child(&api, so_path);
    if (rc != 0)
        fprintf(stderr,
                "runtime_thread 6.7+6.9 fix: preflight reservation rc=%d\n",
                rc);
    CHECK(rc == 0);
    rc = run_large_unload_chain_child(&api);
    if (rc != 0)
        fprintf(stderr,
                "runtime_thread 6.9 fix: large unload chain rc=%d\n", rc);
    CHECK(rc == 0);
    rc = run_wrapped_unloading_window_child(&api);
    if (rc == 77) {
        g_skipped++;
    } else {
        if (rc != 0)
            fprintf(stderr,
                    "runtime_thread 6.9 fix: wrapped unloading window rc=%d\n",
                    rc);
        CHECK(rc == 0);
    }
    rc = run_cancel_snapshot_window_child(&api);
    if (rc == 77) {
        g_skipped++;
    } else {
        if (rc != 0)
            fprintf(stderr,
                    "runtime_thread 6.9 fix: cancel snapshot window rc=%d\n",
                    rc);
        CHECK(rc == 0);
    }
    for (int mode = 0; mode < 2; ++mode) {
        rc = run_cancel_owner_race_child(&api, mode);
        if (rc == 77) {
            g_skipped++;
        } else {
            if (rc != 0)
                fprintf(stderr,
                        "runtime_thread r12: cancel owner race mode=%d rc=%d\n",
                        mode, rc);
            CHECK(rc == 0);
        }
    }
    rc = run_callback_reservation_unit_child(&api, cb_so_path, so_path);
    if (rc != 0)
        fprintf(stderr,
                "runtime_thread 6.7 fix: callback reservation unit rc=%d\n", rc);
    CHECK(rc == 0);
    rc = run_reservation_release_child(&api, so_path);
    if (rc != 0)
        fprintf(stderr,
                "runtime_thread 6.7 fix: reservation release rc=%d\n", rc);
    CHECK(rc == 0);
    rc = run_gthread_stack_boundary_child(&api, gthread_so_path);
    if (rc != 0)
        fprintf(stderr, "runtime_thread 6.7 fix: GThread boundary rc=%d\n",
                rc);
    CHECK(rc == 0);

    /* Pre-existing host thread pool lazily creates per-thread emus. */
    for (int dyn = 0; dyn <= 1; ++dyn)
        CHECK(run_pool_child2(&api, so_path, dyn) == 0);

    /* Task 2.7 red contract: TLS emu lifetime across unload/reload and exit. */
    test_tls_lifecycle_red_contract(&api, so_path);

    unlink(so_path);
    unlink(src_path);
    unlink(gthread_so_path);
    unlink(gthread_src_path);
    unlink(dep_so_path);
    unlink(dep_src_path);
    unlink(dep_main_so_path);
    unlink(dep_main_src_path);
    unlink(gnuunique_so_path);
    unlink(gnuunique_src_path);
    unlink(cb_so_path);
    unlink(cb_src_path);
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
        fprintf(stderr,
                "runtime thread tests: %d passed, %d failed, %d skipped\n",
                g_pass, g_fail, g_skipped);
        return 1;
    }
    printf("runtime thread tests: %d passed, %d failed, %d skipped\n", g_pass,
           g_fail, g_skipped);
    return g_skipped > 0 ? WEFT_TEST_SKIP_RETURN_CODE : 0;
}
