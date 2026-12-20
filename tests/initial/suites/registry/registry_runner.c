/*
 * Host runner for the registry / symbol-resolution hook suite (task 4.6).
 *
 * Uses the real libweft-engine.so (dynamic loader / interpreter / dynarec),
 * the internal Weft registry (4.1) and the engine symbol-resolver hook.
 * Each case runs in a forked child with a timeout so crashes/hangs are
 * reported as failures without killing the suite.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "weft_engine.h"
#include "registry/weft_registry.h"

/* Resolver callback ABI added to include/weft_engine.h in task 4.6:
 *   int fn(void *user, const char *name, const char *requester, int kind,
 *          uintptr_t *addr, uintptr_t *end, size_t *size,
 *          char *errbuf, size_t errlen)
 * Return WEFT_OK (0) with non-zero *addr when found, WEFT_ERR_NOT_FOUND when
 * declining (continue box64 lookup), any other negative status is a hard
 * resolution error with errbuf diagnostic.
 */
typedef int (*test_resolver_fn)(void *user, const char *name,
                                const char *requester, int kind,
                                uintptr_t *addr, uintptr_t *end, size_t *size,
                                char *errbuf, size_t errlen);

enum {
    RES_KIND_UNKNOWN = 0,
    RES_KIND_FUNC = 1,
    RES_KIND_DATA = 2
};

typedef struct resolver_ctx {
    weft_registry *reg;
    int calls;
    int last_kind;
    char last_name[128];
    char last_requester[256];
    int test_i_calls;
    int test_i_kind;
    int test_data_calls;
    int test_data_kind;
    int test_emu_calls;
    int test_missing_calls;
    int abs_calls;
    int host_call_calls;
    int host_call_kind;
    char hard_error_name[128];
    int hard_error_calls;
    int hard_error_once;
} resolver_ctx;

static weft_engine *g_engine = NULL;
static weft_registry *g_reg = NULL;
static resolver_ctx g_rctx;
static atomic_int g_host_i_calls = 0;
static atomic_int g_host_emu_calls = 0;
static atomic_int g_host_abs_calls = 0;
static atomic_int g_host_missing_calls = 0;
static int g_host_data = 7;
static int g_host_call_data = 321;

static int host_test_i(int x)
{
    atomic_fetch_add(&g_host_i_calls, 1);
    return x * 3 + 7;
}

static int host_test_emu(int x)
{
    atomic_fetch_add(&g_host_emu_calls, 1);
    return x + 7;
}

static int host_abs(int x)
{
    atomic_fetch_add(&g_host_abs_calls, 1);
    return x * 2 + 1;
}

static int host_missing(int x)
{
    atomic_fetch_add(&g_host_missing_calls, 1);
    return x * 5 + 3;
}

static int test_resolver(void *user, const char *name, const char *requester,
                         int kind, uintptr_t *addr, uintptr_t *end,
                         size_t *size, char *errbuf, size_t errlen)
{
    resolver_ctx *ctx = (resolver_ctx *)user;
    const weft_reg_entry *ent = NULL;
    weft_reg_kind want;
    int rc;

    if (ctx == NULL || name == NULL || addr == NULL)
        return WEFT_ERR_INVALID;
    ctx->calls++;
    ctx->last_kind = kind;
    snprintf(ctx->last_name, sizeof(ctx->last_name), "%s", name);
    snprintf(ctx->last_requester, sizeof(ctx->last_requester), "%s",
             requester ? requester : "(null)");
    if (strcmp(name, "test_host_i") == 0) {
        ctx->test_i_calls++;
        ctx->test_i_kind = kind;
    } else if (strcmp(name, "test_host_data") == 0) {
        ctx->test_data_calls++;
        ctx->test_data_kind = kind;
    } else if (strcmp(name, "test_host_emu") == 0) {
        ctx->test_emu_calls++;
    } else if (strcmp(name, "weft_missing_symbol") == 0) {
        ctx->test_missing_calls++;
    } else if (strcmp(name, "abs") == 0) {
        ctx->abs_calls++;
    } else if (strcmp(name, "test_host_call") == 0) {
        ctx->host_call_calls++;
        ctx->host_call_kind = kind;
    }

    *addr = 0;
    if (end != NULL)
        *end = 0;
    if (size != NULL)
        *size = 0;
    if (ctx->hard_error_name[0] != '\0' &&
        strcmp(name, ctx->hard_error_name) == 0) {
        ctx->hard_error_calls++;
        if (ctx->hard_error_once && ctx->hard_error_calls > 1)
            return WEFT_ERR_NOT_FOUND;
        if (errbuf != NULL && errlen > 0)
            snprintf(errbuf, errlen,
                     "hard resolver error for symbol '%s'", name);
        return WEFT_ERR_CONFLICT;
    }
    if (ctx->reg == NULL) {
        if (errbuf != NULL && errlen > 0)
            snprintf(errbuf, errlen, "no registry attached");
        return WEFT_ERR_NOT_FOUND;
    }

    if (kind == RES_KIND_FUNC)
        want = WEFT_REG_KIND_FUNC;
    else if (kind == RES_KIND_DATA)
        want = WEFT_REG_KIND_DATA;
    else
        want = WEFT_REG_KIND_ANY;

    rc = weft_registry_find_by_name(ctx->reg, name, want, &ent);
    if (rc == WEFT_ERR_CONFLICT && kind == RES_KIND_FUNC) {
        const weft_reg_entry *any = NULL;
        int any_is_data = 0;
        if (weft_registry_find_by_name(ctx->reg, name, WEFT_REG_KIND_ANY,
                                       &any) == WEFT_OK &&
            any != NULL) {
            any_is_data = any->kind == WEFT_REG_KIND_DATA;
            weft_registry_entry_release(any);
        }
        if (any_is_data) {
            if (errbuf != NULL && errlen > 0)
                snprintf(errbuf, errlen,
                         "hostdata '%s' is not callable as a function", name);
            return WEFT_ERR_CONFLICT;
        }
    }
    if (rc != WEFT_OK || ent == NULL ||
        !weft_registry_entry_is_valid(ent)) {
        if (ent != NULL)
            weft_registry_entry_release(ent);
        if (errbuf != NULL && errlen > 0)
            snprintf(errbuf, errlen, "symbol '%s' is not registered", name);
        return WEFT_ERR_NOT_FOUND;
    }

    if (ent->kind == WEFT_REG_KIND_FUNC) {
        uintptr_t entry_addr = (uintptr_t)ent->entry;
        weft_registry_entry_release(ent);
        if (kind == RES_KIND_DATA) {
            if (errbuf != NULL && errlen > 0)
                snprintf(errbuf, errlen,
                         "hostfunc '%s' cannot be resolved as data", name);
            return WEFT_ERR_CONFLICT;
        }
        /* Return raw host entry; box64 applies the registered alternate to
         * the engine-created x86 bridge for function relocations. */
        *addr = entry_addr;
        if (size != NULL)
            *size = sizeof(void *);
        if (end != NULL)
            *end = 0; /* box64 computes addr + size */
        return WEFT_OK;
    }

    if (ent->kind == WEFT_REG_KIND_DATA) {
        uintptr_t entry_addr = (uintptr_t)ent->entry;
        weft_registry_entry_release(ent);
        if (kind == RES_KIND_FUNC) {
            if (errbuf != NULL && errlen > 0)
                snprintf(errbuf, errlen,
                         "hostdata '%s' is not callable as a function", name);
            return WEFT_ERR_CONFLICT;
        }
        *addr = entry_addr;
        if (size != NULL)
            *size = sizeof(int);
        if (end != NULL)
            *end = 0;
        return WEFT_OK;
    }
    weft_registry_entry_release(ent);
    return WEFT_ERR_NOT_FOUND;
}

