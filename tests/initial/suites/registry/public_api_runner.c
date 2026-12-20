/*
 * Public hostfunc/hostdata API integration check for the registry suite
 * (task 4.7). Links only libweft.so (engine auto-resolved via $ORIGIN).
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "weft.h"

static int g_host_calls = 0;
static int g_host_data = 7;
static int g_call_data = 321;

static int pub_host_i(int x)
{
    g_host_calls++;
    return x * 4 + 1;
}

static int pub_host_reload(int x)
{
    return x + 100;
}

#define CHECK(cond, ...)                                                   \
    do {                                                                   \
        if (!(cond)) {                                                     \
            printf("[FAIL] registry.public_api: ");                        \
            printf(__VA_ARGS__);                                           \
            printf("\n");                                                  \
            fflush(stdout);                                                \
            return 1;                                                      \
        }                                                                  \
    } while (0)

int main(int argc, char **argv)
{
    const char *dir = NULL;
    char path[1024];
    weft_config cfg;
    weft_ctx *w = NULL;
    weft_ctx *old;
    void *h = NULL;
    void *fn_call = NULL;
    void *fn_read = NULL;
    void *fn_write = NULL;
    int (*call_i)(int);
    int (*read_v)(void);
    void (*write_i)(int);
    int v = 0;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--guests-dir") == 0 && i + 1 < argc) {
            dir = argv[++i];
        }
    }
    if (dir == NULL) {
        printf("[FAIL] registry.public_api: missing --guests-dir\n");
        return 1;
    }

    memset(&cfg, 0, sizeof(cfg));
    cfg.struct_size = sizeof(cfg);
    cfg.abi_version = WEFT_ABI_VERSION;
    /* Leave dynarec at its default (-1) rather than hardcoding interpreter
     * mode so run_all.sh --dynarec 0/1 can exercise the public API path with
     * the selected engine backend. Explicit cfg.dynarec=0/1 configurations
     * elsewhere remain untouched by the interposer. */
    cfg.dynarec = -1;
    cfg.exit_policy = WEFT_EXIT_LINUX;
    w = weft_load(&cfg);
    if (w == NULL) {
        const char *err = weft_dlerror(NULL);
        printf("[FAIL] registry.public_api: weft_load failed: %s\n",
               err ? err : "(no error)");
        return 1;
    }

    /* Duplicate / conflict / invalid parameter behavior through public API. */
    CHECK(weft_register_hostfunc(w, (const void *)&pub_host_i, "test_host_i",
                                 "iFi") == WEFT_OK,
          "register_hostfunc failed");
    CHECK(weft_register_hostfunc(w, (const void *)&pub_host_i, "test_host_i",
                                 "iFi") == WEFT_OK,
          "duplicate register should reuse");
    CHECK(weft_register_hostfunc(w, (const void *)&pub_host_i, "test_host_i",
                                 "iFii") == WEFT_ERR_CONFLICT,
          "same name/different signature should conflict");
    CHECK(weft_register_hostfunc(w, NULL, "x", "iFi") < 0,
          "NULL entry should fail");
    CHECK(weft_register_hostfunc(w, (const void *)&pub_host_i, "", "iFi") < 0,
          "empty name should fail");
    CHECK(weft_register_hostfunc(w, (const void *)&pub_host_i, "bad_sig",
                                 "not_a_sig") < 0,
          "invalid signature should fail");
    CHECK(weft_register_hostdata(w, &g_host_data, "test_host_data") == WEFT_OK,
          "register_hostdata failed");

    snprintf(path, sizeof(path), "%s/libguest_registry_main.so", dir);
    h = weft_dlopen(w, path, RTLD_NOW);
    if (h == NULL) {
        const char *err = weft_dlerror(w);
        printf("[FAIL] registry.public_api: dlopen(%s) failed: %s\n", path,
               err ? err : "(no error)");
        return 1;
    }

    fn_call = weft_dlsym_with_signature(w, h, "call_test_host_i", "iFi");
    if (fn_call == NULL) {
        const char *err = weft_dlerror(w);
        printf("[FAIL] registry.public_api: dlsym call_test_host_i failed: %s\n",
               err ? err : "(no error)");
        return 1;
    }
    fn_read = weft_dlsym_with_signature(w, h, "read_test_host_data", "iFv");
    CHECK(fn_read != NULL, "dlsym read_test_host_data failed");
    fn_write = weft_dlsym_with_signature(w, h, "write_test_host_data", "vFi");
    CHECK(fn_write != NULL, "dlsym write_test_host_data failed");

    call_i = (int (*)(int))fn_call;
    read_v = (int (*)(void))fn_read;
    write_i = (void (*)(int))fn_write;

    v = call_i(5);
    CHECK(v == 21 && g_host_calls == 1,
          "hostfunc call expected 21/calls=1 got %d/%d", v, g_host_calls);

    v = read_v();
    CHECK(v == 7, "initial hostdata read expected 7 got %d", v);
    g_host_data = 41;
    v = read_v();
    CHECK(v == 41, "hostdata read after host write expected 41 got %d", v);
    write_i(123);
    CHECK(g_host_data == 123, "guest hostdata write expected 123 got %d",
          g_host_data);

    /* Unregister: name lookup fails, old bridge call is a safe failure and
     * never reaches the host function. */
    CHECK(weft_unregister_hostfunc(w, (const void *)&pub_host_i,
                                   "test_host_i") == WEFT_OK,
          "unregister_hostfunc failed");
    CHECK(weft_unregister_hostfunc(w, (const void *)&pub_host_i,
                                   "test_host_i") < 0,
          "second unregister should fail");
    v = call_i(5);
    CHECK(g_host_calls == 1 && v != 21,
          "unregistered old pointer still called host: v=%d calls=%d", v,
          g_host_calls);

    /* hostdata resolved as a function must be a hard loader error. */
    CHECK(weft_register_hostdata(w, &g_call_data, "test_host_call") == WEFT_OK,
          "register hostdata test_host_call failed");
    snprintf(path, sizeof(path), "%s/libguest_registry_hostdata_call.so", dir);
    {
        void *bad = weft_dlopen(w, path, RTLD_NOW);
        const char *err;
        CHECK(bad == NULL, "hostdata unexpectedly resolved as callable function");
        err = weft_dlerror(w);
        CHECK(err != NULL && strstr(err, "test_host_call") != NULL &&
                  (strstr(err, "hostdata") != NULL ||
                   strstr(err, "not callable") != NULL),
              "hostdata-as-function dlerror unexpected: '%s'",
              err ? err : "(null)");
    }

    /* Guest-side dlsym failure left pending must not turn a successful call
     * into an engine failure. */
    snprintf(path, sizeof(path), "%s/libguest_registry_missing.so", dir);
    {
        void *mh = weft_dlopen(w, path, RTLD_LAZY);
        void *mfn;
        int (*call_dlsym_missing)(void);
        const char *err;
        if (mh == NULL) {
            err = weft_dlerror(w);
            CHECK(0, "lazy missing-symbol fixture dlopen failed: %s",
                  err ? err : "(null)");
        }
        mfn = weft_dlsym_with_signature(w, mh,
                                        "call_dlsym_missing_ignored", "iFv");
        if (mfn == NULL) {
            err = weft_dlerror(w);
            CHECK(0, "dlsym guest dlsym-missing fixture failed: %s",
                  err ? err : "(null)");
        }
        call_dlsym_missing = (int (*)(void))mfn;
        v = call_dlsym_missing();
        CHECK(v == 42,
              "guest dlsym failure should be recoverable and return 42, got %d",
              v);
        CHECK(weft_dlclose(w, mh) == WEFT_OK, "dlclose missing fixture failed");
    }

    CHECK(weft_dlclose(w, h) == WEFT_OK, "dlclose failed");
    old = w;
    CHECK(weft_unload(w) == WEFT_OK, "unload failed");
    /* Stale context calls fail safely without dereferencing retired handles. */
    CHECK(weft_register_hostfunc(old, (const void *)&pub_host_i, "stale",
                                 "iFi") < 0,
          "register on unloaded ctx should fail");
    CHECK(weft_unregister_hostfunc(old, (const void *)&pub_host_i,
                                   "test_host_i") < 0,
          "unregister on unloaded ctx should fail");

    /* Reload: a fresh context gets fresh state and can register callbacks. */
    w = weft_load(&cfg);
    CHECK(w != NULL, "reload weft_load failed");
    CHECK(weft_register_hostfunc(w, (const void *)&pub_host_reload,
                                 "reload_fn", "iFi") == WEFT_OK,
          "reload register_hostfunc failed");
    CHECK(weft_unregister_hostfunc(w, (const void *)&pub_host_reload,
                                   "reload_fn") == WEFT_OK,
          "reload unregister_hostfunc failed");
    CHECK(weft_unload(w) == WEFT_OK, "reload unload failed");

    printf("[PASS] registry.public_api\n");
    fflush(stdout);
    return 0;
}
