#define _GNU_SOURCE
#include <dlfcn.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "weft_engine.h"

static int failures = 0;

#define CHECK(cond, msg)                                                      \
    do {                                                                      \
        if (cond)                                                             \
            printf("[PASS] %s\n", (msg));                                     \
        else {                                                                \
            printf("[FAIL] %s\n", (msg));                                     \
            ++failures;                                                       \
        }                                                                     \
    } while (0)

static weft_engine *g_engine = NULL;
static void *g_guest_add = NULL;
static atomic_int g_host_scale_calls = 0;

/* Host functions called by x86_64 guest through raw host pointers. */
static int host_scale(int x)
{
    atomic_fetch_add(&g_host_scale_calls, 1);
    return x * 10 + 7;
}

static int host_combine(int a, int b)
{
    return a * 100 + b;
}

static double host_dscale(double x)
{
    return x * 2.5 + 1.0;
}

static double host_dcombine(double a, double b)
{
    return a * 3.0 - b * 0.5;
}

static int host_reenter(int a, int b)
{
    if (!g_engine || !g_guest_add)
        return -1;
    weft_guest_regs regs;
    memset(&regs, 0, sizeof(regs));
    regs.rdi = (uint64_t)(int64_t)a;
    regs.rsi = (uint64_t)(int64_t)b;
    regs.rflags = 0x202;
    int rc = weft_engine_call(g_engine, g_guest_add, &regs);
    if (rc != WEFT_OK)
        return -2;
    return (int)regs.rax * 2;
}

static uint64_t dbl_to_u64(double d)
{
    uint64_t u;
    memcpy(&u, &d, sizeof(u));
    return u;
}

static double u64_to_dbl(uint64_t u)
{
    double d;
    memcpy(&d, &u, sizeof(d));
    return d;
}

static int call_guest_i_pi(weft_engine *e, void *fn, void *host_fn, int x,
                           int *out)
{
    weft_guest_regs regs;
    memset(&regs, 0, sizeof(regs));
    regs.rdi = (uint64_t)(uintptr_t)host_fn;
    regs.rsi = (uint64_t)(int64_t)x;
    regs.rflags = 0x202;
    int rc = weft_engine_call(e, fn, &regs);
    if (rc != WEFT_OK)
        return rc;
    *out = (int)regs.rax;
    return WEFT_OK;
}

static int call_guest_i_pii(weft_engine *e, void *fn, void *host_fn, int a,
                            int b, int *out)
{
    weft_guest_regs regs;
    memset(&regs, 0, sizeof(regs));
    regs.rdi = (uint64_t)(uintptr_t)host_fn;
    regs.rsi = (uint64_t)(int64_t)a;
    regs.rdx = (uint64_t)(int64_t)b;
    regs.rflags = 0x202;
    int rc = weft_engine_call(e, fn, &regs);
    if (rc != WEFT_OK)
        return rc;
    *out = (int)regs.rax;
    return WEFT_OK;
}

static int call_guest_d_pd(weft_engine *e, void *fn, void *host_fn, double x,
                           double *out)
{
    weft_guest_regs regs;
    memset(&regs, 0, sizeof(regs));
    regs.rdi = (uint64_t)(uintptr_t)host_fn;
    regs.xmm[0][0] = dbl_to_u64(x);
    regs.rflags = 0x202;
    int rc = weft_engine_call(e, fn, &regs);
    if (rc != WEFT_OK)
        return rc;
    *out = u64_to_dbl(regs.xmm[0][0]);
    return WEFT_OK;
}

static int call_guest_d_pdd(weft_engine *e, void *fn, void *host_fn, double a,
                            double b, double *out)
{
    weft_guest_regs regs;
    memset(&regs, 0, sizeof(regs));
    regs.rdi = (uint64_t)(uintptr_t)host_fn;
    regs.xmm[0][0] = dbl_to_u64(a);
    regs.xmm[1][0] = dbl_to_u64(b);
    regs.rflags = 0x202;
    int rc = weft_engine_call(e, fn, &regs);
    if (rc != WEFT_OK)
        return rc;
    *out = u64_to_dbl(regs.xmm[0][0]);
    return WEFT_OK;
}

typedef struct {
    weft_engine *e;
    void *guest_call_scale;
    int tid;
    int iterations;
    int failures;
} thread_arg_t;

static void *scale_thread(void *p)
{
    thread_arg_t *a = (thread_arg_t *)p;
    for (int i = 0; i < a->iterations; ++i) {
        int x = a->tid * 10000 + i;
        int ret = 0;
        if (call_guest_i_pi(a->e, a->guest_call_scale, (void *)&host_scale, x,
                            &ret) != WEFT_OK ||
            ret != x * 10 + 7) {
            a->failures++;
            break;
        }
    }
    return NULL;
}