static void reset_state(void)
{
    memset(&g_rctx, 0, sizeof(g_rctx));
    atomic_store(&g_host_i_calls, 0);
    atomic_store(&g_host_emu_calls, 0);
    atomic_store(&g_host_abs_calls, 0);
    atomic_store(&g_host_missing_calls, 0);
    g_host_data = 7;
    g_host_call_data = 321;
    g_rctx.hard_error_name[0] = '\0';
    g_rctx.hard_error_calls = 0;
    g_rctx.hard_error_once = 0;
    g_engine = NULL;
    g_reg = NULL;
}

typedef struct case_env {
    const char *name;
    const char *dir;
    int dynarec;
    int resolver_installed;
    weft_engine *e;
    weft_registry *reg;
} case_env;

static int failf(const case_env *env, const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    printf("[FAIL] registry.%s.%s: %s\n", env->name,
           env->dynarec ? "dynarec" : "interp", buf);
    fflush(stdout);
    return 1;
}

static int pass(const case_env *env)
{
    printf("[PASS] registry.%s.%s\n", env->name,
           env->dynarec ? "dynarec" : "interp");
    fflush(stdout);
    return 0;
}

static void teardown(const case_env *env)
{
    if (env->e != NULL)
        weft_engine_cleanup(env->e);
    if (env->reg != NULL)
        weft_registry_destroy(env->reg);
}

static int setup_env(case_env *env, const char *name, const char *dir,
                     int dynarec, int install_resolver)
{
    weft_engine_config cfg;
    int rc;
    memset(env, 0, sizeof(*env));
    env->name = name;
    env->dir = dir;
    env->dynarec = dynarec;
    reset_state();
    memset(&cfg, 0, sizeof(cfg));
    cfg.struct_size = sizeof(cfg);
    cfg.abi_version = WEFT_ABI_VERSION;
    cfg.dynarec = dynarec;
    cfg.exit_policy = WEFT_EXIT_LINUX;
    rc = weft_engine_init(&cfg, &env->e);
    if (rc != WEFT_OK || env->e == NULL)
        return failf(env, "weft_engine_init failed rc=%d: %s", rc,
                     weft_engine_dlerror(NULL));
    rc = weft_registry_create(&env->reg);
    if (rc != WEFT_OK || env->reg == NULL) {
        failf(env, "weft_registry_create failed rc=%d", rc);
        teardown(env);
        return 1;
    }
    g_engine = env->e;
    g_reg = env->reg;
    g_rctx.reg = env->reg;
    if (install_resolver) {
        rc = weft_engine_set_symbol_resolver(env->e, (void *)&test_resolver,
                                             &g_rctx);
        if (rc != WEFT_OK) {
            failf(env, "weft_engine_set_symbol_resolver failed rc=%d: %s", rc,
                  weft_engine_dlerror(env->e));
            teardown(env);
            return 1;
        }
        env->resolver_installed = 1;
    }
    return 0;
}

