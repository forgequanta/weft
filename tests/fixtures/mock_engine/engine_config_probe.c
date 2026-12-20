/*
 * Task 2.1 red probe for the engine side of the D2 ABI handshake.
 *
 * Loads the real libweft-engine.so and verifies weft_engine_init rejects
 * missing/mismatched weft_engine_config.struct_size/abi_version early. When
 * argv[2]/argv[3] supply the valid struct_size/abi_version captured from the
 * default libweft config, it also verifies a valid config initializes and
 * cleans up successfully as a positive control.
 *
 * Before task 2.2 adds the fields this probe fails to compile (red evidence).
 */
#define _GNU_SOURCE
#include "weft_engine.h"

#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef int (*engine_init_fn)(const weft_engine_config *, weft_engine **);
typedef void (*engine_cleanup_fn)(weft_engine *);
typedef const char *(*engine_dlerror_fn)(weft_engine *);

static int failures;

static void fail(const char *msg)
{
    failures++;
    fprintf(stderr, "engine_config_probe FAIL: %s\n", msg);
}

static void default_ec(weft_engine_config *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->dynarec = -1;
    cfg->exit_policy = WEFT_EXIT_LINUX;
}

static void expect_rejected(engine_init_fn init_fn, engine_dlerror_fn err_fn,
                            const weft_engine_config *cfg, const char *label)
{
    weft_engine *e = (weft_engine *)(uintptr_t)0x1;
    int rc = init_fn(cfg, &e);
    const char *err;

    if (rc == WEFT_OK) {
        fail(label);
        return;
    }
    if (e != NULL)
        fail("failed engine init left non-NULL engine pointer");
    err = err_fn ? err_fn(NULL) : NULL;
    if (err == NULL || err[0] == '\0') {
        fprintf(stderr,
                "engine_config_probe FAIL: %s produced no readable error\n",
                label);
        failures++;
    }
}

int main(int argc, char **argv)
{
    void *lib;
    engine_init_fn init_fn;
    engine_cleanup_fn cleanup_fn;
    engine_dlerror_fn err_fn;
    weft_engine_config cfg;

    if (argc < 2) {
        fprintf(stderr, "usage: %s /path/to/libweft-engine.so "
                        "[valid_struct_size valid_abi_version]\n",
                argv[0]);
        return 2;
    }
    alarm(60);
    lib = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (lib == NULL) {
        fprintf(stderr, "engine_config_probe: dlopen(%s) failed: %s\n",
                argv[1], dlerror());
        return 2;
    }
    init_fn = (engine_init_fn)dlsym(lib, "weft_engine_init");
    cleanup_fn = (engine_cleanup_fn)dlsym(lib, "weft_engine_cleanup");
    err_fn = (engine_dlerror_fn)dlsym(lib, "weft_engine_dlerror");
    if (init_fn == NULL || cleanup_fn == NULL || err_fn == NULL) {
        fprintf(stderr,
                "engine_config_probe: missing weft_engine_init/cleanup/dlerror "
                "in %s\n",
                argv[1]);
        dlclose(lib);
        return 2;
    }

    /* Missing struct_size/abi_version fields. */
    default_ec(&cfg);
    expect_rejected(init_fn, err_fn, &cfg,
                    "weft_engine_init accepted missing struct_size/abi_version");

    /* Mismatched abi_version. */
    default_ec(&cfg);
    cfg.struct_size = sizeof(cfg);
    cfg.abi_version = 0xdeadbeefU;
    expect_rejected(init_fn, err_fn, &cfg,
                    "weft_engine_init accepted mismatched abi_version");

    /* Missing struct_size with a non-zero version. */
    default_ec(&cfg);
    cfg.struct_size = 0;
    cfg.abi_version = 1U;
    expect_rejected(init_fn, err_fn, &cfg,
                    "weft_engine_init accepted struct_size=0");

    /* Truncated struct_size with a non-zero version. */
    default_ec(&cfg);
    cfg.struct_size = sizeof(cfg) - 1;
    cfg.abi_version = 1U;
    expect_rejected(init_fn, err_fn, &cfg,
                    "weft_engine_init accepted struct_size=sizeof(cfg)-1");

    /* Positive control: valid config values captured from libweft's default
     * config must initialize and clean up successfully. */
    if (argc >= 4) {
        unsigned long long valid_size = strtoull(argv[2], NULL, 10);
        unsigned long long valid_abi = strtoull(argv[3], NULL, 10);
        weft_engine *e = NULL;
        int rc;

        default_ec(&cfg);
        cfg.struct_size = (size_t)valid_size;
        cfg.abi_version = valid_abi;
        rc = init_fn(&cfg, &e);
        if (rc != WEFT_OK || e == NULL) {
            const char *err = err_fn(NULL);
            fprintf(stderr,
                    "engine_config_probe FAIL: valid config init failed "
                    "(struct_size=%llu abi_version=%llu rc=%d): %s\n",
                    valid_size, valid_abi, rc,
                    err ? err : "(no error)");
            failures++;
        } else {
            cleanup_fn(e);
        }
    }

    dlclose(lib);
    return failures == 0 ? 0 : 1;
}
