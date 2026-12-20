/*
 * Task 3.1 stress fixture: callback registry/state lifecycle and
 * use-after-free/race probes (review findings LIF-02, DES-03).
 *
 * Combines:
 *   1. deterministic registry lifetime probes (foreach visitor triggers
 *      unregister+prune; find_by_name racing prune; find_by_name racing
 *      registry destroy) that poison reclaimed heap chunks so the stale
 *      pointer dereference is observable even without a sanitizer;
 *   2. a bounded concurrent registry storm (register/find/foreach/unregister/
 *      prune/destroy cycles);
 *   3. callback_api teardown probes with a complete strong mock engine:
 *      in-flight callback dispatch racing weft_callback_ctx_destroy, and
 *      captured resolver hook racing destroy (data race on callback state
 *      and freed registry entries).
 *
 * Contract exercised here (handoff to 3.3/3.4): raw entry pointers returned
 * by find_* / foreach snapshots remain valid until a safe point/epoch even if
 * unregister+prune or registry destroy races with the reader (3.3 must
 * implement deferred/epoch reclaim or an equivalent); the first hostfunc
 * registration installs resolver+dispatcher hooks; stale res_user/disp_user
 * calls fail safely after weft_callback_ctx_destroy; ctx_destroy is idempotent
 * and may block waiting for in-flight resolver/dispatch calls to drain (the
 * probes use a bounded wait plus an independent stop/destroy thread so a
 * blocking teardown cannot deadlock or false-timeout).
 *
 * Expected on the pre-3.3 implementation: FAIL/non-zero in plain, ASan+UBSan
 * (heap-use-after-free) and TSan (unsynchronized callback state / registry
 * lifetime race). Should pass once entry/state reference counting or epoch
 * deferred reclaim and safe teardown land in 3.3/3.4.
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "registry/weft_registry.h"
#include "runtime/weft_runtime.h"

static int g_failures;

#define FAIL(msg)                                                          \
    do {                                                                   \
        fprintf(stderr, "[FAIL] stress.callback.lifecycle: %s\n", msg);    \
        g_failures++;                                                      \
        return 1;                                                          \
    } while (0)

static long stress_iterations(long def)
{
    const char *env = getenv("WEFT_STRESS_ITERS");
    if (env != NULL && env[0] != '\0') {
        char *end = NULL;
        long v = strtol(env, &end, 10);
        if (end != NULL && *end == '\0' && v > 0)
            return v;
    }
    return def;
}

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
/* Heap grooming for deterministic stale-pointer detection                   */
/* ------------------------------------------------------------------------- */

#define GROOM_PER_ROUND 192
#define GROOM_ROUNDS 8
static void *g_groom[GROOM_PER_ROUND * GROOM_ROUNDS];
static size_t g_groom_n;
static size_t g_groom_round;

static void groom_heap(void)
{
    size_t sz;
    size_t base;
    size_t used = 0;
    size_t limit;

    if (g_groom_round >= GROOM_ROUNDS)
        return;
    base = g_groom_n;
    limit = base + GROOM_PER_ROUND;
    for (sz = 8; sz <= 1024 && g_groom_n < limit && used < 160; sz += 8) {
        void *p = malloc(sz);
        if (p != NULL) {
            memset(p, 0x41, sz);
            g_groom[g_groom_n++] = p;
            used++;
        }
    }
    for (; sz <= 4096 && g_groom_n < limit; sz *= 2) {
        void *p = malloc(sz);
        if (p != NULL) {
            memset(p, 0x41, sz);
            g_groom[g_groom_n++] = p;
        }
    }
    g_groom_round++;
}

static void maybe_groom_heap(void)
{
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&mu);
    groom_heap();
    pthread_mutex_unlock(&mu);
}

__attribute__((noinline)) static const char *entry_name_of(
    const weft_reg_entry *e)
{
    const char *name;
    memcpy(&name, (const void *)&e->name, sizeof(name));
    return name;
}

__attribute__((noinline)) static const char *entry_sig_of(
    const weft_reg_entry *e)
{
    const char *sig;
    memcpy(&sig, (const void *)&e->signature, sizeof(sig));
    return sig;
}

/* ------------------------------------------------------------------------- */
/* Registry probes                                                           */
/* ------------------------------------------------------------------------- */