static int register_hostfunc(const case_env *env, const void *fn, const char *name,
                             const char *sig, uint32_t token)
{
    const weft_reg_entry *ent = NULL;
    void *br;
    int rc;
    rc = weft_registry_register_func(env->reg, fn, name, sig, NULL);
    if (rc != WEFT_OK)
        return failf(env, "register_func(%s) rc=%d", name, rc);
    br = weft_engine_make_callback_bridge(env->e, fn, sig, token);
    if (br == NULL)
        return failf(env, "make_callback_bridge(%s) failed: %s", name,
                     weft_engine_dlerror(env->e));
    rc = weft_registry_set_bridge(env->reg, fn, name, br, token);
    if (rc != WEFT_OK)
        return failf(env, "set_bridge(%s) rc=%d", name, rc);
    (void)ent;
    return 0;
}

static int register_hostdata(const case_env *env, const void *addr,
                             const char *name)
{
    int rc = weft_registry_register_hostdata(env->reg, addr, name, NULL);
    if (rc != WEFT_OK)
        return failf(env, "register_hostdata(%s) rc=%d", name, rc);
    return 0;
}

static int guest_path(const case_env *env, const char *file, char *out,
                      size_t cap)
{
    int n = snprintf(out, cap, "%s/%s", env->dir, file);
    if (n <= 0 || (size_t)n >= cap)
        return failf(env, "path too long for %s", file);
    return 0;
}

static int open_guest(const case_env *env, const char *file, int flags,
                      void **out)
{
    char path[1024];
    if (guest_path(env, file, path, sizeof(path)) != 0)
        return 1;
    *out = weft_engine_dlopen(env->e, path, flags);
    return 0;
}

static int call_i_i(const case_env *env, void *entry, int a, int *out)
{
    weft_guest_regs r;
    int rc;
    memset(&r, 0, sizeof(r));
    r.rdi = (uint64_t)(int64_t)a;
    r.rflags = 0x202;
    rc = weft_engine_call(env->e, entry, &r);
    if (rc != WEFT_OK)
        return failf(env, "guest call failed rc=%d: %s", rc,
                     weft_engine_dlerror(env->e));
    *out = (int)r.rax;
    return 0;
}

static int call_p_i(const case_env *env, void *entry, const char *s, int *out)
{
    weft_guest_regs r;
    int rc;
    memset(&r, 0, sizeof(r));
    r.rdi = (uint64_t)(uintptr_t)s;
    r.rflags = 0x202;
    rc = weft_engine_call(env->e, entry, &r);
    if (rc != WEFT_OK)
        return failf(env, "guest call failed rc=%d: %s", rc,
                     weft_engine_dlerror(env->e));
    *out = (int)r.rax;
    return 0;
}

static int call_v_i(const case_env *env, void *entry, int a)
{
    weft_guest_regs r;
    int rc;
    memset(&r, 0, sizeof(r));
    r.rdi = (uint64_t)(int64_t)a;
    r.rflags = 0x202;
    rc = weft_engine_call(env->e, entry, &r);
    if (rc != WEFT_OK)
        return failf(env, "guest call failed rc=%d: %s", rc,
                     weft_engine_dlerror(env->e));
    return 0;
}

static int call_v_0(const case_env *env, void *entry, int *out)
{
    weft_guest_regs r;
    int rc;
    memset(&r, 0, sizeof(r));
    r.rflags = 0x202;
    rc = weft_engine_call(env->e, entry, &r);
    if (rc != WEFT_OK)
        return failf(env, "guest call failed rc=%d: %s", rc,
                     weft_engine_dlerror(env->e));
    *out = (int)r.rax;
    return 0;
}

static int lookup(const case_env *env, void *h, const char *name, void **out)
{
    *out = weft_engine_dlsym(env->e, h, name);
    if (*out == NULL)
        return failf(env, "dlsym(%s) failed: %s", name,
                     weft_engine_dlerror(env->e));
    return 0;
}

/* --------------------------------------------------------------------- */
static int case_no_resolver_wrapped(const case_env *env)
{
    void *h = NULL, *fn = NULL;
    int v = 0;
    if (open_guest(env, "libguest_registry_wrapped.so", RTLD_NOW, &h) != 0)
        return 1;
    if (h == NULL)
        return failf(env, "wrapped fixture failed to load: %s",
                     weft_engine_dlerror(env->e));
    if (lookup(env, h, "call_abs", &fn) != 0)
        return 1;
    if (call_i_i(env, fn, -5, &v) != 0)
        return 1;
    if (v != 5)
        return failf(env, "wrapped abs(-5) expected 5, got %d", v);
    return pass(env);
}

static int case_no_resolver_emulated(const case_env *env)
{
    void *h = NULL, *fn = NULL;
    int v = 0;
    if (open_guest(env, "libguest_registry_emu_main.so", RTLD_NOW, &h) != 0)
        return 1;
    if (h == NULL)
        return failf(env, "emulated fixture failed to load: %s",
                     weft_engine_dlerror(env->e));
    if (lookup(env, h, "call_test_host_emu", &fn) != 0)
        return 1;
    if (call_i_i(env, fn, 5, &v) != 0)
        return 1;
    if (v != 1005)
        return failf(env, "emulated dep expected 1005, got %d", v);
    return pass(env);
}

