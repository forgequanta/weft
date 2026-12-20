/*
 * Bridge/registry contract stress fixture (simplified lifecycle contract).
 *
 * Covers legal behavior without a real engine:
 *   - bridge calls match direct host calls for scalar, double, struct and
 *     inout-pointer signatures;
 *   - unregister immediately removes name/token lookup visibility without
 *     affecting other entries;
 *   - threads concurrently register/find/dispatch/unregister distinct entries;
 *   - dl_api ops.user pin during clear_ops/error_destroy.
 *
 * Post-unregister old pointers and same-entry dispatch/unregister overlaps are
 * caller UB under the simplified contract and are not asserted here.
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "abi/classify.h"
#include "abi/frame.h"
#include "abi/weft_abi.h"
#include "bridge/weft_bridge.h"
#include "loader/dl_api.h"
#include "registry/weft_registry.h"
#include "runtime/weft_runtime.h"
#include "sig/weft_sig.h"

#define PROBE_TIMEOUT_MS 5000
#define BRIDGE_THREADS 4
#define BRIDGE_ITERS 150

static uint64_t mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static void sleep_ms(int ms)
{
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}

static int parse_ok(const char *sig, weft_sig_parsed **out)
{
    char err[256];
    int rc;
    *out = NULL;
    err[0] = '\0';
    rc = weft_sig_parse(sig, out, err, sizeof(err));
    if (rc != WEFT_OK)
        fprintf(stderr, "parse(%s) failed: %s\n", sig, err);
    return rc;
}

static weft_abi_value val_int(uint64_t v)
{
    weft_abi_value x;
    memset(&x, 0, sizeof(x));
    x.kind = WEFT_ABI_VALUE_INT;
    x.u64 = v;
    return x;
}

static weft_abi_value val_f64(double d)
{
    weft_abi_value x;
    memset(&x, 0, sizeof(x));
    x.kind = WEFT_ABI_VALUE_F64;
    memcpy(&x.u64, &d, sizeof(d));
    return x;
}

static weft_abi_value val_mem(const void *p, size_t n)
{
    weft_abi_value x;
    memset(&x, 0, sizeof(x));
    x.kind = WEFT_ABI_VALUE_MEMORY;
    x.ptr = p;
    x.size = n;
    return x;
}

typedef struct test_frame {
    unsigned char stack_mem[2048] __attribute__((aligned(16)));
    weft_x64_call_frame packed;
    weft_bridge_frame frame;
} test_frame;

static int build_frame(const weft_sig_parsed *sig,
                       const weft_abi_value *args, void *sret, size_t sret_size,
                       test_frame *tf)
{
    char err[256];
    int rc;
    int i;

    memset(tf, 0, sizeof(*tf));
    tf->packed.stack = tf->stack_mem + 16;
    tf->packed.stack_size = sizeof(tf->stack_mem) - 16;
    err[0] = '\0';
    rc = weft_x64_pack_call(sig, args, sret, sret_size, &tf->packed, err,
                            sizeof(err));
    if (rc != WEFT_OK) {
        fprintf(stderr, "pack_call failed: %s\n", err);
        return rc;
    }
    tf->frame.regs.rdi = tf->packed.iregs[0];
    tf->frame.regs.rsi = tf->packed.iregs[1];
    tf->frame.regs.rdx = tf->packed.iregs[2];
    tf->frame.regs.rcx = tf->packed.iregs[3];
    tf->frame.regs.r8 = tf->packed.iregs[4];
    tf->frame.regs.r9 = tf->packed.iregs[5];
    for (i = 0; i < 8; i++) {
        tf->frame.regs.xmm[i][0] = tf->packed.xmm[i][0];
        tf->frame.regs.xmm[i][1] = tf->packed.xmm[i][1];
    }
    tf->frame.regs.rsp = (uint64_t)(uintptr_t)(tf->stack_mem + 8);
    return WEFT_OK;
}

static int unpack_result(const weft_sig_parsed *sig,
                         const weft_bridge_frame *out, weft_abi_value *ret)
{
    weft_x64_call_frame f;
    char err[256];
    int rc;

    memset(&f, 0, sizeof(f));
    f.rax = out->regs.rax;
    f.rdx = out->regs.rdx;
    f.xmm_ret[0][0] = out->regs.xmm[0][0];
    f.xmm_ret[0][1] = out->regs.xmm[0][1];
    f.xmm_ret[1][0] = out->regs.xmm[1][0];
    f.xmm_ret[1][1] = out->regs.xmm[1][1];
    memcpy(f.x87_ret, out->x87_ret, sizeof(f.x87_ret));
    err[0] = '\0';
    rc = weft_x64_unpack_return(&sig->ret, &f, ret, err, sizeof(err));
    if (rc != WEFT_OK)
        fprintf(stderr, "unpack_return failed: %s\n", err);
    return rc;
}

/* ------------------------------------------------------------------------- */
/* Bridge transparency matrix                                                */
/* ------------------------------------------------------------------------- */