static int r_host_a(int x) { return x + 1; }
static int r_host_b(int x) { return x + 2; }

typedef struct foreach_state {
    weft_registry *reg;
    const weft_reg_entry *keeper;
    const weft_reg_entry *victim;
    const char *keeper_name;
    const char *keeper_sig;
    const char *victim_name;
    const char *victim_sig;
    int pruned;
    int visits;
    int saw_keeper;
    int saw_victim;
    int ok;
} foreach_state;

static int foreach_visitor(const weft_reg_entry *entry, void *opaque)
{
    foreach_state *s = (foreach_state *)opaque;

    s->visits++;
    if (entry == s->keeper)
        s->saw_keeper = 1;
    else if (entry == s->victim)
        s->saw_victim = 1;
    if (!s->pruned) {
        size_t removed = 0;
        s->pruned = 1;
        /* Order-independent: free the known entry that is NOT the one being
         * visited now, so the remaining snapshot pointer must stay valid and
         * is checked when the snapshot reaches it. */
        if (entry == s->keeper) {
            if (weft_registry_unregister(s->reg, (const void *)&r_host_b,
                                         "victim") != WEFT_OK)
                s->ok = 0;
        } else if (entry == s->victim) {
            if (weft_registry_unregister(s->reg, (const void *)&r_host_a,
                                         "keeper") != WEFT_OK)
                s->ok = 0;
        } else {
            s->ok = 0;
        }
        if (weft_registry_prune(s->reg, &removed) != WEFT_OK ||
            removed == 0)
            s->ok = 0;
        maybe_groom_heap();
        return 0;
    }
    if (entry == s->keeper) {
        s->saw_keeper = 1;
        if (entry_name_of(entry) != s->keeper_name ||
            entry_sig_of(entry) != s->keeper_sig)
            s->ok = 0;
    } else if (entry == s->victim) {
        s->saw_victim = 1;
        if (entry_name_of(entry) != s->victim_name ||
            entry_sig_of(entry) != s->victim_sig)
            s->ok = 0;
    }
    return 0;
}

static int probe_foreach_prune(void)
{
    weft_registry *reg = NULL;
    weft_reg_entry *victim = NULL;
    weft_reg_entry *keeper = NULL;
    foreach_state s;

    if (weft_registry_create(&reg) != WEFT_OK || reg == NULL)
        FAIL("registry create");
    if (weft_registry_register_func(reg, (const void *)&r_host_b, "victim",
                                    "iFi", &victim) != WEFT_OK ||
        weft_registry_register_func(reg, (const void *)&r_host_a, "keeper",
                                    "iFi", &keeper) != WEFT_OK)
        FAIL("registry register");
    if (victim == NULL || keeper == NULL)
        FAIL("registry register returned NULL");

    memset(&s, 0, sizeof(s));
    s.reg = reg;
    s.keeper = keeper;
    s.victim = victim;
    s.keeper_name = keeper->name;
    s.keeper_sig = keeper->signature;
    s.victim_name = victim->name;
    s.victim_sig = victim->signature;
    s.ok = 1;
    {
        int rc = weft_registry_foreach(reg, 0, foreach_visitor, &s);
        int ok = s.ok && s.pruned && s.visits >= 2 && s.saw_keeper &&
                 s.saw_victim;
        weft_registry_destroy(reg);
        if (rc != WEFT_OK || !ok)
            FAIL("foreach snapshot entry invalidated by visitor prune");
    }
    return 0;
}

typedef struct find_probe {
    weft_registry *reg;
    const weft_reg_entry *entry;
    const char *name;
    pthread_barrier_t barrier;
    int mode; /* 0 = unregister+prune, 1 = destroy */
} find_probe;

static void *find_freer(void *opaque)
{
    find_probe *p = (find_probe *)opaque;

    pthread_barrier_wait(&p->barrier);
    if (p->mode == 0) {
        (void)weft_registry_unregister(p->reg, (const void *)&r_host_a,
                                       "target");
        (void)weft_registry_prune(p->reg, NULL);
    } else {
        weft_registry_destroy(p->reg);
    }
    maybe_groom_heap();
    pthread_barrier_wait(&p->barrier);
    return NULL;
}