static int case_hostfunc_now(const case_env *env)
{
    void *h = NULL, *fn_fi = NULL, *fn_strlen = NULL;
    int v = 0;
    if (register_hostfunc(env, (const void *)&host_test_i, "test_host_i",
                          "iFi", 1) != 0)
        return 1;
    if (register_hostdata(env, &g_host_data, "test_host_data") != 0)
        return 1;
    if (open_guest(env, "libguest_registry_main.so", RTLD_NOW, &h) != 0)
        return 1;
    if (h == NULL) {
        failf(env, "RTLD_NOW guest failed to load: %s",
              weft_engine_dlerror(env->e));
        return 1;
    }
    if (lookup(env, h, "call_test_host_i", &fn_fi) != 0)
        return 1;
    if (call_i_i(env, fn_fi, 5, &v) != 0)
        return 1;
    if (v != 22 || atomic_load(&g_host_i_calls) != 1)
        return failf(env, "hostfunc call expected 22/calls=1, got %d/%d", v,
                     atomic_load(&g_host_i_calls));
    if (g_rctx.test_i_calls < 1 || g_rctx.test_i_kind != RES_KIND_FUNC)
        return failf(env,
                     "resolver kind for test_host_i expected FUNC(1), got "
                     "kind=%d calls=%d",
                     g_rctx.test_i_kind, g_rctx.test_i_calls);
    if (g_rctx.last_requester[0] == '\0' ||
        strstr(g_rctx.last_requester, "guest_registry_main") == NULL)
        return failf(env, "resolver requester missing library name: '%s'",
                     g_rctx.last_requester);
    if (lookup(env, h, "call_guest_strlen", &fn_strlen) != 0)
        return 1;
    if (call_p_i(env, fn_strlen, "hello", &v) != 0)
        return 1;
    if (v != 5)
        return failf(env, "wrapped strlen expected 5, got %d", v);
    teardown(env);
    return pass(env);
}

static int case_hostdata(const case_env *env)
{
    void *h = NULL, *fn_read = NULL, *fn_write = NULL;
    int v = 0;
    if (register_hostfunc(env, (const void *)&host_test_i, "test_host_i",
                          "iFi", 1) != 0)
        return 1;
    if (register_hostdata(env, &g_host_data, "test_host_data") != 0)
        return 1;
    if (open_guest(env, "libguest_registry_main.so", RTLD_NOW, &h) != 0)
        return 1;
    if (h == NULL)
        return failf(env, "hostdata fixture dlopen failed: %s",
                     weft_engine_dlerror(env->e));
    if (lookup(env, h, "read_test_host_data", &fn_read) != 0 ||
        lookup(env, h, "write_test_host_data", &fn_write) != 0)
        return 1;
    if (call_v_0(env, fn_read, &v) != 0)
        return 1;
    if (v != 7)
        return failf(env, "initial guest read expected 7, got %d", v);
    if (g_rctx.test_data_kind != RES_KIND_DATA)
        return failf(env, "resolver kind for hostdata expected DATA(2), got %d",
                     g_rctx.test_data_kind);
    g_host_data = 41;
    if (call_v_0(env, fn_read, &v) != 0)
        return 1;
    if (v != 41)
        return failf(env, "guest read after host write expected 41, got %d", v);
    if (call_v_i(env, fn_write, 123) != 0)
        return 1;
    if (g_host_data != 123)
        return failf(env, "guest write expected hostdata=123, got %d",
                     g_host_data);
    teardown(env);
    return pass(env);
}

static int case_priority_guest_lib(const case_env *env)
{
    void *h_lib = NULL, *h_main = NULL, *fn_i = NULL, *fn_r = NULL, *fn_w = NULL;
    void *fn_get = NULL;
    int v = 0;
    if (register_hostfunc(env, (const void *)&host_test_i, "test_host_i",
                          "iFi", 1) != 0)
        return 1;
    if (register_hostdata(env, &g_host_data, "test_host_data") != 0)
        return 1;
    if (open_guest(env, "libguest_registry_lib.so", RTLD_NOW | RTLD_GLOBAL,
                   &h_lib) != 0)
        return 1;
    if (h_lib == NULL)
        return failf(env, "priority guest lib failed to load: %s",
                     weft_engine_dlerror(env->e));
    if (open_guest(env, "libguest_registry_main.so", RTLD_NOW, &h_main) != 0)
        return 1;
    if (h_main == NULL)
        return failf(env, "main fixture failed after guest lib load: %s",
                     weft_engine_dlerror(env->e));
    if (lookup(env, h_main, "call_test_host_i", &fn_i) != 0 ||
        lookup(env, h_main, "read_test_host_data", &fn_r) != 0 ||
        lookup(env, h_main, "write_test_host_data", &fn_w) != 0 ||
        lookup(env, h_lib, "get_priority_data", &fn_get) != 0)
        return 1;
    if (call_i_i(env, fn_i, 2, &v) != 0)
        return 1;
    if (v != 205 || atomic_load(&g_host_i_calls) != 0)
        return failf(env, "guest lib priority failed: v=%d hostcalls=%d", v,
                     atomic_load(&g_host_i_calls));
    if (g_rctx.test_i_calls != 0)
        return failf(env, "resolver was called for guest-defined test_host_i");
    if (call_v_0(env, fn_r, &v) != 0)
        return 1;
    if (v != 77)
        return failf(env, "guest lib data expected 77, got %d", v);
    if (g_rctx.test_data_calls != 0)
        return failf(env,
                     "resolver was called for guest-defined test_host_data");
    if (call_v_i(env, fn_w, 222) != 0)
        return 1;
    if (call_v_0(env, fn_get, &v) != 0)
        return 1;
    if (v != 222)
        return failf(env, "guest lib data write expected 222, got %d", v);
    teardown(env);
    return pass(env);
}