typedef struct pair_s {
    int a;
    int b;
} pair_s;

static int host_add_i(int a, int b) { return a + b + 3; }
static double host_mix_d(double a, double b, double c) { return a + b * 2.0 + c; }
static pair_s host_pair(pair_s in)
{
    pair_s out;
    out.a = in.a + 5;
    out.b = in.b * 3;
    return out;
}
static int host_inout(int *p)
{
    *p += 9;
    return *p * 2;
}

static int check_call(const weft_reg_entry *ent, const char *sig_str,
                      const weft_abi_value *args, size_t nargs,
                      weft_abi_value *ret_out)
{
    weft_sig_parsed *sig = NULL;
    test_frame tf;
    weft_bridge_frame out;
    int rc;

    if (parse_ok(sig_str, &sig) != WEFT_OK)
        return 0;
    if (build_frame(sig, args, NULL, 0, &tf) != WEFT_OK) {
        weft_sig_free(sig);
        return 0;
    }
    memset(&out, 0, sizeof(out));
    rc = weft_bridge_call_entry(ent, &tf.frame, &out, NULL, 0);
    if (rc == WEFT_OK)
        rc = unpack_result(sig, &out, ret_out);
    (void)nargs;
    weft_sig_free(sig);
    return rc == WEFT_OK;
}