static int probe_find_lifetime(int mode)
{
    weft_registry *reg = NULL;
    weft_reg_entry *out = NULL;
    const weft_reg_entry *found = NULL;
    find_probe p;
    pthread_t th;

    if (weft_registry_create(&reg) != WEFT_OK || reg == NULL)
        FAIL("registry create");
    if (weft_registry_register_func(reg, (const void *)&r_host_a, "target",
                                    "iFi", &out) != WEFT_OK ||
        out == NULL)
        FAIL("registry register");
    if (weft_registry_find_by_name(reg, "target", WEFT_REG_KIND_FUNC,
                                   &found) != WEFT_OK ||
        found == NULL)
        FAIL("registry find");

    memset(&p, 0, sizeof(p));
    p.reg = reg;
    p.entry = found;
    p.name = found->name;
    p.mode = mode;
    if (pthread_barrier_init(&p.barrier, NULL, 2) != 0)
        FAIL("barrier init");
    if (pthread_create(&th, NULL, find_freer, &p) != 0)
        FAIL("pthread_create");
    pthread_barrier_wait(&p.barrier);
    pthread_barrier_wait(&p.barrier);
    {
        int corrupted = entry_name_of(found) != p.name;
        weft_registry_entry_release(found);
        pthread_join(th, NULL);
        pthread_barrier_destroy(&p.barrier);
        if (mode == 0)
            weft_registry_destroy(reg);
        if (corrupted)
            FAIL("entry pointer obtained from find was freed by concurrent prune/destroy");
    }
    return 0;
}

typedef struct storm_ctx {
    weft_registry *reg;
    int id;
    long iters;
    atomic_int *visits;
    atomic_int *stop;
} storm_ctx;

static int storm_visitor(const weft_reg_entry *entry, void *opaque)
{
    atomic_int *visits = (atomic_int *)opaque;
    (void)weft_registry_entry_is_valid(entry);
    (void)entry_name_of(entry);
    atomic_fetch_add(visits, 1);
    return 0;
}

static void *storm_worker(void *opaque)
{
    storm_ctx *c = (storm_ctx *)opaque;
    char name[48];

    snprintf(name, sizeof(name), "storm_%d", c->id);
    for (long i = 0; i < c->iters; i++) {
        const char *sig = "iFi";
        weft_reg_entry *ent = NULL;
        const weft_reg_entry *q = NULL;
        /* Unique name per worker in the shared registry; unregister only our
         * own name and let the concurrent prune worker reclaim tombstones. */
        (void)weft_registry_register_func(c->reg, (const void *)&r_host_a,
                                          name, sig, &ent);
        (void)weft_registry_find_by_name(c->reg, name, WEFT_REG_KIND_FUNC, &q);
        if (q != NULL) {
            (void)weft_registry_entry_is_valid(q);
            (void)entry_name_of(q);
            weft_registry_entry_release(q);
        }
        (void)weft_registry_unregister(c->reg, (const void *)&r_host_a, name);
    }
    return NULL;
}

static void *storm_foreach_worker(void *opaque)
{
    storm_ctx *c = (storm_ctx *)opaque;

    for (long i = 0; i < c->iters &&
                     !atomic_load_explicit(c->stop, memory_order_acquire);
         i++) {
        (void)weft_registry_foreach(c->reg, 0, storm_visitor, c->visits);
    }
    return NULL;
}

static void *storm_prune_worker(void *opaque)
{
    storm_ctx *c = (storm_ctx *)opaque;

    for (long i = 0; i < c->iters &&
                     !atomic_load_explicit(c->stop, memory_order_acquire);
         i++) {
        (void)weft_registry_prune(c->reg, NULL);
    }
    return NULL;
}