static int case_priority_resolver_emulated(const case_env *env)
{
    void *h = NULL, *fn = NULL;
    int v = 0;
    if (register_hostfunc(env, (const void *)&host_test_emu, "test_host_emu",
                          "iFi", 1) != 0)
        return 1;
    if (open_guest(env, "libguest_registry_emu_main.so", RTLD_NOW, &h) != 0)
        return 1;
    if (h == NULL)
        return failf(env, "emulated fixture failed to load: %s",
                     weft_engine_dlerror(env->e));
    if (lookup(env, h, "call_test_host_emu", &fn) != 0)
        return 1;
    if (call_i_i(env, fn, 5, &v) != 0)
        return 1;
    if (v != 12 || atomic_load(&g_host_emu_calls) != 1)
        return failf(env,
                     "resolver should override emulated dep: v=%d hostcalls=%d",
                     v, atomic_load(&g_host_emu_calls));
    if (g_rctx.test_emu_calls < 1)
        return failf(env, "resolver was not called for test_host_emu");
    teardown(env);
    return pass(env);
}

static int case_priority_resolver_wrapped(const case_env *env)
{
    void *h = NULL, *fn = NULL;
    int v = 0;
    if (register_hostfunc(env, (const void *)&host_abs, "abs", "iFi", 1) != 0)
        return 1;
    if (open_guest(env, "libguest_registry_wrapped.so", RTLD_NOW, &h) != 0)
        return 1;
    if (h == NULL)
        return failf(env, "wrapped fixture failed to load: %s",
                     weft_engine_dlerror(env->e));
    if (lookup(env, h, "call_abs", &fn) != 0)
        return 1;
    if (call_i_i(env, fn, -5, &v) != 0)
        return 1;
    if (v != -9 || atomic_load(&g_host_abs_calls) != 1)
        return failf(env,
                     "resolver should override wrapped abs: v=%d hostcalls=%d",
                     v, atomic_load(&g_host_abs_calls));
    if (g_rctx.abs_calls < 1)
        return failf(env, "resolver was not called for abs");
    teardown(env);
    return pass(env);
}

static int case_missing_now(const case_env *env)
{
    void *h = NULL;
    const char *err;
    if (open_guest(env, "libguest_registry_missing.so", RTLD_NOW, &h) != 0)
        return 1;
    if (h != NULL)
        return failf(env, "missing symbol unexpectedly loaded under RTLD_NOW");
    err = weft_engine_dlerror(env->e);
    if (err == NULL || err[0] == '\0')
        return failf(env, "missing symbol failure has empty dlerror");
    if (strstr(err, "weft_missing_symbol") == NULL ||
        strstr(err, "guest_registry_missing") == NULL)
        return failf(env, "dlerror lacks symbol/library name: '%s'", err);
    if (g_rctx.test_missing_calls < 1)
        return failf(env, "resolver was not consulted for missing symbol");
    teardown(env);
    return pass(env);
}

static int case_lazy_late_register(const case_env *env)
{
    void *h = NULL, *fn = NULL;
    int v = 0;
    if (open_guest(env, "libguest_registry_missing.so", RTLD_LAZY, &h) != 0)
        return 1;
    if (h == NULL)
        return failf(env, "RTLD_LAZY dlopen unexpectedly failed early: %s",
                     weft_engine_dlerror(env->e));
    if (register_hostfunc(env, (const void *)&host_missing,
                          "weft_missing_symbol", "iFi", 1) != 0)
        return 1;
    if (lookup(env, h, "call_missing", &fn) != 0)
        return 1;
    if (call_i_i(env, fn, 5, &v) != 0)
        return 1;
    if (v != 28 || atomic_load(&g_host_missing_calls) != 1)
        return failf(env,
                     "LAZY first-call resolution expected 28/calls=1, got "
                     "%d/%d",
                     v, atomic_load(&g_host_missing_calls));
    teardown(env);
    return pass(env);
}

static int case_unregister_resolution(const case_env *env)
{
    void *h = NULL;
    void *fn = NULL;
    weft_guest_regs r;
    int rc;

    if (open_guest(env, "libguest_registry_missing.so", RTLD_LAZY, &h) != 0)
        return 1;
    if (h == NULL)
        return failf(env, "RTLD_LAZY dlopen unexpectedly failed: %s",
                     weft_engine_dlerror(env->e));
    if (register_hostfunc(env, (const void *)&host_missing,
                          "weft_missing_symbol", "iFi", 1) != 0)
        return 1;
    if (weft_registry_unregister(env->reg, (const void *)&host_missing,
                                 "weft_missing_symbol") != WEFT_OK)
        return failf(env, "unregister hostfunc failed");
    if (lookup(env, h, "call_missing", &fn) != 0)
        return 1;
    memset(&r, 0, sizeof(r));
    r.rdi = 5;
    r.rflags = 0x202;
    rc = weft_engine_call(env->e, fn, &r);
    if (rc == WEFT_OK)
        return failf(env,
                     "unregistered symbol lazily resolved after unregister");
    if (atomic_load(&g_host_missing_calls) != 0)
        return failf(env, "unregistered host callback was still invoked");
    {
        const char *err = weft_engine_dlerror(env->e);
        if (err == NULL || strstr(err, "weft_missing_symbol") == NULL)
            return failf(env,
                         "unresolved-after-unregister dlerror lacks symbol: "
                         "'%s'", err ? err : "(null)");
    }
    teardown(env);
    return pass(env);
}