static int probe_bridge_transparency(void)
{
    weft_registry *reg = NULL;
    const weft_reg_entry *ent = NULL;
    weft_abi_value args[3];
    weft_abi_value ret;
    pair_s pin;
    pair_s pout;
    int iv = 7;
    int direct_iv;
    double direct_d;

    if (weft_registry_create(&reg) != WEFT_OK || reg == NULL)
        return 1;

    /* iFii */
    if (weft_hostfunc_register(reg, (const void *)&host_add_i, "h_add",
                               "iFii", &ent) != WEFT_OK ||
        weft_registry_find_by_name(reg, "h_add", WEFT_REG_KIND_FUNC, &ent) !=
            WEFT_OK)
        return 2;
    args[0] = val_int((uint64_t)(int64_t)-10);
    args[1] = val_int(4);
    memset(&ret, 0, sizeof(ret));
    if (!check_call(ent, "iFii", args, 2, &ret) ||
        (int32_t)ret.u64 != host_add_i(-10, 4))
        return 3;
    weft_registry_entry_release(ent);
    ent = NULL;

    /* dFdd */
    if (weft_hostfunc_register(reg, (const void *)&host_mix_d, "h_mix",
                               "dFddd", &ent) != WEFT_OK ||
        weft_registry_find_by_name(reg, "h_mix", WEFT_REG_KIND_FUNC, &ent) !=
            WEFT_OK)
        return 4;
    args[0] = val_f64(1.5);
    args[1] = val_f64(-2.25);
    args[2] = val_f64(4.0);
    memset(&ret, 0, sizeof(ret));
    direct_d = host_mix_d(1.5, -2.25, 4.0);
    if (!check_call(ent, "dFddd", args, 3, &ret)) {
        weft_registry_entry_release(ent);
        return 5;
    }
    {
        double got;
        memcpy(&got, &ret.u64, sizeof(got));
        if (got != direct_d) {
            weft_registry_entry_release(ent);
            return 6;
        }
    }
    weft_registry_entry_release(ent);
    ent = NULL;

    /* H{ii}FH{ii} */
    if (weft_hostfunc_register(reg, (const void *)&host_pair, "h_pair",
                               "H{ii}FH{ii}", &ent) != WEFT_OK ||
        weft_registry_find_by_name(reg, "h_pair", WEFT_REG_KIND_FUNC, &ent) !=
            WEFT_OK)
        return 7;
    pin.a = 7;
    pin.b = -4;
    pout = host_pair(pin);
    args[0] = val_mem(&pin, sizeof(pin));
    memset(&ret, 0, sizeof(ret));
    if (!check_call(ent, "H{ii}FH{ii}", args, 1, &ret) ||
        ret.kind != WEFT_ABI_VALUE_MEMORY || ret.size != sizeof(pair_s)) {
        weft_registry_entry_release(ent);
        return 8;
    }
    {
        pair_s got;
        memcpy(&got, ret.ptr != NULL ? ret.ptr : ret.bytes, sizeof(got));
        if (got.a != pout.a || got.b != pout.b) {
            weft_registry_entry_release(ent);
            return 9;
        }
    }
    weft_registry_entry_release(ent);
    ent = NULL;

    /* iFp with inout pointer mutation */
    if (weft_hostfunc_register(reg, (const void *)&host_inout, "h_io",
                               "iFp", &ent) != WEFT_OK ||
        weft_registry_find_by_name(reg, "h_io", WEFT_REG_KIND_FUNC, &ent) !=
            WEFT_OK)
        return 10;
    direct_iv = iv;
    {
        int direct_ret = host_inout(&direct_iv);
        args[0] = val_int((uint64_t)(uintptr_t)&iv);
        memset(&ret, 0, sizeof(ret));
        if (!check_call(ent, "iFp", args, 1, &ret) ||
            (int32_t)ret.u64 != direct_ret || iv != direct_iv) {
            weft_registry_entry_release(ent);
            return 11;
        }
    }
    weft_registry_entry_release(ent);
    weft_registry_destroy(reg);
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Unregister visibility                                                     */
/* ------------------------------------------------------------------------- */

static int probe_unregister_visibility(void)
{
    weft_registry *reg = NULL;
    const weft_reg_entry *ent = NULL;
    uint32_t token = 0;
    int rc;

    if (weft_registry_create(&reg) != WEFT_OK || reg == NULL)
        return 1;
    if (weft_hostfunc_register(reg, (const void *)&host_add_i, "u_add",
                               "iFii", &ent) != WEFT_OK ||
        weft_hostfunc_register(reg, (const void *)&host_inout, "u_io",
                               "iFp", &ent) != WEFT_OK)
        return 2;
    if (weft_registry_find_by_name(reg, "u_add", WEFT_REG_KIND_FUNC, &ent) !=
        WEFT_OK)
        return 3;
    token = atomic_load(&ent->token);
    weft_registry_entry_release(ent);
    ent = NULL;
    if (weft_hostfunc_unregister(reg, (const void *)&host_add_i, "u_add") !=
        WEFT_OK)
        return 4;
    if (weft_registry_find_by_name(reg, "u_add", WEFT_REG_KIND_FUNC, &ent) !=
        WEFT_ERR_NOT_FOUND)
        return 5;
    if (weft_registry_find_by_token(reg, token, &ent) != WEFT_ERR_NOT_FOUND)
        return 6;
    if (weft_hostfunc_unregister(reg, (const void *)&host_add_i, "u_add") !=
        WEFT_ERR_NOT_FOUND)
        return 7;
    /* Other entry remains resolvable/callable. */
    if (weft_registry_find_by_name(reg, "u_io", WEFT_REG_KIND_FUNC, &ent) !=
        WEFT_OK)
        return 8;
    {
        int iv = 1;
        weft_abi_value args[1];
        weft_abi_value ret;
        args[0] = val_int((uint64_t)(uintptr_t)&iv);
        memset(&ret, 0, sizeof(ret));
        if (!check_call(ent, "iFp", args, 1, &ret) || iv != 10 ||
            (int32_t)ret.u64 != 20) {
            weft_registry_entry_release(ent);
            return 9;
        }
    }
    weft_registry_entry_release(ent);
    weft_registry_destroy(reg);
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Legal concurrent distinct entries                                         */
/* ------------------------------------------------------------------------- */

typedef struct conc_arg {
    weft_registry *reg;
    int tid;
    int errors;
} conc_arg;

static int conc_host(int x) { return x + 1; }

static void *conc_worker(void *opaque)
{
    conc_arg *a = (conc_arg *)opaque;
    char name[64];
    int i;

    snprintf(name, sizeof(name), "conc_entry_%d", a->tid);
    for (i = 0; i < BRIDGE_ITERS; i++) {
        const weft_reg_entry *ent = NULL;
        uint32_t token;
        weft_guest_regs regs;
        weft_guest_regs out;
        char err[128];
        if (weft_hostfunc_register(a->reg, (const void *)&conc_host, name,
                                   "iFi", &ent) != WEFT_OK) {
            a->errors++;
            break;
        }
        if (weft_registry_find_by_name(a->reg, name, WEFT_REG_KIND_FUNC,
                                       &ent) != WEFT_OK ||
            ent == NULL) {
            a->errors++;
            break;
        }
        token = atomic_load(&ent->token);
        memset(&regs, 0, sizeof(regs));
        memset(&out, 0, sizeof(out));
        regs.rdi = (uint64_t)(int64_t)(i + a->tid * 1000);
        err[0] = '\0';
        if (weft_bridge_dispatch(a->reg, token, &regs, &out, err,
                                 sizeof(err)) != WEFT_OK ||
            (int32_t)out.rax != i + a->tid * 1000 + 1) {
            a->errors++;
            weft_registry_entry_release(ent);
            break;
        }
        weft_registry_entry_release(ent);
        if (weft_hostfunc_unregister(a->reg, (const void *)&conc_host, name) !=
            WEFT_OK) {
            a->errors++;
            break;
        }
    }
    return NULL;
}

static int probe_concurrent_distinct_entries(void)
{
    weft_registry *reg = NULL;
    pthread_t th[BRIDGE_THREADS];
    conc_arg args[BRIDGE_THREADS];
    int errors = 0;
    int i;

    if (weft_registry_create(&reg) != WEFT_OK || reg == NULL)
        return 1;
    memset(args, 0, sizeof(args));
    for (i = 0; i < BRIDGE_THREADS; i++) {
        args[i].reg = reg;
        args[i].tid = i;
        if (pthread_create(&th[i], NULL, conc_worker, &args[i]) != 0)
            return 2;
    }
    for (i = 0; i < BRIDGE_THREADS; i++) {
        pthread_join(th[i], NULL);
        errors += args[i].errors;
    }
    weft_registry_destroy(reg);
    return errors == 0 ? 0 : 3;
}

/* ------------------------------------------------------------------------- */
/* dl_api ops.user pin during clear_ops/error_destroy                        */
/* ------------------------------------------------------------------------- */

#define STRESS_PIN_MAGIC 0x5A17C0DE

typedef struct pin_user {
    int magic;
    int pad[7];
} pin_user;

static atomic_int g_pin_entered;
static atomic_int g_pin_freed;
static atomic_int g_pin_ok;

static void pin_wait_user(void *user)
{
    pin_user *u = (pin_user *)user;
    uint64_t deadline;

    atomic_store_explicit(&g_pin_entered, 1, memory_order_release);
    deadline = mono_ms() + 200;
    while (!atomic_load_explicit(&g_pin_freed, memory_order_acquire) &&
           mono_ms() < deadline)
        sleep_ms(1);
    if (u != NULL && u->magic == STRESS_PIN_MAGIC)
        atomic_store_explicit(&g_pin_ok, 1, memory_order_release);
}

static int pin_dlapi_dlsym(const weft_ctx *ctx, void *handle,
                           const char *symbol, void **out, void *user)
{
    (void)ctx;
    (void)handle;
    (void)symbol;
    if (out)
        *out = NULL;
    pin_wait_user(user);
    return WEFT_ERR_NOT_FOUND;
}

static int pin_dlapi_dlinfo(const weft_ctx *ctx, void *handle, int request,
                            void *arg, void *user)
{
    (void)ctx;
    (void)handle;
    (void)request;
    (void)arg;
    pin_wait_user(user);
    return WEFT_OK;
}

typedef struct pin_clear_arg {
    weft_ctx *w;
    pin_user *u;
} pin_clear_arg;

static void pin_poison_and_free(pin_user *u)
{
    size_t i;

    memset(u, 0, sizeof(*u));
    free(u);
    for (i = 16; i <= 256; i += 16) {
        void *p = malloc(i);
        if (p != NULL)
            memset(p, 0x41, i);
    }
}

static void *pin_clear_worker(void *opaque)
{
    pin_clear_arg *a = (pin_clear_arg *)opaque;

    while (!atomic_load_explicit(&g_pin_entered, memory_order_acquire))
        sleep_ms(1);
    (void)weft_dlapi_clear_ops(a->w);
    weft_dlapi_error_destroy(a->w);
    pin_poison_and_free(a->u);
    atomic_store_explicit(&g_pin_freed, 1, memory_order_release);
    return NULL;
}

static int dlapi_pin_child(void)
{
    pin_user *u;
    pin_clear_arg ca;
    pthread_t th;
    weft_dlapi_ops ops;

    u = (pin_user *)calloc(1, sizeof(*u));
    if (u == NULL)
        return 2;
    u->magic = STRESS_PIN_MAGIC;
    memset(&ops, 0, sizeof(ops));
    ops.dlsym = pin_dlapi_dlsym;
    ops.dlinfo = pin_dlapi_dlinfo;
    ops.user = u;
    if (weft_dlapi_set_ops(NULL, &ops) != WEFT_OK ||
        weft_dlapi_register_handle(NULL, (void *)(uintptr_t)0x1234) !=
            WEFT_OK) {
        free(u);
        weft_dlapi_error_destroy(NULL);
        return 3;
    }
    atomic_store(&g_pin_entered, 0);
    atomic_store(&g_pin_freed, 0);
    atomic_store(&g_pin_ok, 0);
    ca.w = NULL;
    ca.u = u;
    if (pthread_create(&th, NULL, pin_clear_worker, &ca) != 0) {
        pin_poison_and_free(u);
        weft_dlapi_error_destroy(NULL);
        return 4;
    }
    (void)weft_dlapi_dlsym(NULL, (void *)(uintptr_t)0x1234, "pinned_sym");
    pthread_join(th, NULL);
    if (atomic_load(&g_pin_ok) != 1) {
        fprintf(stderr,
                "[FAIL] stress.callback.bridge_contract: LIF-17 dl_api "
                "ops.user freed while hook in flight\n");
        weft_dlapi_error_destroy(NULL);
        return 5;
    }
    weft_dlapi_error_destroy(NULL);
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Fork isolation + main                                                     */
/* ------------------------------------------------------------------------- */

typedef int (*probe_fn)(void);

static int run_probe_timeout(const char *name, probe_fn fn)
{
    pid_t pid = fork();
    int status = 0;
    uint64_t deadline;

    if (pid < 0)
        return 0;
    if (pid == 0) {
        int rc;
        (void)setpgid(0, 0);
        alarm(20);
        rc = fn();
        _exit(rc);
    }
    (void)setpgid(pid, pid);
    deadline = mono_ms() + PROBE_TIMEOUT_MS;
    for (;;) {
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid)
            break;
        if (r < 0)
            return 0;
        if (mono_ms() >= deadline) {
            (void)kill(-pid, SIGKILL);
            (void)kill(pid, SIGKILL);
            (void)waitpid(pid, &status, 0);
            fprintf(stderr, "[FAIL] stress.callback.bridge_contract.%s: "
                            "timed out\n", name);
            return 0;
        }
        sleep_ms(1);
    }
    if (WIFEXITED(status) && WEXITSTATUS(status) == 0)
        return 1;
    if (WIFSIGNALED(status))
        fprintf(stderr, "[FAIL] stress.callback.bridge_contract.%s: signal %d\n",
                name, WTERMSIG(status));
    else if (WIFEXITED(status))
        fprintf(stderr, "[FAIL] stress.callback.bridge_contract.%s: exit %d\n",
                name, WEXITSTATUS(status));
    return 0;
}

static int bridge_transparency_probe(void)
{
    return probe_bridge_transparency();
}

static int unregister_visibility_probe(void)
{
    return probe_unregister_visibility();
}

static int concurrent_distinct_probe(void)
{
    return probe_concurrent_distinct_entries();
}

int main(void)
{
    int failed = 0;

    alarm(90);
    if (!run_probe_timeout("transparency", bridge_transparency_probe))
        failed++;
    if (!run_probe_timeout("unregister_visibility",
                           unregister_visibility_probe))
        failed++;
    if (!run_probe_timeout("concurrent_distinct",
                           concurrent_distinct_probe))
        failed++;
    if (!run_probe_timeout("dlapi_ops_pin", dlapi_pin_child))
        failed++;

    if (failed != 0) {
        fprintf(stderr,
                "[FAIL] stress.callback.bridge_contract: %d probe(s) failed\n",
                failed);
        return 1;
    }
    printf("[PASS] stress.callback.bridge_contract\n");
    fflush(stdout);
    return 0;
}
