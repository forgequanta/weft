/*
 * Task 3.2 stress fixture: callback/bridge contract red tests.
 *
 * Probes (each runs in its own fork child process group with a finite
 * per-probe timeout; a crash/UAF/deadlock is reported as FAIL with exit or
 * signal diagnostics and the process group is killed, never left hanging):
 *
 *   1. ABBA / lock-order regression guard:
 *      Thread A resolves a symbol through the mock engine while the engine
 *      "op_lock" is held; thread B registers a hostfunc whose engine
 *      make_bridge hook waits on a deterministic latch. Inside the resolver
 *      path (while holding op_lock) thread A calls weft_register_hostdata,
 *      which needs the callback module lock. With the old lock order (B held
 *      the callback lock while calling engine hooks), A blocks on the callback
 *      lock while B waits on the latch/op_lock -> certain deadlock. After task
 *      2.6 moved engine hook calls outside internal locks this probe passes:
 *      it is a regression guard for 3.3/3.4/3.5, NOT a 3.2 red test.
 *
 *   2. Registration rollback TOCTOU (ABI-09, RED):
 *      Two threads register the same hostfunc; make_bridge call #1 fails after
 *      thread #2 has already published its bridge. The failing call's rollback
 *      must only remove the entry it created; the concurrently published entry
 *      must remain resolvable. Pre-3.3/3.5 unconditionally unregisters ->
 *      resolver returns NOT_FOUND.
 *
 *   3. Signature API ops.user pin during clear_ops (LIF-17, RED):
 *      dlsym hook blocks while another thread calls
 *      weft_api_signature_clear_ops() and frees/poisons ops.user.
 *
 *   4. dl_api ops.user pin during clear_ops/error_destroy (LIF-17, RED):
 *      Uses weft_dlapi_set_ops + registered handle + weft_dlapi_dlsym/dlinfo;
 *      hook blocks while another thread calls weft_dlapi_clear_ops() +
 *      weft_dlapi_error_destroy() and frees/poisons ops.user.
 *
 * Contract chosen for 3.4 (also documented in test_dlclose.c):
 *   clear_ops()/error_destroy() (and signature_api clear_ops/set_ops) MUST
 *   quiesce already-copied in-flight hook invocations before returning (wait
 *   for them to leave the hook) OR use an explicit pin/release contract with
 *   equivalent lifetime guarantee, so callers may free ops.user after the call
 *   returns. The hooks use a bounded 200ms wait so a blocking quiesce
 *   implementation cannot deadlock the test.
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

#include "api/signature_api.h"
#include "loader/dl_api.h"
#include "runtime/weft_runtime.h"

#define PROBE_TIMEOUT_MS 5000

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

/* ------------------------------------------------------------------------- */
/* Mock engine                                                              */
/* ------------------------------------------------------------------------- */

static pthread_mutex_t g_op_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_engine_tok;
static int g_handle_tok;
static int g_sym_tok;
static int g_bridge_tok;
static weft_engine_symbol_resolver_fn g_res_fn;
static void *g_res_user;
static weft_engine_callback_dispatch_fn g_disp_fn;
static void *g_disp_user;
static atomic_int g_make_calls;
static atomic_int g_fail_first_make;

/* Deterministic ABBA gate state. */
static atomic_int g_abba_gate;
static atomic_int g_abba_start;
static atomic_int g_hook_entered;
static atomic_int g_hook_release;
static atomic_int g_data_done;
static atomic_int g_data_rc;
static atomic_int g_dlsym_done;
static weft_ctx *g_abba_ctx;
static int g_abba_data_sym;

