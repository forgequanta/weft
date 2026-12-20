/*
 * Task 1.1 build smoke: verify that libweft.so built by the root CMake build
 * can locate and load libweft-engine.so from its own directory ($ORIGIN) via
 * weft_load(NULL), and that weft_unload() succeeds.
 */
#define _GNU_SOURCE
#include <link.h>
#include <stdio.h>
#include <string.h>

#include "weft.h"

static int g_seen_engine = 0;

static int find_engine_cb(struct dl_phdr_info *info, size_t size, void *data)
{
    (void)size;
    (void)data;
    if (info->dlpi_name && strstr(info->dlpi_name, "libweft-engine.so") != NULL)
        g_seen_engine = 1;
    return 0;
}

int main(void)
{
    weft_ctx *w = weft_load(NULL);
    if (w == NULL) {
        const char *err = weft_dlerror(NULL);
        fprintf(stderr, "[FAIL] weft_load(NULL) returned NULL: %s\n",
                err ? err : "(no error)");
        return 1;
    }

    dl_iterate_phdr(find_engine_cb, NULL);
    if (!g_seen_engine) {
        fprintf(stderr,
                "[FAIL] weft_load(NULL) succeeded but libweft-engine.so "
                "was not loaded\n");
        weft_unload(w);
        return 1;
    }

    if (weft_unload(w) != WEFT_OK) {
        fprintf(stderr, "[FAIL] weft_unload() failed\n");
        return 1;
    }

    printf("[PASS] weft_load(NULL) loaded libweft-engine.so from $ORIGIN\n");
    printf("[PASS] weft_unload() succeeded\n");
    return 0;
}
