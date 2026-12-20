/*
 * Task 1.1/1.2 build smoke: verify that libweft.so built by the root CMake
 * build can locate and load libweft-engine.so from its own directory ($ORIGIN)
 * via weft_load(NULL), that it is the sibling engine (not one found through
 * LD_LIBRARY_PATH), and that weft_unload() succeeds. The --expect-fail mode
 * verifies that a libweft.so copy without a sibling engine rejects weft_load()
 * even when the host LD_LIBRARY_PATH contains a complete engine library.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <limits.h>
#include <link.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "weft.h"

typedef weft_ctx *(*load_fn_t)(const weft_config *);
typedef int (*unload_fn_t)(weft_ctx *);
typedef const char *(*dlerror_fn_t)(const weft_ctx *);

typedef struct weft_api {
    void *lib;
    load_fn_t load;
    unload_fn_t unload;
    dlerror_fn_t dlerror;
} weft_api;

static int g_seen_engine = 0;
static char g_engine_path[PATH_MAX] = "";

static int find_engine_cb(struct dl_phdr_info *info, size_t size, void *data)
{
    (void)size;
    (void)data;
    if (info->dlpi_name && strstr(info->dlpi_name, "libweft-engine.so") != NULL) {
        if (g_seen_engine == 0)
            snprintf(g_engine_path, sizeof(g_engine_path), "%s", info->dlpi_name);
        g_seen_engine++;
    }
    return 0;
}

static void dir_of(const char *path, char *out, size_t outcap)
{
    const char *slash = strrchr(path, '/');
    size_t len;

    if (slash == NULL) {
        snprintf(out, outcap, ".");
        return;
    }
    len = (size_t)(slash - path);
    if (len == 0) {
        snprintf(out, outcap, "/");
        return;
    }
    if (len >= outcap)
        len = outcap - 1;
    memcpy(out, path, len);
    out[len] = '\0';
}

static int dirs_match(const char *a, const char *b)
{
    char ra[PATH_MAX], rb[PATH_MAX], da[PATH_MAX], db[PATH_MAX];

    if (realpath(a, ra) == NULL || realpath(b, rb) == NULL)
        return 0;
    dir_of(ra, da, sizeof(da));
    dir_of(rb, db, sizeof(db));
    return strcmp(da, db) == 0;
}

static int api_open(const char *libpath, weft_api *api)
{
    memset(api, 0, sizeof(*api));
    api->lib = dlopen(libpath, RTLD_NOW | RTLD_LOCAL);
    if (api->lib == NULL) {
        fprintf(stderr, "[FAIL] dlopen(%s) failed: %s\n", libpath, dlerror());
        return -1;
    }
    api->load = (load_fn_t)(uintptr_t)dlsym(api->lib, "weft_load");
    api->unload = (unload_fn_t)(uintptr_t)dlsym(api->lib, "weft_unload");
    api->dlerror = (dlerror_fn_t)(uintptr_t)dlsym(api->lib, "weft_dlerror");
    if (api->load == NULL || api->unload == NULL || api->dlerror == NULL) {
        fprintf(stderr, "[FAIL] missing libweft API symbols in %s\n", libpath);
        dlclose(api->lib);
        api->lib = NULL;
        return -1;
    }
    return 0;
}

static int run_expect_fail(const char *libpath)
{
    weft_api api;
    weft_ctx *w;
    const char *err;

    if (api_open(libpath, &api) != 0)
        return 2;
    w = api.load(NULL);
    if (w != NULL) {
        fprintf(stderr,
                "[FAIL] weft_load loaded an engine from LD_LIBRARY_PATH even "
                "though $ORIGIN/libweft-engine.so is absent\n");
        api.unload(w);
        dlclose(api.lib);
        return 1;
    }
    err = api.dlerror(NULL);
    if (err == NULL || err[0] == '\0') {
        fprintf(stderr, "[FAIL] missing sibling engine produced no diagnostic\n");
        dlclose(api.lib);
        return 1;
    }
    dlclose(api.lib);
    printf("[PASS] missing $ORIGIN engine rejected despite LD_LIBRARY_PATH\n");
    return 0;
}

int main(int argc, char **argv)
{
    const char *libpath;
    weft_api api;
    weft_ctx *w;
    Dl_info self_info;

    if (argc >= 3 && strcmp(argv[1], "--expect-fail") == 0)
        return run_expect_fail(argv[2]);
    libpath = (argc >= 2 && argv[1][0] != '\0')
                  ? argv[1]
                  : "./libweft.so";
    if (api_open(libpath, &api) != 0)
        return 2;

    w = api.load(NULL);
    if (w == NULL) {
        const char *err = api.dlerror(NULL);
        fprintf(stderr, "[FAIL] weft_load(NULL) returned NULL: %s\n",
                err ? err : "(no error)");
        dlclose(api.lib);
        return 1;
    }

    dl_iterate_phdr(find_engine_cb, NULL);
    if (!g_seen_engine || g_engine_path[0] == '\0') {
        fprintf(stderr,
                "[FAIL] weft_load(NULL) succeeded but libweft-engine.so "
                "was not loaded\n");
        api.unload(w);
        dlclose(api.lib);
        return 1;
    }
    memset(&self_info, 0, sizeof(self_info));
    if (dladdr((const void *)api.load, &self_info) == 0 ||
        self_info.dli_fname == NULL ||
        !dirs_match(g_engine_path, self_info.dli_fname)) {
        fprintf(stderr,
                "[FAIL] libweft-engine.so was loaded from %s, not from "
                "libweft.so $ORIGIN\n",
                g_engine_path);
        api.unload(w);
        dlclose(api.lib);
        return 1;
    }

    if (api.unload(w) != WEFT_OK) {
        fprintf(stderr, "[FAIL] weft_unload() failed\n");
        dlclose(api.lib);
        return 1;
    }

    printf("[PASS] weft_load(NULL) loaded libweft-engine.so from $ORIGIN\n");
    printf("[PASS] weft_unload() succeeded\n");
    dlclose(api.lib);
    return 0;
}