static int run_mode(const char *guest_path, int dynarec)
{
    weft_engine_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.struct_size = sizeof(cfg);
    cfg.abi_version = WEFT_ABI_VERSION;
    cfg.dynarec = dynarec;
    cfg.exit_policy = WEFT_EXIT_LINUX;

    weft_engine *e = NULL;
    int rc = weft_engine_init(&cfg, &e);
    CHECK(rc == WEFT_OK && e != NULL, "engine init succeeded");
    if (rc != WEFT_OK || !e)
        return failures;

    void *h = weft_engine_dlopen(e, guest_path, RTLD_NOW | RTLD_GLOBAL);
    CHECK(h != NULL, "dlopen guest succeeded");
    if (!h) {
        printf("  dlerror: %s\n", weft_engine_dlerror(e));
        weft_engine_cleanup(e);
        return failures;
    }

    void *call_scale = weft_engine_dlsym(e, h, "call_host_scale");
    void *call_combine = weft_engine_dlsym(e, h, "call_host_combine");
    void *call_scale_d = weft_engine_dlsym(e, h, "call_host_scale_d");
    void *call_combine_d = weft_engine_dlsym(e, h, "call_host_combine_d");
    void *guest_add = weft_engine_dlsym(e, h, "add");
    CHECK(call_scale && call_combine && call_scale_d && call_combine_d &&
              guest_add,
          "guest callback harness functions resolved");
    if (!call_scale || !call_combine || !call_scale_d || !call_combine_d ||
        !guest_add) {
        weft_engine_dlclose(e, h);
        weft_engine_cleanup(e);
        return failures;
    }

    /* Unsupported/signature conflict error paths. */
    void *bad_sig = weft_engine_make_callback_bridge(
        e, (const void *)&host_scale, "iFH{ii}", 999);
    CHECK(bad_sig == NULL && weft_engine_dlerror(e)[0] != '\0',
          "unsupported signature rejected with readable error");

    void *br_scale = weft_engine_make_callback_bridge(
        e, (const void *)&host_scale, "iFi", 101);
    CHECK(br_scale != NULL && br_scale != (void *)&host_scale,
          "make_callback_bridge(host_scale, iFi) created x86 bridge");
    void *br_scale2 = weft_engine_make_callback_bridge(
        e, (const void *)&host_scale, "iFi", 101);
    CHECK(br_scale2 == br_scale,
          "repeat make_callback_bridge(host_scale, iFi) reuses same bridge");
    void *br_conflict = weft_engine_make_callback_bridge(
        e, (const void *)&host_scale, "iFii", 102);
    CHECK(br_conflict == NULL && weft_engine_dlerror(e)[0] != '\0',
          "same host pointer different signature rejected as conflict");

    void *br_combine = weft_engine_make_callback_bridge(
        e, (const void *)&host_combine, "iFii", 102);
    CHECK(br_combine != NULL, "make_callback_bridge(host_combine, iFii)");
    void *br_dscale = weft_engine_make_callback_bridge(
        e, (const void *)&host_dscale, "dFd", 103);
    CHECK(br_dscale != NULL, "make_callback_bridge(host_dscale, dFd)");
    void *br_dcombine = weft_engine_make_callback_bridge(
        e, (const void *)&host_dcombine, "dFdd", 104);
    CHECK(br_dcombine != NULL, "make_callback_bridge(host_dcombine, dFdd)");
    void *br_reenter = weft_engine_make_callback_bridge(
        e, (const void *)&host_reenter, "iFii", 105);
    CHECK(br_reenter != NULL, "make_callback_bridge(host_reenter, iFii)");

    /* Call through guest using the raw host pointer (LA64 function address). */
    int ival = 0;
    rc = call_guest_i_pi(e, call_scale, (void *)&host_scale, 5, &ival);
    CHECK(rc == WEFT_OK && ival == 57,
          "guest raw host pointer call_scale(5) == 57");
    rc = call_guest_i_pii(e, call_combine, (void *)&host_combine, 3, 4, &ival);
    CHECK(rc == WEFT_OK && ival == 304,
          "guest raw host pointer combine(3,4) == 304");
    double dval = 0.0;
    rc = call_guest_d_pd(e, call_scale_d, (void *)&host_dscale, 2.0, &dval);
    CHECK(rc == WEFT_OK && dval == 6.0,
          "guest raw host pointer dscale(2.0) == 6.0");
    rc = call_guest_d_pdd(e, call_combine_d, (void *)&host_dcombine, 4.0, 3.0,
                          &dval);
    CHECK(rc == WEFT_OK && dval == 10.5,
          "guest raw host pointer dcombine(4,3) == 10.5");

    /* Reentrant: host callback calls back into guest add(a,b). */
    g_engine = e;
    g_guest_add = guest_add;
    rc = call_guest_i_pii(e, call_combine, (void *)&host_reenter, 3, 4, &ival);
    CHECK(rc == WEFT_OK && ival == 14,
          "host callback re-enters guest add(3,4) -> host_reenter == 14");

    /* Concurrent host threads calling the same guest callback harness. */
    enum { NTHREADS = 4, ITERS = 50 };
    atomic_store(&g_host_scale_calls, 0);
    pthread_t tids[NTHREADS];
    thread_arg_t args[NTHREADS];
    for (int i = 0; i < NTHREADS; ++i) {
        memset(&args[i], 0, sizeof(args[i]));
        args[i].e = e;
        args[i].guest_call_scale = call_scale;
        args[i].tid = i + 1;
        args[i].iterations = ITERS;
        pthread_create(&tids[i], NULL, scale_thread, &args[i]);
    }
    int tls_fail = 0;
    for (int i = 0; i < NTHREADS; ++i) {
        pthread_join(tids[i], NULL);
        tls_fail += args[i].failures;
    }
    CHECK(tls_fail == 0 &&
              atomic_load(&g_host_scale_calls) == NTHREADS * ITERS,
          "4 host threads x 50 calls through same bridge all correct");

    /* Still works after concurrent use, and repeat lookup idempotent. */
    void *br_scale3 = weft_engine_make_callback_bridge(
        e, (const void *)&host_scale, "iFi", 101);
    CHECK(br_scale3 == br_scale, "bridge cache stable after threaded calls");

    g_engine = NULL;
    g_guest_add = NULL;
    rc = weft_engine_dlclose(e, h);
    CHECK(rc == WEFT_OK, "dlclose guest succeeded");
    weft_engine_cleanup(e);
    return failures;
}

