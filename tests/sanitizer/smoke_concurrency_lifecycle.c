/*
 * Minimal sanitizer smoke test for Weft (task 1.6).
 *
 * Exercises the production registry/bridge lifecycle and safe concurrent
 * dispatch through the hostfunc/bridge production code without requiring
 * libweft-engine.so. It is intended to pass under ASan+UBSan and TSan so the
 * sanitizer build/run entry can be verified independently from the known-red
 * stress fixtures under tests/stress/.
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "bridge/weft_bridge.h"
#include "registry/weft_registry.h"

#define SMOKE_THREADS 4
#define SMOKE_ROUNDS 200
#define SMOKE_LIFECYCLES 40

static int smoke_host(int x)
{
    return x * 3 + 1;
}

static int dispatch_expect(weft_registry *reg, uint32_t token, int arg,
                           int expected)
{
    weft_guest_regs regs;
    weft_guest_regs out;
    char err[160];
    int rc;

    memset(&regs, 0, sizeof(regs));
    memset(&out, 0, sizeof(out));
    regs.rdi = (uint64_t)(int64_t)arg;
    err[0] = '\0';
    rc = weft_bridge_dispatch(reg, token, &regs, &out, err, sizeof(err));
    if (rc != WEFT_OK || (int)out.rax != expected) {
        fprintf(stderr,
                "[FAIL] sanitizer.smoke: dispatch token=%u arg=%d rc=%d rax=%d "
                "expected=%d err=%s\n",
                (unsigned)token, arg, rc, (int)out.rax, expected,
                err[0] ? err : "(none)");
        return 1;
    }
    return 0;
}

typedef struct smoke_worker_arg {
    weft_registry *reg;
    uint32_t token;
    int failures;
} smoke_worker_arg;

static void *smoke_worker(void *opaque)
{
    smoke_worker_arg *a = (smoke_worker_arg *)opaque;

    for (int i = 0; i < SMOKE_ROUNDS; i++) {
        int x = (i % 97) + 1;
        if (dispatch_expect(a->reg, a->token, x, x * 3 + 1) != 0)
            a->failures++;
    }
    return NULL;
}

int main(void)
{
    int failures = 0;

    alarm(60);
    for (int n = 0; n < SMOKE_LIFECYCLES; n++) {
        weft_registry *reg = NULL;
        const weft_reg_entry *ent = NULL;
        uint32_t token;
        char name[32];

        if (weft_registry_create(&reg) != WEFT_OK || reg == NULL) {
            fprintf(stderr, "[FAIL] sanitizer.smoke: create lifecycle=%d\n", n);
            return 1;
        }
        snprintf(name, sizeof(name), "smoke_life_%d", n);
        if (weft_hostfunc_register(reg, (const void *)&smoke_host, name, "iFi",
                                   &ent) != WEFT_OK ||
            ent == NULL) {
            fprintf(stderr, "[FAIL] sanitizer.smoke: register lifecycle=%d\n", n);
            weft_registry_destroy(reg);
            return 1;
        }
        token = atomic_load(&ent->token);
        failures += dispatch_expect(reg, token, 7, 22);
        if (weft_hostfunc_unregister(reg, (const void *)&smoke_host, name) !=
            WEFT_OK) {
            fprintf(stderr, "[FAIL] sanitizer.smoke: unregister lifecycle=%d\n",
                    n);
            failures++;
        }
        if (weft_registry_prune(reg, NULL) != WEFT_OK) {
            fprintf(stderr, "[FAIL] sanitizer.smoke: prune lifecycle=%d\n", n);
            failures++;
        }
        weft_registry_destroy(reg);
    }

    {
        weft_registry *reg = NULL;
        const weft_reg_entry *ents[SMOKE_THREADS] = { NULL };
        pthread_t tids[SMOKE_THREADS];
        smoke_worker_arg args[SMOKE_THREADS];
        char names[SMOKE_THREADS][32];

        if (weft_registry_create(&reg) != WEFT_OK || reg == NULL) {
            fprintf(stderr, "[FAIL] sanitizer.smoke: create concurrent\n");
            return 1;
        }
        for (int i = 0; i < SMOKE_THREADS; i++) {
            snprintf(names[i], sizeof(names[i]), "smoke_worker_%d", i);
            if (weft_hostfunc_register(reg, (const void *)&smoke_host,
                                       names[i], "iFi", &ents[i]) != WEFT_OK ||
                ents[i] == NULL) {
                fprintf(stderr,
                        "[FAIL] sanitizer.smoke: register concurrent %d\n", i);
                weft_registry_destroy(reg);
                return 1;
            }
            args[i].reg = reg;
            args[i].token = atomic_load(&ents[i]->token);
            args[i].failures = 0;
            if (pthread_create(&tids[i], NULL, smoke_worker, &args[i]) != 0) {
                fprintf(stderr,
                        "[FAIL] sanitizer.smoke: pthread_create %d\n", i);
                weft_registry_destroy(reg);
                return 1;
            }
        }
        for (int i = 0; i < SMOKE_THREADS; i++) {
            pthread_join(tids[i], NULL);
            failures += args[i].failures;
        }
        for (int i = 0; i < SMOKE_THREADS; i++) {
            if (weft_hostfunc_unregister(reg, (const void *)&smoke_host,
                                         names[i]) != WEFT_OK)
                failures++;
        }
        weft_registry_destroy(reg);
    }

    if (failures != 0) {
        fprintf(stderr, "[FAIL] sanitizer.smoke: %d failure(s)\n", failures);
        return 1;
    }
    printf("[PASS] sanitizer.smoke: concurrency+lifecycle\n");
    fflush(stdout);
    return 0;
}
