/*
 * Callback/registry lifecycle stress fixture (simplified contract).
 *
 * Verifies legal concurrent registry use with locks/acquired references:
 *   - foreach snapshot entries stay valid while a visitor unregisters another
 *     entry (immediate unlink/reclaim; prune is a no-op);
 *   - a reference acquired from find survives concurrent unregister or
 *     registry destroy until released;
 *   - concurrent workers register/find/foreach/unregister distinct names
 *     without UAF or data races.
 *
 * Unregistering the same entry concurrently with dispatch/read of that entry
 * is caller UB under the simplified contract and is not exercised here.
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
    int modified;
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
    if (!s->modified) {
        size_t removed = 99;
        s->modified = 1;
        /* Snapshot pins every entry, so unregistering the other entry and
         * reclaiming it from the registry list must not invalidate the
         * remaining snapshot entry. */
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
            removed != 0)
            s->ok = 0;
        return 0;
    }
    if (entry == s->keeper) {
        s->saw_keeper = 1;
        if (strcmp(entry->name, s->keeper_name) != 0 ||
            strcmp(entry->signature, s->keeper_sig) != 0)
            s->ok = 0;
        if (weft_registry_entry_is_valid(entry) != 0)
            s->ok = 0;
    } else if (entry == s->victim) {
        s->saw_victim = 1;
        if (strcmp(entry->name, s->victim_name) != 0 ||
            strcmp(entry->signature, s->victim_sig) != 0)
            s->ok = 0;
        if (weft_registry_entry_is_valid(entry) != 0)
            s->ok = 0;
    }
    return 0;
}

static int probe_foreach_unregister(void)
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
        int ok = s.ok && s.modified && s.visits >= 2 && s.saw_keeper &&
                 s.saw_victim;
        weft_registry_destroy(reg);
        if (rc != WEFT_OK || !ok)
            FAIL("foreach snapshot entry invalidated by visitor unregister");
    }
    return 0;
}

typedef struct find_probe {
    weft_registry *reg;
    pthread_barrier_t barrier;
    int mode; /* 0 = unregister, 1 = destroy */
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
    p.mode = mode;
    if (pthread_barrier_init(&p.barrier, NULL, 2) != 0)
        FAIL("barrier init");
    if (pthread_create(&th, NULL, find_freer, &p) != 0)
        FAIL("pthread_create");
    pthread_barrier_wait(&p.barrier);
    pthread_barrier_wait(&p.barrier);
    {
        int bad = strcmp(found->name, "target") != 0 ||
                  strcmp(found->signature, "iFi") != 0 ||
                  weft_registry_entry_is_valid(found) != 0;
        weft_registry_entry_release(found);
        pthread_join(th, NULL);
        pthread_barrier_destroy(&p.barrier);
        if (mode == 0)
            weft_registry_destroy(reg);
        if (bad)
            FAIL("acquired entry invalidated before release");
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
    (void)entry->name;
    (void)weft_registry_entry_is_valid(entry);
    atomic_fetch_add(visits, 1);
    return 0;
}

static void *storm_worker(void *opaque)
{
    storm_ctx *c = (storm_ctx *)opaque;
    char name[48];

    snprintf(name, sizeof(name), "storm_%d", c->id);
    for (long i = 0; i < c->iters; i++) {
        weft_reg_entry *ent = NULL;
        const weft_reg_entry *q = NULL;
        (void)weft_registry_register_func(c->reg, (const void *)&r_host_a,
                                          name, "iFi", &ent);
        if (weft_registry_find_by_name(c->reg, name, WEFT_REG_KIND_FUNC,
                                       &q) == WEFT_OK &&
            q != NULL) {
            (void)weft_registry_entry_is_valid(q);
            (void)q->name;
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

int main(void)
{
    long iters = stress_iterations(300);

    alarm(60);
    if (probe_foreach_unregister() != 0)
        return 1;
    if (probe_find_lifetime(0) != 0)
        return 1;
    if (probe_find_lifetime(1) != 0)
        return 1;
    if (probe_registry_storm(iters) != 0)
        return 1;

    printf("[PASS] stress.callback.lifecycle: iterations=%ld\n", iters);
    fflush(stdout);
    return g_failures == 0 ? 0 : 1;
}