/* Raw pointer without bridge must not succeed in a fresh process. */
static int raw_mode(const char *guest_path, int dynarec)
{
    pid_t pid = fork();
    if (pid < 0) {
        printf("[FAIL] fork for raw-pointer check failed\n");
        return 1;
    }
    if (pid == 0) {
        alarm(5);
        weft_engine_config cfg;
        memset(&cfg, 0, sizeof(cfg));
        cfg.struct_size = sizeof(cfg);
        cfg.abi_version = WEFT_ABI_VERSION;
        cfg.dynarec = dynarec;
        weft_engine *e = NULL;
        if (weft_engine_init(&cfg, &e) != WEFT_OK)
            _exit(100);
        void *h = weft_engine_dlopen(e, guest_path, RTLD_NOW | RTLD_GLOBAL);
        if (!h)
            _exit(101);
        void *call_scale = weft_engine_dlsym(e, h, "call_host_scale");
        if (!call_scale)
            _exit(102);
        int ret = 0;
        int rc = call_guest_i_pi(e, call_scale, (void *)&host_scale, 5, &ret);
        if (rc == WEFT_OK && ret == 57) {
            printf("raw pointer unexpectedly returned 57\n");
            _exit(0);
        }
        _exit(3);
    }
    int status = 0;
    int reaped = 0;
    for (int i = 0; i < 60; ++i) {
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid) {
            reaped = 1;
            break;
        }
        if (r < 0)
            break;
        usleep(100000);
    }
    if (!reaped) {
        kill(pid, SIGKILL);
        waitpid(pid, &status, 0);
        printf("[PASS] raw host pointer without bridge fails (timeout in child)\n");
        return 0;
    }
    if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
        printf("[FAIL] raw host pointer without bridge unexpectedly succeeded\n");
        return 1;
    }
    if (WIFSIGNALED(status)) {
        printf("[PASS] raw host pointer without bridge fails (child signal %d)\n",
               WTERMSIG(status));
        return 0;
    }
    printf("[PASS] raw host pointer without bridge fails (child exit %d)\n",
           WEXITSTATUS(status));
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 4) {
        fprintf(stderr,
                "usage: %s <run|raw> <guest.so> <dynarec: 0|1>\n",
                argv[0]);
        return 2;
    }
    int dynarec = atoi(argv[3]);
    if (strcmp(argv[1], "run") == 0) {
        printf("callback_bridge: mode=run dynarec=%d\n", dynarec);
        run_mode(argv[2], dynarec);
    } else if (strcmp(argv[1], "raw") == 0) {
        printf("callback_bridge: mode=raw dynarec=%d\n", dynarec);
        failures += raw_mode(argv[2], dynarec);
    } else {
        fprintf(stderr, "unknown mode\n");
        return 2;
    }
    printf("callback_bridge: %s (%d failure(s))\n",
           failures ? "FAIL" : "ALL PASS", failures);
    return failures ? 1 : 0;
}