static void mock_reset(void)
{
    pthread_mutex_lock(&g_op_lock);
    g_res_fn = NULL;
    g_res_user = NULL;
    g_disp_fn = NULL;
    g_disp_user = NULL;
    pthread_mutex_unlock(&g_op_lock);
    atomic_store(&g_make_calls, 0);
    atomic_store(&g_fail_first_make, 0);
    atomic_store(&g_abba_gate, 0);
    atomic_store(&g_abba_start, 0);
    atomic_store(&g_hook_entered, 0);
    atomic_store(&g_hook_release, 0);
    atomic_store(&g_data_done, 0);
    atomic_store(&g_data_rc, -999);
    atomic_store(&g_dlsym_done, 0);
    g_abba_ctx = NULL;
}

int weft_engine_init(const weft_engine_config *cfg, weft_engine **out)
{
    (void)cfg;
    if (out == NULL)
        return WEFT_ERR_INVALID;
    *out = (weft_engine *)(void *)&g_engine_tok;
    return WEFT_OK;
}
void weft_engine_cleanup(weft_engine *e) { (void)e; }
void *weft_engine_dlopen(weft_engine *e, const char *p, int m)
{
    (void)e;
    (void)p;
    (void)m;
    return (void *)&g_handle_tok;
}
void *weft_engine_dlsym(weft_engine *e, void *handle, const char *name)
{
    weft_engine_symbol_resolver_fn fn;
    void *user;
    uintptr_t addr = 0;
    char err[128];
    int rc;

    (void)e;
    (void)handle;
    /* Simulate box64 my_dlsym holding engine op_lock while invoking the
     * Weft symbol resolver. */
    pthread_mutex_lock(&g_op_lock);
    if (atomic_load_explicit(&g_abba_gate, memory_order_acquire)) {
        fn = g_res_fn;
        user = g_res_user;
        if (fn != NULL && name != NULL) {
            err[0] = '\0';
            (void)fn(user, name, "stress", WEFT_SYMBOL_KIND_FUNC, &addr, NULL,
                     NULL, err, sizeof(err));
        }
        /* Deterministic latch: wait until the registration thread is inside
         * the engine make_bridge hook, then take the callback module lock via
         * weft_register_hostdata while still holding op_lock. */
        while (!atomic_load_explicit(&g_hook_entered, memory_order_acquire))
            sleep_ms(1);
        atomic_store_explicit(&g_data_rc, -999, memory_order_release);
        atomic_store_explicit(
            &g_data_rc,
            weft_register_hostdata(g_abba_ctx,
                                   (const void *)&g_abba_data_sym,
                                   "abba_gate_data"),
            memory_order_release);
        atomic_store_explicit(&g_data_done, 1, memory_order_release);
        atomic_store_explicit(&g_hook_release, 1, memory_order_release);
        atomic_store_explicit(&g_dlsym_done, 1, memory_order_release);
        pthread_mutex_unlock(&g_op_lock);
        return (void *)&g_sym_tok;
    }
    fn = g_res_fn;
    user = g_res_user;
    if (fn != NULL && name != NULL) {
        err[0] = '\0';
        rc = fn(user, name, "stress", WEFT_SYMBOL_KIND_FUNC, &addr, NULL, NULL,
                err, sizeof(err));
        if (rc == WEFT_OK && addr != 0) {
            pthread_mutex_unlock(&g_op_lock);
            return (void *)addr;
        }
    }
    pthread_mutex_unlock(&g_op_lock);
    return (void *)&g_sym_tok;
}
int weft_engine_dlclose(weft_engine *e, void *h)
{
    (void)e;
    (void)h;
    return WEFT_OK;
}
int weft_engine_dlinfo(weft_engine *e, void *h, int r, void *a)
{
    (void)e;
    (void)h;
    (void)r;
    (void)a;
    return WEFT_OK;
}
const char *weft_engine_dlerror(weft_engine *e)
{
    (void)e;
    return "mock bridge contract error";
}
int weft_engine_call(weft_engine *e, void *entry, weft_guest_regs *regs)
{
    (void)e;
    (void)entry;
    if (regs)
        regs->rax = 0;
    return WEFT_OK;
}
void *weft_engine_make_callback_bridge(weft_engine *e, const void *host_entry,
                                       const char *sig, uint32_t token)
{
    int n;

    (void)e;
    (void)host_entry;
    (void)sig;
    (void)token;
    if (atomic_load_explicit(&g_abba_gate, memory_order_acquire)) {
        /* Wait for the dlsym thread to reach the latch while it holds
         * op_lock. Old lock order holds the callback lock here -> A's
         * weft_register_hostdata blocks -> deadlock. */
        atomic_store_explicit(&g_hook_entered, 1, memory_order_release);
        while (!atomic_load_explicit(&g_hook_release, memory_order_acquire))
            sleep_ms(1);
    }
    pthread_mutex_lock(&g_op_lock);
    n = atomic_fetch_add(&g_make_calls, 1) + 1;
    pthread_mutex_unlock(&g_op_lock);
    if (atomic_load(&g_fail_first_make) && n == 1) {
        /* Give the concurrent registration time to publish its bridge and
         * bind it before this failing call rolls back. */
        sleep_ms(100);
        return NULL;
    }
    return (void *)&g_bridge_tok;
}
int weft_engine_set_symbol_resolver(weft_engine *e, void *fn, void *user)
{
    (void)e;
    pthread_mutex_lock(&g_op_lock);
    g_res_fn = (weft_engine_symbol_resolver_fn)fn;
    g_res_user = fn ? user : NULL;
    pthread_mutex_unlock(&g_op_lock);
    return WEFT_OK;
}
int weft_engine_set_callback_dispatcher(weft_engine *e,
                                        weft_engine_callback_dispatch_fn fn,
                                        void *user)
{
    (void)e;
    pthread_mutex_lock(&g_op_lock);
    g_disp_fn = fn;
    g_disp_user = fn ? user : NULL;
    pthread_mutex_unlock(&g_op_lock);
    return WEFT_OK;
}
int weft_engine_invalidate_callback_bridge(weft_engine *e, const void *h,
                                           const char *sig)
{
    (void)e;
    (void)h;
    (void)sig;
    pthread_mutex_lock(&g_op_lock);
    pthread_mutex_unlock(&g_op_lock);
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

/* ------------------------------------------------------------------------- */
/* Fork isolation with finite per-probe timeout                             */
/* ------------------------------------------------------------------------- */

static int run_probe_timeout(const char *name, int (*fn)(void))
{
    pid_t pid = fork();
    int status = 0;
    uint64_t deadline;
    int timed_out = 0;

    if (pid < 0) {
        fprintf(stderr,
                "[FAIL] stress.callback.bridge_contract.%s: fork failed\n",
                name);
        return 0;
    }
    if (pid == 0) {
        int rc;
        (void)setpgid(0, 0);
        alarm(PROBE_TIMEOUT_MS / 1000 + 2);
        rc = fn();
        _exit(rc);
    }
    (void)setpgid(pid, pid);
    deadline = mono_ms() + PROBE_TIMEOUT_MS;
    for (;;) {
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid)
            break;
        if (r < 0) {
            fprintf(stderr,
                    "[FAIL] stress.callback.bridge_contract.%s: waitpid "
                    "failed\n",
                    name);
            return 0;
        }
        if (mono_ms() >= deadline) {
            timed_out = 1;
            (void)kill(-pid, SIGKILL);
            (void)kill(pid, SIGKILL);
            (void)waitpid(pid, &status, 0);
            break;
        }
        sleep_ms(1);
    }
    (void)kill(-pid, SIGKILL);
    if (timed_out) {
        fprintf(stderr,
                "[FAIL] stress.callback.bridge_contract.%s: timed out after "
                "%dms (deadlock/livelock)\n",
                name, PROBE_TIMEOUT_MS);
        return 0;
    }
    if (WIFEXITED(status)) {
        if (WEXITSTATUS(status) != 0) {
            fprintf(stderr,
                    "[FAIL] stress.callback.bridge_contract.%s: child exit=%d\n",
                    name, WEXITSTATUS(status));
            return 0;
        }
        return 1;
    }
    if (WIFSIGNALED(status))
        fprintf(stderr,
                "[FAIL] stress.callback.bridge_contract.%s: child signal=%d\n",
                name, WTERMSIG(status));
    else
        fprintf(stderr,
                "[FAIL] stress.callback.bridge_contract.%s: abnormal status=%d\n",
                name, status);
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Probe 1: ABBA lock-order deterministic gate (regression guard)            */
/* ------------------------------------------------------------------------- */

static int abba_host(int x) { return x + 4; }
static int abba_gate_host(int x) { return x + 9; }

typedef struct abba_arg {
    weft_ctx *w;
    void *handle;
    int rc;
} abba_arg;

static void *abba_dlsym_worker(void *opaque)
{
    abba_arg *a = (abba_arg *)opaque;

    while (!atomic_load_explicit(&g_abba_start, memory_order_acquire))
        sleep_ms(1);
    (void)weft_dlsym(a->w, a->handle, "resolve_me");
    return NULL;
}

static void *abba_register_worker(void *opaque)
{
    abba_arg *a = (abba_arg *)opaque;

    while (!atomic_load_explicit(&g_abba_start, memory_order_acquire))
        sleep_ms(1);
    a->rc = weft_register_hostfunc(a->w, (const void *)&abba_gate_host,
                                   "abba_gate_fn", "iFi");
    return NULL;
}

static int abba_child(void)
{
    weft_ctx *w;
    void *h;
    abba_arg da;
    abba_arg ra;
    pthread_t dlsym_th, reg_th;
    int ok = 1;

    mock_reset();
    w = weft_load(NULL);
    if (w == NULL)
        return 1;
    h = weft_dlopen(w, "/mock/abba.so", 0);
    if (h == NULL) {
        weft_unload(w);
        return 2;
    }
    if (weft_register_hostfunc(w, (const void *)&abba_host, "resolve_me",
                               "iFi") != WEFT_OK) {
        weft_unload(w);
        return 3;
    }
    g_abba_ctx = w;
    atomic_store(&g_abba_gate, 1);

    da.w = w;
    da.handle = h;
    da.rc = 0;
    ra.w = w;
    ra.handle = h;
    ra.rc = -999;
    if (pthread_create(&dlsym_th, NULL, abba_dlsym_worker, &da) != 0) {
        weft_unload(w);
        return 4;
    }
    if (pthread_create(&reg_th, NULL, abba_register_worker, &ra) != 0) {
        atomic_store(&g_abba_start, 1);
        pthread_join(dlsym_th, NULL);
        weft_unload(w);
        return 5;
    }
    atomic_store_explicit(&g_abba_start, 1, memory_order_release);
    pthread_join(dlsym_th, NULL);
    pthread_join(reg_th, NULL);
    atomic_store(&g_abba_gate, 0);

    /* Progress assertions: both paths must have actually run. */
    if (!atomic_load(&g_hook_entered) || !atomic_load(&g_data_done) ||
        !atomic_load(&g_dlsym_done) ||
        atomic_load(&g_data_rc) != WEFT_OK || ra.rc != WEFT_OK)
        ok = 0;
    if (!ok) {
        fprintf(stderr,
                "[FAIL] stress.callback.bridge_contract.abba: progress check "
                "failed (hook_entered=%d data_done=%d data_rc=%d "
                "dlsym_done=%d reg_rc=%d)\n",
                atomic_load(&g_hook_entered), atomic_load(&g_data_done),
                atomic_load(&g_data_rc), atomic_load(&g_dlsym_done), ra.rc);
    }
    weft_unload(w);
    return ok ? 0 : 1;
}

/* ------------------------------------------------------------------------- */
/* Probe 2: registration rollback TOCTOU (ABI-09)                            */
/* ------------------------------------------------------------------------- */

static int toctou_host(int x) { return x * 2; }

typedef struct toctou_arg {
    weft_ctx *w;
    pthread_barrier_t *bar;
    int rc;
} toctou_arg;

static void *toctou_worker(void *opaque)
{
    toctou_arg *a = (toctou_arg *)opaque;

    pthread_barrier_wait(a->bar);
    a->rc = weft_register_hostfunc(a->w, (const void *)&toctou_host,
                                   "toctou_fn", "iFi");
    return NULL;
}

static int toctou_child(void)
{
    weft_ctx *w;
    pthread_barrier_t bar;
    pthread_t th[2];
    toctou_arg args[2];
    weft_engine_symbol_resolver_fn res_fn = NULL;
    void *res_user = NULL;
    uintptr_t addr = 0;
    char err[256];
    int rc;
    int ok_count = 0;
    int fail_count = 0;
    int ret = 0;

    mock_reset();
    atomic_store(&g_fail_first_make, 1);
    w = weft_load(NULL);
    if (w == NULL)
        return 1;
    if (pthread_barrier_init(&bar, NULL, 2) != 0) {
        weft_unload(w);
        return 2;
    }
    for (int i = 0; i < 2; i++) {
        args[i].w = w;
        args[i].bar = &bar;
        args[i].rc = -999;
        if (pthread_create(&th[i], NULL, toctou_worker, &args[i]) != 0) {
            pthread_barrier_destroy(&bar);
            weft_unload(w);
            return 3;
        }
    }
    for (int i = 0; i < 2; i++)
        pthread_join(th[i], NULL);
    pthread_barrier_destroy(&bar);
    for (int i = 0; i < 2; i++) {
        if (args[i].rc == WEFT_OK)
            ok_count++;
        else
            fail_count++;
    }
    if (ok_count != 1 || fail_count != 1) {
        fprintf(stderr,
                "[FAIL] stress.callback.bridge_contract.toctou: expected one "
                "OK and one failure, got ok=%d fail=%d\n",
                ok_count, fail_count);
        ret = 4;
        goto cleanup;
    }
    if (atomic_load(&g_make_calls) < 2) {
        fprintf(stderr,
                "[FAIL] stress.callback.bridge_contract.toctou: make_bridge "
                "was not called concurrently for both registrations\n");
        ret = 5;
        goto cleanup;
    }

    pthread_mutex_lock(&g_op_lock);
    res_fn = g_res_fn;
    res_user = g_res_user;
    pthread_mutex_unlock(&g_op_lock);
    if (res_fn == NULL || res_user == NULL) {
        fprintf(stderr,
                "[FAIL] stress.callback.bridge_contract.toctou: resolver hook "
                "not installed by first registration\n");
        ret = 6;
        goto cleanup;
    }
    err[0] = '\0';
    rc = res_fn(res_user, "toctou_fn", "stress", WEFT_SYMBOL_KIND_FUNC,
                &addr, NULL, NULL, err, sizeof(err));
    if (rc != WEFT_OK || addr == 0) {
        fprintf(stderr,
                "[FAIL] stress.callback.bridge_contract: ABI-09 rollback "
                "removed concurrently published entry (resolver rc=%d err=%s)\n",
                rc, err[0] ? err : "(none)");
        ret = 7;
        goto cleanup;
    }
cleanup:
    weft_unload(w);
    return ret;
}

/* ------------------------------------------------------------------------- */
/* Probe 3/4: ops.user pin during clear_ops/error_destroy (LIF-17)           */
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

static int pin_sig_dlsym(weft_ctx *w, void *handle, const char *name,
                         void **out_entry, void *user)
{
    (void)w;
    (void)handle;
    (void)name;
    if (out_entry)
        *out_entry = NULL;
    pin_wait_user(user);
    return WEFT_ERR_NOT_FOUND;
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
    int mode; /* 0 = signature_api, 1 = dl_api */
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
    /* Contract: clear_ops/error_destroy quiesce copied in-flight hooks before
     * returning (or pin ops.user equivalently), so the caller may free
     * ops.user after these calls return. The hook's 200ms bound makes a
     * blocking quiesce implementation safe in this test. */
    if (a->mode == 0) {
        (void)weft_api_signature_clear_ops(a->w);
    } else {
        (void)weft_dlapi_clear_ops(a->w);
        weft_dlapi_error_destroy(a->w);
    }
    pin_poison_and_free(a->u);
    atomic_store_explicit(&g_pin_freed, 1, memory_order_release);
    return NULL;
}

static int pin_child(int mode)
{
    weft_ctx *w = NULL;
    pin_user *u;
    pin_clear_arg ca;
    pthread_t th;
    void *stub;
    int ret = 0;

    mock_reset();
    if (mode == 0) {
        weft_api_signature_ops ops;
        w = weft_load(NULL);
        if (w == NULL)
            return 1;
        u = (pin_user *)calloc(1, sizeof(*u));
        if (u == NULL) {
            weft_unload(w);
            return 2;
        }
        u->magic = STRESS_PIN_MAGIC;
        memset(&ops, 0, sizeof(ops));
        ops.dlsym = pin_sig_dlsym;
        ops.user = u;
        if (weft_api_signature_set_ops(w, &ops) != WEFT_OK) {
            free(u);
            weft_unload(w);
            return 3;
        }
    } else {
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
    }
    atomic_store(&g_pin_entered, 0);
    atomic_store(&g_pin_freed, 0);
    atomic_store(&g_pin_ok, 0);
    ca.w = w;
    ca.u = u;
    ca.mode = mode;
    if (pthread_create(&th, NULL, pin_clear_worker, &ca) != 0) {
        pin_poison_and_free(u);
        if (mode == 0)
            weft_unload(w);
        else
            weft_dlapi_error_destroy(NULL);
        return 4;
    }
    if (mode == 0) {
        stub = weft_dlsym_with_signature(w, (void *)(uintptr_t)0x1234,
                                         "pinned_sym", "iFii");
        (void)stub;
    } else {
        (void)weft_dlapi_dlsym(NULL, (void *)(uintptr_t)0x1234, "pinned_sym");
    }
    pthread_join(th, NULL);
    if (atomic_load(&g_pin_ok) != 1) {
        fprintf(stderr,
                "[FAIL] stress.callback.bridge_contract: LIF-17 %s ops.user "
                "freed while hook in flight\n",
                mode == 0 ? "signature_api" : "dl_api");
        ret = 5;
    }
    if (mode == 0) {
        weft_unload(w);
    } else {
        weft_dlapi_error_destroy(NULL);
    }
    return ret;
}

static int sig_pin_child(void) { return pin_child(0); }
static int dlapi_pin_child(void) { return pin_child(1); }

/* ------------------------------------------------------------------------- */
/* Main                                                                      */
/* ------------------------------------------------------------------------- */

int main(void)
{
    int failed = 0;

    alarm(60); /* last-resort guard; every probe has its own 5s timeout */
    if (!run_probe_timeout("abba", abba_child))
        failed++;
    if (!run_probe_timeout("toctou", toctou_child))
        failed++;
    if (!run_probe_timeout("sig_ops_pin", sig_pin_child))
        failed++;
    if (!run_probe_timeout("dlapi_ops_pin", dlapi_pin_child))
        failed++;

    if (failed != 0) {
        fprintf(stderr,
                "[FAIL] stress.callback.bridge_contract: %d probe(s) failed\n",
                failed);
        return 1;
    }
    printf("[PASS] stress.callback.bridge_contract: concurrency, rollback and "
           "ops pin contracts\n");
    fflush(stdout);
    return 0;
}
