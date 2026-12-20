#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "weft_engine.h"

static int g_failures = 0;

#define CHECK(cond, msg)                                                      \
    do {                                                                      \
        if (cond) {                                                           \
            printf("[PASS] %s\n", (msg));                                     \
        } else {                                                              \
            printf("[FAIL] %s\n", (msg));                                     \
            ++g_failures;                                                     \
        }                                                                     \
    } while (0)

static int run_cycle(const char *so_path, int dynarec, int label)
{
    weft_engine *e = NULL;
    weft_engine_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.struct_size = sizeof(cfg);
    cfg.abi_version = WEFT_ABI_VERSION;
    cfg.dynarec = dynarec;
    cfg.exit_policy = WEFT_EXIT_LINUX;

    int rc = weft_engine_init(&cfg, &e);
    CHECK(rc == WEFT_OK && e != NULL,
          label == 1 ? "weft_engine_init() succeeded"
                     : "weft_engine_init() re-init succeeded");
    if (rc != WEFT_OK || !e)
        return 1;

    void *h = weft_engine_dlopen(e, so_path, RTLD_NOW | RTLD_GLOBAL);
    CHECK(h != NULL, "weft_engine_dlopen() loaded guest .so");
    if (!h) {
        printf("  dlerror: %s\n", weft_engine_dlerror(e));
        weft_engine_cleanup(e);
        return 1;
    }

    void *add = weft_engine_dlsym(e, h, "add");
    void *hello = weft_engine_dlsym(e, h, "hello");
    CHECK(add != NULL && hello != NULL,
          "weft_engine_dlsym() resolved add/hello");
    if (!add || !hello) {
        printf("  dlerror: %s\n", weft_engine_dlerror(e));
        weft_engine_cleanup(e);
        return 1;
    }

    struct link_map *lm = NULL;
    rc = weft_engine_dlinfo(e, h, RTLD_DI_LINKMAP, &lm);
    CHECK(rc == WEFT_OK && lm != NULL,
          "weft_engine_dlinfo(RTLD_DI_LINKMAP) succeeded");

    weft_guest_regs regs;
    memset(&regs, 0, sizeof(regs));
    regs.rdi = 3;
    regs.rsi = 4;
    regs.rflags = 0x202;
    rc = weft_engine_call(e, add, &regs);
    CHECK(rc == WEFT_OK && (int)regs.rax == 7,
          "weft_engine_call add(3,4) == 7");

    memset(&regs, 0, sizeof(regs));
    regs.rdi = 10;
    regs.rsi = 32;
    regs.rflags = 0x202;
    rc = weft_engine_call(e, add, &regs);
    CHECK(rc == WEFT_OK && (int)regs.rax == 42,
          "weft_engine_call add(10,32) == 42");

    memset(&regs, 0, sizeof(regs));
    regs.rflags = 0x202;
    rc = weft_engine_call(e, hello, &regs);
    const char *s = (const char *)(uintptr_t)regs.rax;
    CHECK(rc == WEFT_OK && s != NULL &&
              strcmp(s, "hello from weft guest") == 0,
          "weft_engine_call hello() points to guest string");

    rc = weft_engine_dlclose(e, h);
    CHECK(rc == WEFT_OK, "weft_engine_dlclose() succeeded");

    weft_engine_cleanup(e);

    /* Calling cleanup on an already-freed pointer is not valid, but a new
     * cycle must work when requested (tested via --repeat). */
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 3) {
        fprintf(stderr, "usage: %s <guest.so> <dynarec: -1|0|1> [--repeat]\n",
                argv[0]);
        return 2;
    }
    const char *so = argv[1];
    int dynarec = atoi(argv[2]);
    int repeat = (argc > 3 && strcmp(argv[3], "--repeat") == 0);

    printf("engine_smoke: dynarec=%d\n", dynarec);
    g_failures += run_cycle(so, dynarec, 1);
    if (repeat)
        g_failures += run_cycle(so, dynarec, 2);

    printf("engine_smoke: %s (%d failure(s))\n",
           g_failures ? "FAIL" : "ALL PASS", g_failures);
    return g_failures ? 1 : 0;
}