static int case_lazy_unresolved_safe(const case_env *env)
{
    void *h = NULL, *fn = NULL;
    int v = 0x55;
    int rc;
    if (open_guest(env, "libguest_registry_missing.so", RTLD_LAZY, &h) != 0)
        return 1;
    if (h == NULL) {
        const char *err = weft_engine_dlerror(env->e);
        if (err == NULL || strstr(err, "weft_missing_symbol") == NULL)
            return failf(env, "LAZY failure dlerror lacks symbol: '%s'",
                         err ? err : "(null)");
        teardown(env);
        return pass(env);
    }
    if (lookup(env, h, "call_missing", &fn) != 0)
        return 1;
    {
        weft_guest_regs r;
        memset(&r, 0, sizeof(r));
        r.rdi = 5;
        r.rflags = 0x202;
        rc = weft_engine_call(env->e, fn, &r);
        v = (int)r.rax;
    }
    /* An unresolved lazy symbol must fail explicitly, never silently
     * succeed, and must never invoke a host function. */
    if (rc == WEFT_OK) {
        return failf(env,
                     "unresolved lazy symbol call silently succeeded (v=0x%x, "
                     "hostcalls=%d); expected explicit failure",
                     (unsigned)v, atomic_load(&g_host_missing_calls));
    }
    {
        const char *err = weft_engine_dlerror(env->e);
        if (err == NULL || strstr(err, "weft_missing_symbol") == NULL)
            return failf(env,
                         "unresolved lazy symbol failure dlerror lacks symbol: "
                         "'%s'",
                         err ? err : "(null)");
    }
    if (atomic_load(&g_host_missing_calls) != 0)
        return failf(env,
                     "missing lazy symbol invoked a host function (calls=%d)",
                     atomic_load(&g_host_missing_calls));
    teardown(env);
    return pass(env);
}

static int case_guest_dlsym_failure_nonfatal(const case_env *env)
{
    void *h = NULL, *fn = NULL;
    int v = 0;
    if (open_guest(env, "libguest_registry_missing.so", RTLD_LAZY, &h) != 0)
        return 1;
    if (h == NULL)
        return failf(env, "LAZY fixture load failed: %s",
                     weft_engine_dlerror(env->e));
    if (lookup(env, h, "call_dlsym_missing_ignored", &fn) != 0)
        return 1;
    if (call_i_i(env, fn, 0, &v) != 0)
        return 1;
    if (v != 42)
        return failf(env,
                     "guest dlsym missing symbol should be recoverable and "
                     "return 42, got %d",
                     v);
    teardown(env);
    return pass(env);
}

static int case_hostdata_not_callable(const case_env *env)
{
    void *h = NULL;
    const char *err;
    if (register_hostdata(env, &g_host_call_data, "test_host_call") != 0)
        return 1;
    if (open_guest(env, "libguest_registry_hostdata_call.so", RTLD_NOW, &h) !=
        0)
        return 1;
    if (h != NULL)
        return failf(env, "hostdata was resolved as a callable function");
    err = weft_engine_dlerror(env->e);
    if (err == NULL || err[0] == '\0')
        return failf(env, "hostdata-as-function failure has empty dlerror");
    if (strstr(err, "test_host_call") == NULL)
        return failf(env, "hostdata error lacks symbol name: '%s'", err);
    if (strstr(err, "hostdata") == NULL &&
        strstr(err, "not callable") == NULL)
        return failf(env, "hostdata error lacks reason: '%s'", err);
    if (g_rctx.host_call_calls < 1 ||
        g_rctx.host_call_kind != RES_KIND_FUNC)
        return failf(env,
                     "hostdata call resolution kind expected FUNC(1), got "
                     "kind=%d calls=%d",
                     g_rctx.host_call_kind, g_rctx.host_call_calls);
    teardown(env);
    return pass(env);
}

static int case_hard_resolver_error(const case_env *env)
{
    void *h = NULL;
    const char *err;

    snprintf(g_rctx.hard_error_name, sizeof(g_rctx.hard_error_name), "%s",
             "abs");
    /* Only the first consultation is a hard error; a correct loader must
     * abort that relocation immediately and never consult another scope or
     * fall back to wrapped abs. */
    g_rctx.hard_error_once = 1;
    if (open_guest(env, "libguest_registry_wrapped.so", RTLD_NOW, &h) != 0)
        return 1;
    if (h != NULL) {
        (void)weft_engine_dlclose(env->e, h);
        return failf(env,
                     "resolver hard error was swallowed and guest loaded "
                     "via wrapped fallback");
    }
    err = weft_engine_dlerror(env->e);
    if (err == NULL || err[0] == '\0')
        return failf(env, "hard resolver error has empty dlerror");
    if (strstr(err, "abs") == NULL ||
        strstr(err, "hard resolver error") == NULL)
        return failf(env,
                     "dlerror does not preserve symbol/hard-error diagnostic: "
                     "'%s'", err);
    if (g_rctx.hard_error_calls != 1)
        return failf(env,
                     "hard error was not terminal: resolver consulted %d times",
                     g_rctx.hard_error_calls);
    teardown(env);
    return pass(env);
}