static int probe_registry_storm(long iters)
{
    enum { N_DATA = 4, N_FOREACH = 2 };
    weft_registry *reg = NULL;
    storm_ctx ctx[N_DATA + N_FOREACH + 1];
    pthread_t th[N_DATA + N_FOREACH + 1];
    atomic_int visits;
    atomic_int stop;
    int total = N_DATA + N_FOREACH + 1;

    atomic_init(&visits, 0);
    atomic_init(&stop, 0);
    if (weft_registry_create(&reg) != WEFT_OK || reg == NULL)
        FAIL("storm registry create");
    for (int i = 0; i < total; i++) {
        ctx[i].reg = reg;
        ctx[i].id = i;
        ctx[i].iters = iters;
        ctx[i].visits = &visits;
        ctx[i].stop = &stop;
    }
    for (int i = 0; i < N_DATA; i++) {
        if (pthread_create(&th[i], NULL, storm_worker, &ctx[i]) != 0)
            FAIL("storm pthread_create");
    }
    for (int i = N_DATA; i < N_DATA + N_FOREACH; i++) {
        if (pthread_create(&th[i], NULL, storm_foreach_worker, &ctx[i]) != 0)
            FAIL("storm foreach pthread_create");
    }
    if (pthread_create(&th[N_DATA + N_FOREACH], NULL, storm_prune_worker,
                       &ctx[N_DATA + N_FOREACH]) != 0)
        FAIL("storm prune pthread_create");
    for (int i = 0; i < N_DATA; i++)
        pthread_join(th[i], NULL);
    atomic_store_explicit(&stop, 1, memory_order_release);
    for (int i = N_DATA; i < total; i++)
        pthread_join(th[i], NULL);
    weft_registry_destroy(reg);
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Mock engine + callback_api probes                                         */
/* ------------------------------------------------------------------------- */

static pthread_mutex_t g_eng_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_engine_token;
static int g_bridge_token;
static int g_sym_token;
static weft_engine_symbol_resolver_fn g_resolver_fn;
static void *g_resolver_user;
static weft_engine_callback_dispatch_fn g_dispatcher_fn;
static void *g_dispatcher_user;
static const void *g_last_host_entry;
static uint32_t g_last_token;

int weft_engine_init(const weft_engine_config *cfg, weft_engine **out)
{
    (void)cfg;
    if (out == NULL)
        return WEFT_ERR_INVALID;
    *out = (weft_engine *)(void *)&g_engine_token;
    return WEFT_OK;
}
void weft_engine_cleanup(weft_engine *e) { (void)e; }
void *weft_engine_dlopen(weft_engine *e, const char *p, int m)
{
    (void)e; (void)p; (void)m;
    return (void *)&g_sym_token;
}
void *weft_engine_dlsym(weft_engine *e, void *h, const char *n)
{
    (void)e; (void)h; (void)n;
    return (void *)&g_sym_token;
}
int weft_engine_dlclose(weft_engine *e, void *h) { (void)e; (void)h; return WEFT_OK; }
int weft_engine_dlinfo(weft_engine *e, void *h, int r, void *a)
{
    (void)e; (void)h; (void)r; (void)a;
    return WEFT_OK;
}
const char *weft_engine_dlerror(weft_engine *e) { (void)e; return "mock"; }
int weft_engine_call(weft_engine *e, void *entry, weft_guest_regs *regs)
{
    (void)e; (void)entry;
    if (regs) regs->rax = 0;
    return WEFT_OK;
}
void *weft_engine_make_callback_bridge(weft_engine *e, const void *host_entry,
                                       const char *sig, uint32_t token)
{
    (void)e; (void)sig;
    pthread_mutex_lock(&g_eng_mu);
    g_last_host_entry = host_entry;
    g_last_token = token;
    pthread_mutex_unlock(&g_eng_mu);
    return (void *)&g_bridge_token;
}
int weft_engine_set_symbol_resolver(weft_engine *e, void *fn, void *user)
{
    (void)e;
    pthread_mutex_lock(&g_eng_mu);
    g_resolver_fn = (weft_engine_symbol_resolver_fn)fn;
    g_resolver_user = fn ? user : NULL;
    pthread_mutex_unlock(&g_eng_mu);
    return WEFT_OK;
}
int weft_engine_set_callback_dispatcher(weft_engine *e,
                                        weft_engine_callback_dispatch_fn fn,
                                        void *user)
{
    (void)e;
    pthread_mutex_lock(&g_eng_mu);
    g_dispatcher_fn = fn;
    g_dispatcher_user = fn ? user : NULL;
    pthread_mutex_unlock(&g_eng_mu);
    return WEFT_OK;
}
int weft_engine_invalidate_callback_bridge(weft_engine *e,
                                           const void *h, const char *s)
{
    (void)e; (void)h; (void)s;
    return WEFT_OK;
}
int weft_engine_handle_signal(weft_engine *e, int s, siginfo_t *i,
                              ucontext_t *u)
{
    (void)e; (void)s; (void)i; (void)u;
    return WEFT_SIGNAL_UNHANDLED;
}

static int is_clean_lifecycle_error(const char *err)
{
    static const char *const needles[] = {
        "closing",     "tombstone",      "unregist",      "not registered",
        "destroyed",   "invalidat",      "not initialized", "busy",
        "unloaded",    "unknown token",  "not found",     "closed",
        "shutting",    "shutdown",       "unavailable",   "invalid argument",
        NULL
    };
    size_t i;

    if (err == NULL)
        return 0;
    if (strstr(err, "unknown type kind") != NULL ||
        strstr(err, "1094795585") != NULL)
        return 0;
    if (err[0] == '\0')
        return 0;
    for (i = 0; needles[i] != NULL; i++) {
        if (strstr(err, needles[i]) != NULL)
            return 1;
    }
    return 0;
}

static int clean_dispatch_failure(int rc, const char *err)
{
    if (rc == WEFT_OK)
        return 1;
    if (err != NULL && err[0] != '\0')
        return is_clean_lifecycle_error(err);
    return rc == WEFT_ERR_BUSY || rc == WEFT_ERR_NOT_FOUND ||
           rc == WEFT_ERR_NOT_INIT;
}

static int call_stale_dispatcher(weft_engine_callback_dispatch_fn fn,
                                 void *user, const void *host, uint32_t token)
{
    weft_guest_regs in, out;
    unsigned char x87[16];
    uint32_t flags = 0;
    char err[256];
    int rc;

    memset(&in, 0, sizeof(in));
    memset(&out, 0, sizeof(out));
    memset(x87, 0, sizeof(x87));
    err[0] = '\0';
    rc = fn(user, host, "iFi", token, &in, &out, x87, &flags, err,
            sizeof(err));
    return rc != WEFT_OK && clean_dispatch_failure(rc, err);
}

static int call_stale_resolver(weft_engine_symbol_resolver_fn fn, void *user,
                               const char *name)
{
    uintptr_t addr = 0;
    char err[128];
    int rc;

    err[0] = '\0';
    rc = fn(user, name, "stress", WEFT_SYMBOL_KIND_FUNC, &addr, NULL, NULL,
            err, sizeof(err));
    return rc != WEFT_OK && addr == 0;
}

static atomic_int g_entered;
static atomic_int g_release;
static atomic_int g_host_calls;

static int blocking_host(int x)
{
    uint64_t deadline;

    atomic_fetch_add(&g_host_calls, 1);
    atomic_store(&g_entered, 1);
    deadline = mono_ms() + 5000;
    while (!atomic_load(&g_release)) {
        if (mono_ms() >= deadline)
            return -1;
        sleep_ms(1);
    }
    return x + 1;
}

typedef struct dispatch_call {
    weft_engine_callback_dispatch_fn fn;
    void *user;
    const void *host;
    uint32_t token;
    int rc;
    char err[256];
} dispatch_call;

static void *dispatch_thread(void *opaque)
{
    dispatch_call *c = (dispatch_call *)opaque;
    weft_guest_regs in, out;
    unsigned char x87[16];
    uint32_t flags = 0;
    memset(&in, 0, sizeof(in));
    memset(&out, 0, sizeof(out));
    memset(x87, 0, sizeof(x87));
    c->err[0] = '\0';
    in.rdi = 11;
    c->rc = c->fn(c->user, c->host, "iFi", c->token, &in, &out, x87,
                  &flags, c->err, sizeof(c->err));
    return NULL;
}

typedef struct destroy_call {
    weft_ctx *w;
    atomic_int done;
} destroy_call;

static void *destroy_thread(void *opaque)
{
    destroy_call *d = (destroy_call *)opaque;
    weft_callback_ctx_destroy(d->w);
    maybe_groom_heap();
    atomic_store(&d->done, 1);
    return NULL;
}

static int probe_callback_inflight_destroy(void)
{
    weft_ctx *w;
    weft_engine_callback_dispatch_fn disp_fn = NULL;
    void *disp_user = NULL;
    weft_engine_symbol_resolver_fn res_fn = NULL;
    void *res_user = NULL;
    const void *host = NULL;
    uint32_t token = 0;
    dispatch_call dc;
    destroy_call xc;
    pthread_t td, tx;
    uint64_t deadline;

    atomic_store(&g_entered, 0);
    atomic_store(&g_release, 0);
    atomic_store(&g_host_calls, 0);
    w = weft_load(NULL);
    if (w == NULL)
        FAIL("weft_load failed");
    if (weft_register_hostfunc(w, (const void *)&blocking_host, "blocking",
                               "iFi") != WEFT_OK)
        FAIL("weft_register_hostfunc failed");
    pthread_mutex_lock(&g_eng_mu);
    disp_fn = g_dispatcher_fn;
    disp_user = g_dispatcher_user;
    res_fn = g_resolver_fn;
    res_user = g_resolver_user;
    host = g_last_host_entry;
    token = g_last_token;
    pthread_mutex_unlock(&g_eng_mu);
    if (disp_fn == NULL || disp_user == NULL || res_fn == NULL ||
        res_user == NULL || host == NULL || token == 0)
        FAIL("engine callback hooks not installed on first registration");

    memset(&dc, 0, sizeof(dc));
    dc.fn = disp_fn;
    dc.user = disp_user;
    dc.host = host;
    dc.token = token;
    if (pthread_create(&td, NULL, dispatch_thread, &dc) != 0)
        FAIL("dispatch pthread_create");
    deadline = mono_ms() + 3000;
    while (!atomic_load(&g_entered)) {
        if (mono_ms() >= deadline) {
            atomic_store(&g_release, 1);
            pthread_join(td, NULL);
            FAIL("dispatch host call did not start");
        }
        sleep_ms(1);
    }

    memset(&xc, 0, sizeof(xc));
    xc.w = w;
    atomic_store(&xc.done, 0);
    if (pthread_create(&tx, NULL, destroy_thread, &xc) != 0) {
        atomic_store(&g_release, 1);
        pthread_join(td, NULL);
        FAIL("destroy pthread_create");
    }
    deadline = mono_ms() + 200;
    while (!atomic_load(&xc.done) && mono_ms() < deadline)
        sleep_ms(1);
    /* Release the in-flight dispatch even if destroy is a blocking teardown
     * waiting for it; then both joins guarantee destroy has completed. */
    atomic_store(&g_release, 1);
    pthread_join(td, NULL);
    pthread_join(tx, NULL);
    if (atomic_load(&g_host_calls) != 1)
        FAIL("host callback count mismatch");
    if (dc.rc != WEFT_OK && !clean_dispatch_failure(dc.rc, dc.err))
        FAIL("in-flight dispatch did not fail with a clean lifecycle error");
    if (!call_stale_dispatcher(disp_fn, disp_user, host, token))
        FAIL("stale dispatcher succeeded after callback ctx destroy");
    if (!call_stale_resolver(res_fn, res_user, "blocking"))
        FAIL("stale resolver succeeded after callback ctx destroy");
    weft_callback_ctx_destroy(w);
    weft_unload(w);
    return 0;
}

static atomic_int g_res_stop;
static atomic_int g_res_ready;
static atomic_int g_res_calls;

typedef struct res_worker {
    weft_engine_symbol_resolver_fn fn;
    void *user;
} res_worker;

static void *resolver_thread(void *opaque)
{
    res_worker *r = (res_worker *)opaque;
    atomic_fetch_add(&g_res_ready, 1);
    for (;;) {
        uintptr_t addr = 0;
        char err[128];
        err[0] = '\0';
        (void)r->fn(r->user, "resolve_me", "stress", WEFT_SYMBOL_KIND_FUNC,
                    &addr, NULL, NULL, err, sizeof(err));
        atomic_fetch_add(&g_res_calls, 1);
        if (atomic_load_explicit(&g_res_stop, memory_order_acquire))
            break;
    }
    return NULL;
}

typedef struct res_destroy_call {
    weft_ctx *w;
    atomic_int done;
} res_destroy_call;

static void *res_destroy_thread(void *opaque)
{
    res_destroy_call *d = (res_destroy_call *)opaque;

    weft_callback_ctx_destroy(d->w);
    atomic_store_explicit(&d->done, 1, memory_order_release);
    return NULL;
}

static int probe_callback_resolver_destroy(void)
{
    weft_ctx *w;
    weft_engine_symbol_resolver_fn res_fn = NULL;
    void *res_user = NULL;
    weft_engine_callback_dispatch_fn disp_fn = NULL;
    void *disp_user = NULL;
    const void *host = NULL;
    uint32_t token = 0;
    res_worker rw;
    res_destroy_call xd;
    pthread_t th[4];
    pthread_t destroy_th;
    uint64_t deadline;
    uintptr_t addr = 0;
    char err[128];

    atomic_store(&g_res_stop, 0);
    atomic_store(&g_res_ready, 0);
    atomic_store(&g_res_calls, 0);
    w = weft_load(NULL);
    if (w == NULL)
        FAIL("weft_load failed");
    if (weft_register_hostfunc(w, (const void *)&blocking_host, "resolve_me",
                               "iFi") != WEFT_OK)
        FAIL("weft_register_hostfunc failed");
    pthread_mutex_lock(&g_eng_mu);
    res_fn = g_resolver_fn;
    res_user = g_resolver_user;
    disp_fn = g_dispatcher_fn;
    disp_user = g_dispatcher_user;
    host = g_last_host_entry;
    token = g_last_token;
    pthread_mutex_unlock(&g_eng_mu);
    if (res_fn == NULL || res_user == NULL || disp_fn == NULL ||
        disp_user == NULL)
        FAIL("engine callback hooks not installed on first registration");
    err[0] = '\0';
    if (res_fn(res_user, "resolve_me", "stress", WEFT_SYMBOL_KIND_FUNC,
               &addr, NULL, NULL, err, sizeof(err)) != WEFT_OK ||
        addr == 0)
        FAIL("initial resolver lookup failed");

    rw.fn = res_fn;
    rw.user = res_user;
    for (int i = 0; i < 4; i++) {
        if (pthread_create(&th[i], NULL, resolver_thread, &rw) != 0)
            FAIL("resolver pthread_create");
    }
    deadline = mono_ms() + 3000;
    while (atomic_load(&g_res_ready) < 4 && mono_ms() < deadline)
        sleep_ms(1);
    while (atomic_load(&g_res_calls) < 50 && mono_ms() < deadline)
        sleep_ms(1);

    /* Run destroy on its own thread and stop the resolver loop after a
     * bounded wait, so a blocking teardown waiting for in-flight calls cannot
     * deadlock against the workers. */
    xd.w = w;
    atomic_store(&xd.done, 0);
    if (pthread_create(&destroy_th, NULL, res_destroy_thread, &xd) != 0) {
        atomic_store(&g_res_stop, 1);
        for (int i = 0; i < 4; i++)
            pthread_join(th[i], NULL);
        FAIL("resolver destroy pthread_create");
    }
    deadline = mono_ms() + 250;
    while (!atomic_load(&xd.done) && mono_ms() < deadline)
        sleep_ms(1);
    atomic_store_explicit(&g_res_stop, 1, memory_order_release);
    for (int i = 0; i < 4; i++)
        pthread_join(th[i], NULL);
    pthread_join(destroy_th, NULL);

    if (!call_stale_resolver(res_fn, res_user, "resolve_me"))
        FAIL("stale resolver succeeded after callback ctx destroy");
    if (!call_stale_dispatcher(disp_fn, disp_user, host, token))
        FAIL("stale dispatcher succeeded after callback ctx destroy");
    weft_callback_ctx_destroy(w);
    weft_unload(w);
    return 0;
}

int main(void)
{
    long iters = stress_iterations(150);
    int failed = 0;

    alarm(60);
    /* Run every probe even after an earlier contract failure so TSan can
     * still report the callback state/registry data race and provide full
     * red evidence in one invocation. ASan aborts on the first UAF anyway. */
    failed += probe_foreach_prune();
    failed += probe_find_lifetime(0);
    failed += probe_find_lifetime(1);
    failed += probe_registry_storm(iters);
    failed += probe_callback_inflight_destroy();
    failed += probe_callback_resolver_destroy();

    if (failed != 0 || g_failures != 0) {
        fprintf(stderr, "[FAIL] stress.callback.lifecycle: %d probe(s) failed\n",
                failed + g_failures);
        return 1;
    }
    printf("[PASS] stress.callback.lifecycle: registry and callback state "
           "lifetime probes\n");
    fflush(stdout);
    return 0;
}
