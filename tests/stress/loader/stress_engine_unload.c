/*
 * Stress fixture: legal load/dlopen/dlclose/unload resource release cycles
 * against the real embedded engine (libweft.so + libweft-engine.so).
 *
 * The previous snapshot/OOM/CANCEL fault-injection cases depended on removed
 * production WEFT_TEST_* hooks and private DI protocol requests. This fixture
 * instead checks the legal lifecycle contract repeatedly: each cycle creates a
 * context, opens a wrapped host library, resolves and calls a signature stub,
 * closes the handle, unloads the context, and verifies the next cycle works
 * cleanly. Overlapping close/unload with live calls is caller UB and is not
 * exercised.
 *
 * The real box64 engine is unsanitized and conflicts with the TSan runtime;
 * this fixture reports an explicit SKIP under TSan and runs under ASan+UBSan
 * and plain builds.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "weft.h"

#ifndef WEFT_TEST_SKIP_RETURN_CODE
#define WEFT_TEST_SKIP_RETURN_CODE 77
#endif

typedef struct weft_api {
    void *lib;
    weft_ctx *(*load)(const weft_config *);
    int (*unload)(weft_ctx *);
    void *(*dlopen_fn)(weft_ctx *, const char *, int);
    int (*dlclose_fn)(weft_ctx *, void *);
    void *(*dlsym_sig)(weft_ctx *, void *, const char *, const char *);
    const char *(*dlerror_fn)(weft_ctx *);
} weft_api;

static weft_api g_api;

static int find_root(char *out, size_t cap)
{
    const char *file = __FILE__;
    const char *marker = strstr(file, "/tests/stress/loader/");
    if (file[0] != '/' || marker == NULL)
        return 0;
    size_t len = (size_t)(marker - file);
    if (len + 1 > cap)
        return 0;
    memcpy(out, file, len);
    out[len] = '\0';
    return 1;
}

static int load_api(const char *root, int *lib_opened)
{
    const char *envp = getenv("WEFT_LIBWEFT");
    char path[PATH_MAX];
    const char *cands[6];
    int n = 0;

    *lib_opened = 0;
    memset(&g_api, 0, sizeof(g_api));
    if (envp && envp[0])
        cands[n++] = envp;
    snprintf(path, sizeof(path), "%s/build/libweft.so", root);
    cands[n++] = path;
    cands[n++] = "./libweft.so";
    cands[n++] = "build/libweft.so";
    cands[n] = NULL;
    for (int i = 0; cands[i]; i++) {
        g_api.lib = dlopen(cands[i], RTLD_NOW | RTLD_LOCAL);
        if (g_api.lib)
            break;
    }
    if (!g_api.lib)
        return 0;
    *lib_opened = 1;
    g_api.load = (weft_ctx *(*)(const weft_config *))
        dlsym(g_api.lib, "weft_load");
    g_api.unload = (int (*)(weft_ctx *))dlsym(g_api.lib, "weft_unload");
    g_api.dlopen_fn = (void *(*)(weft_ctx *, const char *, int))
        dlsym(g_api.lib, "weft_dlopen");
    g_api.dlclose_fn = (int (*)(weft_ctx *, void *))
        dlsym(g_api.lib, "weft_dlclose");
    g_api.dlsym_sig =
        (void *(*)(weft_ctx *, void *, const char *, const char *))
            dlsym(g_api.lib, "weft_dlsym_with_signature");
    g_api.dlerror_fn = (const char *(*)(weft_ctx *))
        dlsym(g_api.lib, "weft_dlerror");
    if (!g_api.load || !g_api.unload || !g_api.dlopen_fn ||
        !g_api.dlclose_fn || !g_api.dlsym_sig || !g_api.dlerror_fn) {
        dlclose(g_api.lib);
        memset(&g_api, 0, sizeof(g_api));
        return 0;
    }
    return 1;
}

static long stress_rounds(void)
{
    const char *env = getenv("WEFT_STRESS_ITERS");
    if (env != NULL && env[0] != '\0') {
        char *end = NULL;
        long v = strtol(env, &end, 10);
        if (end != NULL && *end == '\0' && v > 0)
            return v;
    }
    return 12;
}

static int run_cycle(long round)
{
    weft_ctx *w = g_api.load(NULL);
    void *h;
    void *stub;
    int (*unlink_fn)(const char *) = NULL;

    if (w == NULL) {
        fprintf(stderr,
                "stress.loader.engine_unload: round %ld load failed: %s\n",
                round, g_api.dlerror_fn(NULL) ? g_api.dlerror_fn(NULL)
                                               : "(no dlerror)");
        return 1;
    }
    h = g_api.dlopen_fn(w, "librt.so.1", RTLD_NOW | RTLD_GLOBAL);
    if (h == NULL) {
        const char *err = g_api.dlerror_fn(w);
        printf("[SKIP] stress.loader.engine_unload: wrapped librt.so.1 "
               "unavailable: %s\n", err ? err : "(no dlerror)");
        fflush(stdout);
        g_api.unload(w);
        return WEFT_TEST_SKIP_RETURN_CODE;
    }
    stub = g_api.dlsym_sig(w, h, "mq_unlink", "iFp");
    if (stub == NULL) {
        fprintf(stderr,
                "stress.loader.engine_unload: round %ld dlsym mq_unlink "
                "failed\n", round);
        g_api.dlclose_fn(w, h);
        g_api.unload(w);
        return 1;
    }
    memcpy(&unlink_fn, &stub, sizeof(unlink_fn));
    if (unlink_fn("/weft-no-such-mqueue") == 0) {
        fprintf(stderr,
                "stress.loader.engine_unload: round %ld unexpected mq_unlink "
                "success\n", round);
        g_api.dlclose_fn(w, h);
        g_api.unload(w);
        return 1;
    }
    if (g_api.dlclose_fn(w, h) != WEFT_OK) {
        fprintf(stderr,
                "stress.loader.engine_unload: round %ld dlclose failed\n",
                round);
        g_api.unload(w);
        return 1;
    }
    if (g_api.unload(w) != WEFT_OK) {
        fprintf(stderr,
                "stress.loader.engine_unload: round %ld unload failed\n",
                round);
        return 1;
    }
    return 0;
}

int main(void)
{
    char root[PATH_MAX];
    long rounds;
    pid_t pid;
    int status = 0;
    int lib_opened = 0;

#if defined(__SANITIZE_THREAD__) && __SANITIZE_THREAD__
    printf("[SKIP] stress.loader.engine_unload: TSan runtime cannot coexist "
           "with unsanitized box64 engine signal/JIT path; covered by "
           "ASan+UBSan/plain runs plus the pure-Weft mock-engine "
           "stress_loader_mock_lifecycle fixture under TSan\n");
    return WEFT_TEST_SKIP_RETURN_CODE;
#endif
    alarm(60);
    if (!find_root(root, sizeof(root))) {
        printf("[FAIL] stress.loader.engine_unload: cannot locate repo root\n");
        return 1;
    }
    if (!load_api(root, &lib_opened)) {
        if (!lib_opened) {
            printf("[SKIP] stress.loader.engine_unload: libweft.so missing "
                   "(set WEFT_LIBWEFT or provide %s/build/libweft.so)\n", root);
            return WEFT_TEST_SKIP_RETURN_CODE;
        }
        printf("[FAIL] stress.loader.engine_unload: libweft.so missing required "
               "public API symbols\n");
        return 1;
    }
    rounds = stress_rounds();
    fflush(NULL);
    pid = fork();
    if (pid < 0) {
        printf("[FAIL] stress.loader.engine_unload: fork failed: %s\n",
               strerror(errno));
        dlclose(g_api.lib);
        return 1;
    }
    if (pid == 0) {
        int fail = 0;
        for (long r = 0; r < rounds && fail == 0; r++)
            fail = run_cycle(r);
        if (fail != 0)
            _exit(fail == WEFT_TEST_SKIP_RETURN_CODE ? fail : 1);
        printf("[PASS] stress.loader.engine_unload: %ld legal "
               "load/dlopen/dlclose/unload cycles\n", rounds);
        fflush(stdout);
        _exit(0);
    }
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) {
            status = -1;
            break;
        }
    }
    dlclose(g_api.lib);
    if (status < 0 || !WIFEXITED(status)) {
        printf("[FAIL] stress.loader.engine_unload: child status=0x%x\n",
               status);
        return 1;
    }
    return WEXITSTATUS(status);
}