static int case_unknown_hostdata_alternate(const case_env *env)
{
    void *h = NULL;
    void *fn = NULL;
    int v = -1;

    /* Create an alternate mapping for &host_test_i through a hostfunc entry,
     * then make that address registered as hostdata under another name. This
     * is legal registry-wise because the func entry is unregistered first. */
    if (register_hostfunc(env, (const void *)&host_test_i,
                          "test_host_alias_fn", "iFi", 2) != 0)
        return 1;
    if (weft_registry_unregister(env->reg, (const void *)&host_test_i,
                                 "test_host_alias_fn") != WEFT_OK)
        return failf(env, "unregister alias hostfunc failed");
    if (register_hostdata(env, (const void *)&host_test_i,
                          "test_host_data_alias") != 0)
        return 1;
    if (open_guest(env, "libguest_registry_dlsym_hostdata.so", RTLD_NOW,
                   &h) != 0)
        return 1;
    if (h == NULL)
        return failf(env, "unknown+hostdata fixture failed to load: %s",
                     weft_engine_dlerror(env->e));
    if (lookup(env, h, "check_unknown_hostdata_alias", &fn) != 0)
        return 1;
    if (call_v_0(env, fn, &v) != 0)
        return 1;
    if (v != 1)
        return failf(env,
                     "UNKNOWN hostdata lookup applied stale function "
                     "alternate (dlsym address != data address)");
    teardown(env);
    return pass(env);
}

static int dummy_thread_fn(int x)
{
    return x + 1;
}

typedef struct thread_arg {
    weft_registry *reg;
    atomic_int errors;
} thread_arg;

static void *registry_thread(void *p)
{
    thread_arg *a = (thread_arg *)p;
    for (int i = 0; i < 200; ++i) {
        const weft_reg_entry *ent = NULL;
        int rc = weft_registry_register_func(
            a->reg, (const void *)&dummy_thread_fn, "dummy_thread_fn", "iFi",
            NULL);
        if (rc != WEFT_OK && rc != WEFT_ERR_CONFLICT) {
            atomic_fetch_add(&a->errors, 1);
            break;
        }
        rc = weft_registry_find_by_name(a->reg, "dummy_thread_fn",
                                        WEFT_REG_KIND_FUNC, &ent);
        if (rc != WEFT_OK || ent == NULL) {
            if (ent != NULL)
                weft_registry_entry_release(ent);
            atomic_fetch_add(&a->errors, 1);
            break;
        }
        weft_registry_entry_release(ent);
        ent = NULL;
        rc = weft_registry_unregister(a->reg, (const void *)&dummy_thread_fn,
                                      "dummy_thread_fn");
        if (rc != WEFT_OK) {
            atomic_fetch_add(&a->errors, 1);
            break;
        }
    }
    return NULL;
}

static int case_threaded(const case_env *env)
{
    pthread_t tid;
    thread_arg ta;
    void *h = NULL, *fn = NULL, *fn_r = NULL;
    int v = 0;
    if (register_hostfunc(env, (const void *)&host_test_i, "test_host_i",
                          "iFi", 1) != 0)
        return 1;
    if (register_hostdata(env, &g_host_data, "test_host_data") != 0)
        return 1;
    memset(&ta, 0, sizeof(ta));
    atomic_store(&ta.errors, 0);
    ta.reg = env->reg;
    if (pthread_create(&tid, NULL, registry_thread, &ta) != 0)
        return failf(env, "pthread_create failed");
    if (open_guest(env, "libguest_registry_main.so", RTLD_NOW, &h) != 0) {
        pthread_join(tid, NULL);
        return 1;
    }
    if (h == NULL) {
        pthread_join(tid, NULL);
        return failf(env, "threaded fixture load failed: %s",
                     weft_engine_dlerror(env->e));
    }
    if (lookup(env, h, "call_test_host_i", &fn) != 0 ||
        lookup(env, h, "read_test_host_data", &fn_r) != 0) {
        pthread_join(tid, NULL);
        return 1;
    }
    if (call_i_i(env, fn, 5, &v) != 0) {
        pthread_join(tid, NULL);
        return 1;
    }
    if (v != 22) {
        pthread_join(tid, NULL);
        return failf(env, "threaded hostfunc expected 22, got %d", v);
    }
    if (call_v_0(env, fn_r, &v) != 0) {
        pthread_join(tid, NULL);
        return 1;
    }
    if (v != 7 || atomic_load(&ta.errors) != 0) {
        pthread_join(tid, NULL);
        return failf(env, "threaded data/errors mismatch: v=%d errors=%d", v,
                     atomic_load(&ta.errors));
    }
    pthread_join(tid, NULL);
    teardown(env);
    return pass(env);
}

typedef int (*case_fn)(const case_env *env);

struct case_desc {
    const char *name;
    case_fn fn;
    int install_resolver;
};

