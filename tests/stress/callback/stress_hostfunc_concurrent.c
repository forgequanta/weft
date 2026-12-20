/*
 * Task 7.2 stress fixture: concurrent hostfunc register/unregister/dispatch.
 *
 * Links the sanitized Weft core and a strong mock engine. The mock captures
 * the production callback_api resolver/dispatcher hooks; toggler threads
 * repeatedly register/unregister distinct hostfunc names while dispatcher
 * threads concurrently invoke the captured dispatcher with snapshots of the
 * published tokens and resolve names through the captured resolver. Stale
 * tombstones must fail cleanly; live entries must return the host result.
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "weft.h"
#include "hostfunc_mock_engine.h"

#define NHOST 4
#define NDISPATCH 4

static int g_failures;

static int hf0(int x) { return x + 11; }
static int hf1(int x) { return x + 22; }
static int hf2(int x) { return x + 33; }
static int hf3(int x) { return x + 44; }
static int hf_offset(int i)
{
    switch (i) {
    case 0: return 11;
    case 1: return 22;
    case 2: return 33;
    default: return 44;
    }
}
static const void *g_hosts[NHOST];
static const char *g_names[NHOST] = {
    "stress_hf_0", "stress_hf_1", "stress_hf_2", "stress_hf_3"
};

static long stress_iterations(void)
{
    const char *env = getenv("WEFT_STRESS_ITERS");
    if (env != NULL && env[0] != '\0') {
        char *end = NULL;
        long v = strtol(env, &end, 10);
        if (end != NULL && *end == '\0' && v > 0)
            return v;
    }
    return 150;
}

struct toggle_arg {
    weft_ctx *w;
    int index;
    long iterations;
    atomic_int *stop;
    atomic_llong *registers;
    atomic_llong *unregisters;
    atomic_int *errors;
};

static void *toggle_thread(void *opaque)
{
    struct toggle_arg *a = (struct toggle_arg *)opaque;
    for (long i = 0; i < a->iterations; i++) {
        int rc = weft_register_hostfunc(a->w, g_hosts[a->index],
                                        g_names[a->index], "iFi");
        if (rc != WEFT_OK) {
            if (atomic_fetch_add_explicit(a->errors, 1,
                                          memory_order_relaxed) < 8)
                fprintf(stderr,
                        "stress.hostfunc_concurrent: register %s failed rc=%d "
                        "err=%s\n",
                        g_names[a->index], rc,
                        weft_dlerror(a->w) ? weft_dlerror(a->w) : "(null)");
            continue;
        }
        atomic_fetch_add_explicit(a->registers, 1, memory_order_relaxed);
        rc = weft_unregister_hostfunc(a->w, g_hosts[a->index],
                                      g_names[a->index]);
        if (rc != WEFT_OK) {
            if (atomic_fetch_add_explicit(a->errors, 1,
                                          memory_order_relaxed) < 8)
                fprintf(stderr,
                        "stress.hostfunc_concurrent: unregister %s failed "
                        "rc=%d err=%s\n",
                        g_names[a->index], rc,
                        weft_dlerror(a->w) ? weft_dlerror(a->w) : "(null)");
        } else {
            atomic_fetch_add_explicit(a->unregisters, 1,
                                      memory_order_relaxed);
        }
        if ((i & 7) == 0)
            sched_yield();
    }
    return NULL;
}

struct dispatch_arg {
    weft_ctx *w;
    int index;
    atomic_int *stop;
    atomic_int *errors;
    atomic_llong *ok;
    atomic_llong *clean_fail;
    atomic_llong *resolver_ok;
    atomic_llong *resolver_fail;
};

static int clean_dispatch_failure(int rc)
{
    return rc == WEFT_ERR_NOT_FOUND || rc == WEFT_ERR_CONFLICT ||
           rc == WEFT_ERR_BUSY || rc == WEFT_ERR_INVALID ||
           rc == WEFT_ERR_NOT_INIT;
}

static void *dispatch_thread(void *opaque)
{
    struct dispatch_arg *a = (struct dispatch_arg *)opaque;
    int turn = a->index;
    while (!atomic_load_explicit(a->stop, memory_order_acquire)) {
        weft_engine_symbol_resolver_fn resolver = NULL;
        weft_engine_callback_dispatch_fn dispatcher = NULL;
        void *resolver_user = NULL;
        void *dispatcher_user = NULL;
        int idx = turn++ % NHOST;

        stress_mock_get_hooks(&resolver, &resolver_user, &dispatcher,
                              &dispatcher_user);
        if (resolver != NULL && resolver_user != NULL) {
            uintptr_t addr = 0;
            char err[160];
            err[0] = '\0';
            int rrc = resolver(resolver_user, g_names[idx], "stress",
                               WEFT_SYMBOL_KIND_FUNC, &addr, NULL, NULL, err,
                               sizeof(err));
            if (rrc == WEFT_OK && addr != 0) {
                atomic_fetch_add_explicit(a->resolver_ok, 1,
                                          memory_order_relaxed);
            } else if (rrc == WEFT_ERR_NOT_FOUND || rrc == WEFT_ERR_BUSY ||
                       rrc == WEFT_ERR_INVALID || rrc == WEFT_ERR_NOT_INIT) {
                atomic_fetch_add_explicit(a->resolver_fail, 1,
                                          memory_order_relaxed);
            } else {
                if (atomic_fetch_add_explicit(a->errors, 1,
                                              memory_order_relaxed) < 8)
                    fprintf(stderr,
                            "stress.hostfunc_concurrent: resolver unexpected "
                            "rc=%d err=%s\n",
                            rrc, err[0] ? err : "(none)");
            }
        }
        uint32_t token = stress_mock_host_token(idx);
        if (dispatcher != NULL && token != 0) {
            weft_guest_regs in, out;
            unsigned char x87[16];
            uint32_t flags = 0;
            char err[160];
            int value = (int)(token % 23u) + 5;
            memset(&in, 0, sizeof(in));
            memset(&out, 0, sizeof(out));
            memset(x87, 0, sizeof(x87));
            err[0] = '\0';
            in.rdi = (uint64_t)(int64_t)value;
            int drc = dispatcher(
                dispatcher_user, g_hosts[idx], "iFi", token, &in, &out, x87,
                &flags, err, sizeof(err));
            if (drc == WEFT_OK) {
                int expected = value + hf_offset(idx);
                if ((int)out.rax != expected) {
                    if (atomic_fetch_add_explicit(a->errors, 1,
                                                  memory_order_relaxed) < 8)
                        fprintf(stderr,
                                "stress.hostfunc_concurrent: dispatch %s "
                                "value=%d rax=%d expected=%d\n",
                                g_names[idx], value, (int)out.rax, expected);
                } else {
                    atomic_fetch_add_explicit(a->ok, 1,
                                              memory_order_relaxed);
                }
            } else if (clean_dispatch_failure(drc)) {
                atomic_fetch_add_explicit(a->clean_fail, 1,
                                          memory_order_relaxed);
            } else {
                if (atomic_fetch_add_explicit(a->errors, 1,
                                              memory_order_relaxed) < 8)
                    fprintf(stderr,
                            "stress.hostfunc_concurrent: dispatch unexpected "
                            "rc=%d err=%s\n",
                            drc, err[0] ? err : "(none)");
            }
        }
    }
    return NULL;
}

int main(void)
{
    weft_ctx *w;
    pthread_t togglers[NHOST];
    pthread_t dispatchers[NDISPATCH];
    struct toggle_arg targs[NHOST];
    struct dispatch_arg dargs[NDISPATCH];
    atomic_int stop = 0;
    atomic_int errors = 0;
    atomic_llong registers = 0;
    atomic_llong unregisters = 0;
    atomic_llong ok = 0;
    atomic_llong clean_fail = 0;
    atomic_llong resolver_ok = 0;
    atomic_llong resolver_fail = 0;
    long iterations = stress_iterations();

    alarm(60);
    g_hosts[0] = (const void *)&hf0;
    g_hosts[1] = (const void *)&hf1;
    g_hosts[2] = (const void *)&hf2;
    g_hosts[3] = (const void *)&hf3;
    stress_mock_set_hosts(g_hosts, NHOST);

    w = weft_load(NULL);
    if (w == NULL) {
        fprintf(stderr, "[FAIL] stress.hostfunc_concurrent: weft_load: %s\n",
                weft_dlerror(NULL) ? weft_dlerror(NULL) : "(null)");
        return 1;
    }
    for (int i = 0; i < NHOST; i++) {
        memset(&targs[i], 0, sizeof(targs[i]));
        targs[i].w = w;
        targs[i].index = i;
        targs[i].iterations = iterations;
        targs[i].stop = &stop;
        targs[i].registers = &registers;
        targs[i].unregisters = &unregisters;
        targs[i].errors = &errors;
        if (pthread_create(&togglers[i], NULL, toggle_thread, &targs[i]) != 0) {
            fprintf(stderr, "[FAIL] stress.hostfunc_concurrent: toggle "
                            "pthread_create %d\n", i);
            return 1;
        }
    }
    for (int i = 0; i < NDISPATCH; i++) {
        memset(&dargs[i], 0, sizeof(dargs[i]));
        dargs[i].w = w;
        dargs[i].index = i;
        dargs[i].stop = &stop;
        dargs[i].errors = &errors;
        dargs[i].ok = &ok;
        dargs[i].clean_fail = &clean_fail;
        dargs[i].resolver_ok = &resolver_ok;
        dargs[i].resolver_fail = &resolver_fail;
        if (pthread_create(&dispatchers[i], NULL, dispatch_thread,
                           &dargs[i]) != 0) {
            fprintf(stderr, "[FAIL] stress.hostfunc_concurrent: dispatch "
                            "pthread_create %d\n", i);
            return 1;
        }
    }
    for (int i = 0; i < NHOST; i++)
        pthread_join(togglers[i], NULL);
    atomic_store_explicit(&stop, 1, memory_order_release);
    for (int i = 0; i < NDISPATCH; i++)
        pthread_join(dispatchers[i], NULL);

    int unload_rc = weft_unload(w);
    if (unload_rc != WEFT_OK) {
        fprintf(stderr, "[FAIL] stress.hostfunc_concurrent: unload rc=%d\n",
                unload_rc);
        g_failures++;
    }
    if (atomic_load(&errors) != 0 || atomic_load(&registers) == 0 ||
        atomic_load(&unregisters) == 0 || atomic_load(&ok) == 0) {
        fprintf(stderr,
                "[FAIL] stress.hostfunc_concurrent: errors=%d registers=%lld "
                "unregisters=%lld ok=%lld clean_fail=%lld resolver_ok=%lld "
                "resolver_fail=%lld\n",
                atomic_load(&errors), (long long)atomic_load(&registers),
                (long long)atomic_load(&unregisters),
                (long long)atomic_load(&ok),
                (long long)atomic_load(&clean_fail),
                (long long)atomic_load(&resolver_ok),
                (long long)atomic_load(&resolver_fail));
        g_failures++;
    }
    if (g_failures != 0)
        return 1;
    printf("[PASS] stress.callback.hostfunc_concurrent: iterations=%ld "
           "registers=%lld unregisters=%lld dispatches_ok=%lld clean_fail=%lld "
           "resolver_ok=%lld resolver_fail=%lld\n",
           iterations, (long long)atomic_load(&registers),
           (long long)atomic_load(&unregisters),
           (long long)atomic_load(&ok),
           (long long)atomic_load(&clean_fail),
           (long long)atomic_load(&resolver_ok),
           (long long)atomic_load(&resolver_fail));
    fflush(stdout);
    return 0;
}