static const struct case_desc k_cases[] = {
    { "no_resolver_wrapped", case_no_resolver_wrapped, 0 },
    { "no_resolver_emulated", case_no_resolver_emulated, 0 },
    { "hostfunc_now", case_hostfunc_now, 1 },
    { "hostdata", case_hostdata, 1 },
    { "priority_guest_lib", case_priority_guest_lib, 1 },
    { "priority_resolver_emulated", case_priority_resolver_emulated, 1 },
    { "priority_resolver_wrapped", case_priority_resolver_wrapped, 1 },
    { "missing_now", case_missing_now, 1 },
    { "lazy_late_register", case_lazy_late_register, 1 },
    { "unregister_resolution", case_unregister_resolution, 1 },
    { "lazy_unresolved_safe", case_lazy_unresolved_safe, 1 },
    { "guest_dlsym_failure_nonfatal", case_guest_dlsym_failure_nonfatal, 0 },
    { "hostdata_not_callable", case_hostdata_not_callable, 1 },
    { "hard_resolver_error", case_hard_resolver_error, 1 },
    { "unknown_hostdata_alternate", case_unknown_hostdata_alternate, 1 },
    { "threaded", case_threaded, 1 },
};

struct wait_result {
    int timed_out;
    int exited;
    int code;
    int signaled;
    int sig;
};

static int env_case_timeout_ms(void)
{
    const char *env = getenv("WEFT_CASE_TIMEOUT");
    if (env != NULL && env[0] != '\0') {
        char *end = NULL;
        long sec = strtol(env, &end, 10);
        if (end != NULL && *end == '\0' && sec > 0 && sec <= 120)
            return (int)(sec * 1000);
    }
    return 0;
}

static struct wait_result wait_child(pid_t pid, int timeout_ms)
{
    struct wait_result r;
    memset(&r, 0, sizeof(r));
    int status = 0;
    int waited = 0;
    int env_ms = env_case_timeout_ms();
    if (env_ms > 0)
        timeout_ms = env_ms;
    for (;;) {
        pid_t got = waitpid(pid, &status, WNOHANG);
        if (got == pid) {
            if (WIFSIGNALED(status))
                (void)kill(-pid, SIGKILL);
            if (WIFEXITED(status)) {
                r.exited = 1;
                r.code = WEXITSTATUS(status);
            } else if (WIFSIGNALED(status)) {
                r.signaled = 1;
                r.sig = WTERMSIG(status);
            }
            return r;
        }
        if (got < 0) {
            if (errno == EINTR)
                continue;
            return r;
        }
        if (waited >= timeout_ms) {
            (void)kill(-pid, SIGKILL);
            (void)kill(pid, SIGKILL);
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
                ;
            (void)kill(-pid, SIGKILL);
            r.timed_out = 1;
            if (WIFSIGNALED(status)) {
                r.signaled = 1;
                r.sig = WTERMSIG(status);
            }
            return r;
        }
        usleep(10000);
        waited += 10;
    }
}

static int run_case(const struct case_desc *desc, const char *dir, int dyn,
                    int no_fork)
{
    case_env env;
    int rc;
    const char *mode = dyn ? "dynarec" : "interp";
    memset(&env, 0, sizeof(env));
    env.name = desc->name;
    env.dir = dir;
    env.dynarec = dyn;
    if (no_fork) {
        rc = setup_env(&env, desc->name, dir, dyn, desc->install_resolver);
        if (rc != 0)
            return 1;
        return desc->fn(&env);
    }
    pid_t pid = fork();
    if (pid < 0) {
        printf("[FAIL] registry.%s.%s: fork failed: %s\n", desc->name, mode,
               strerror(errno));
        return 1;
    }
    if (pid == 0) {
        (void)setpgid(0, 0);
        rc = setup_env(&env, desc->name, dir, dyn, desc->install_resolver);
        if (rc != 0) {
            fflush(stdout);
            _exit(1);
        }
        rc = desc->fn(&env);
        fflush(stdout);
        _exit(rc == 0 ? 0 : 1);
    }
    (void)setpgid(pid, pid);
    struct wait_result r = wait_child(pid, 10000);
    if (r.timed_out) {
        printf("[FAIL] registry.%s.%s: child timed out (10s)\n", desc->name,
               mode);
        return 1;
    }
    if (r.signaled) {
        printf("[FAIL] registry.%s.%s: child terminated by signal %d\n",
               desc->name, mode, r.sig);
        return 1;
    }
    if (!r.exited || r.code != 0) {
        /* Child already printed the detailed [FAIL] line. */
        if (!r.exited)
            printf("[FAIL] registry.%s.%s: child wait failure\n", desc->name,
                   mode);
        return 1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    const char *dir = NULL;
    int no_fork = 0;
    int failures = 0;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--no-fork") == 0) {
            no_fork = 1;
        } else if (strcmp(argv[i], "--guests-dir") == 0 && i + 1 < argc) {
            dir = argv[++i];
        } else {
            fprintf(stderr, "[FAIL] registry: unknown argument: %s\n", argv[i]);
            return 2;
        }
    }
    if (dir == NULL) {
        fprintf(stderr, "[FAIL] registry: missing --guests-dir\n");
        return 2;
    }
    for (size_t i = 0; i < sizeof(k_cases) / sizeof(k_cases[0]); ++i) {
        for (int dyn = 0; dyn <= 1; ++dyn) {
            if (run_case(&k_cases[i], dir, dyn, no_fork) != 0)
                failures++;
        }
    }
    printf("registry summary: %d failure(s)\n", failures);
    return failures == 0 ? 0 : 1;
}
