/*
 * Task 5.6 spike: minimal public loader API integration smoke test.
 *
 * Links against both build/libweft.so and build/libweft-engine.so.  Exercises
 * the public lifecycle + loader contract:
 *   weft_load/weft_unload, weft_dlopen/dlclose/dlsym/dlinfo/dlerror,
 *   weft_dlsym_with_signature/weft_method_stub over the real engine, error
 *   paths, repeated open/close, fake/closed handles, and multi-context
 *   handle isolation.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <link.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "weft.h"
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

static void check_consumed_error(weft_ctx *w, const char *msg,
                                 const char *needle)
{
    const char *err = weft_dlerror(w);
    int ok = err != NULL && err[0] != '\0' &&
             (needle == NULL || strstr(err, needle) != NULL);
    if (ok)
        printf("[PASS] %s (%s)\n", msg, err);
    else {
        printf("[FAIL] %s (error=%s, needle=%s)\n", msg,
               err ? err : "(null)", needle ? needle : "(none)");
        ++g_failures;
    }
}

static int run_basic_paths(const char *guest)
{
    weft_ctx *w;
    void *h;
    void *raw_add;
    void *stub_add;
    void *stub_hello;
    void *stub_raw;
    int (*add_fn)(int, int);
    const char *(*hello_fn)(void);
    struct link_map *lm = NULL;
    void *dummy = NULL;

    w = weft_load(NULL);
    CHECK(w != NULL, "weft_load(NULL) succeeded");
    if (w == NULL)
        return 1;

    h = weft_dlopen(w, guest, RTLD_NOW);
    CHECK(h != NULL, "weft_dlopen(guest, RTLD_NOW) succeeded");
    if (h == NULL) {
        const char *err = weft_dlerror(w);
        printf("  dlopen error: %s\n", err ? err : "(null)");
        weft_unload(w);
        return 1;
    }
    CHECK(weft_dlerror(w) == NULL, "weft_dlerror(w) is NULL after successful dlopen");

    raw_add = weft_dlsym(w, h, "add");
    CHECK(raw_add != NULL, "weft_dlsym(w, h, \"add\") returned guest address");
    CHECK(weft_dlerror(w) == NULL, "weft_dlerror(w) is NULL after successful dlsym");

    stub_add = weft_dlsym_with_signature(w, h, "add", "iFii");
    CHECK(stub_add != NULL, "weft_dlsym_with_signature(add, iFii) returned stub");
    if (stub_add != NULL) {
        add_fn = (int (*)(int, int))stub_add;
        CHECK(add_fn(3, 4) == 7, "signature stub add(3,4) == 7");
        CHECK(add_fn(20, 22) == 42, "signature stub add(20,22) == 42");
    }
    CHECK(weft_dlerror(w) == NULL, "weft_dlerror(w) is NULL after stub call");

    stub_hello = weft_dlsym_with_signature(w, h, "hello", "pFv");
    CHECK(stub_hello != NULL, "weft_dlsym_with_signature(hello, pFv) returned stub");
    if (stub_hello != NULL) {
        hello_fn = (const char *(*)(void))stub_hello;
        const char *s = hello_fn();
        CHECK(s != NULL && strcmp(s, "hello from x86_64") == 0,
              "signature stub hello() returned guest string");
    }

    stub_raw = weft_method_stub(w, "iFii", raw_add);
    CHECK(stub_raw != NULL, "weft_method_stub(iFii, raw add) returned stub");
    if (stub_raw != NULL) {
        add_fn = (int (*)(int, int))stub_raw;
        CHECK(add_fn(10, 32) == 42, "method_stub add(10,32) == 42");
    }

    CHECK(weft_dlinfo(w, h, RTLD_DI_LINKMAP, &lm) == WEFT_OK,
          "weft_dlinfo(RTLD_DI_LINKMAP) succeeded");
    CHECK(lm != NULL && lm->l_name != NULL,
          "weft_dlinfo(RTLD_DI_LINKMAP) produced readable link_map l_name");
    if (lm != NULL && lm->l_name != NULL)
        printf("  link_map.l_name=%s\n", lm->l_name);
    CHECK(weft_dlerror(w) == NULL, "weft_dlerror(w) is NULL after dlinfo success");

    lm = NULL;
    CHECK(weft_dlinfo(w, h, 0x7fff, &dummy) == WEFT_ERR_UNSUPPORTED,
          "weft_dlinfo(unknown request) returns WEFT_ERR_UNSUPPORTED");
    check_consumed_error(w, "unknown dlinfo request sets error", NULL);
    CHECK(weft_dlerror(w) == NULL, "weft_dlerror consumes the error");

    /* Unknown symbol. */
    CHECK(weft_dlsym(w, h, "weft_no_such_symbol_xyz") == NULL,
          "weft_dlsym(unknown symbol) returns NULL");
    check_consumed_error(w, "unknown symbol sets error containing name",
                         "weft_no_such_symbol_xyz");

    /* NULL arguments. */
    CHECK(weft_dlopen(NULL, guest, RTLD_NOW) == NULL,
          "weft_dlopen(NULL ctx) returns NULL");
    check_consumed_error(NULL, "dlopen(NULL ctx) sets global error", NULL);
    CHECK(weft_dlsym(w, h, NULL) == NULL,
          "weft_dlsym(NULL name) returns NULL");
    check_consumed_error(w, "dlsym(NULL name) sets error", NULL);
    CHECK(weft_dlsym(w, h, "") == NULL,
          "weft_dlsym(empty name) returns NULL");
    check_consumed_error(w, "dlsym(empty name) sets error", NULL);
    CHECK(weft_dlclose(w, NULL) != WEFT_OK,
          "weft_dlclose(NULL handle) returns error");
    check_consumed_error(w, "dlclose(NULL handle) sets error", NULL);
    CHECK(weft_dlinfo(w, NULL, RTLD_DI_LINKMAP, &lm) != WEFT_OK,
          "weft_dlinfo(NULL handle) returns error");
    check_consumed_error(w, "dlinfo(NULL handle) sets error", NULL);

    /* Forged handle. */
    {
        void *bad = (void *)(uintptr_t)0xdeadbeefcafef00dULL;
        CHECK(weft_dlclose(w, bad) != WEFT_OK,
              "weft_dlclose(forged handle) returns error");
        check_consumed_error(w, "dlclose(forged handle) sets error", NULL);
        CHECK(weft_dlinfo(w, bad, RTLD_DI_LINKMAP, &lm) != WEFT_OK,
              "weft_dlinfo(forged handle) returns error");
        check_consumed_error(w, "dlinfo(forged handle) sets error", NULL);
        CHECK(weft_dlsym(w, bad, "add") == NULL,
              "weft_dlsym(forged handle) returns NULL");
        check_consumed_error(w, "dlsym(forged handle) sets error", NULL);
    }

    /* Missing library. */
    CHECK(weft_dlopen(w, "/nonexistent/weft/public_loader_missing.so",
                      RTLD_NOW) == NULL,
          "weft_dlopen(missing .so) returns NULL");
    check_consumed_error(w, "missing .so error mentions path",
                         "/nonexistent/weft/public_loader_missing.so");

    /* Global pseudo handle (NULL / "" paths). */
    {
        void *g1 = weft_dlopen(w, NULL, RTLD_NOW);
        void *g2 = weft_dlopen(w, "", RTLD_NOW);
        CHECK(g1 != NULL, "weft_dlopen(NULL path) returns global pseudo-handle");
        CHECK(g2 != NULL, "weft_dlopen(\"\" path) returns global pseudo-handle");
        CHECK(weft_dlerror(w) == NULL, "no error after global pseudo-handle opens");
        if (g1 != NULL)
            CHECK(weft_dlclose(w, g1) == WEFT_OK,
                  "weft_dlclose(global pseudo-handle) is no-op success");
        if (g2 != NULL)
            CHECK(weft_dlclose(w, g2) == WEFT_OK,
                  "weft_dlclose(second global pseudo-handle) is no-op success");
        CHECK(weft_dlerror(w) == NULL, "no error after closing pseudo-handles");
    }

    /* Close handle, then stale operations must fail safely. */
    CHECK(weft_dlclose(w, h) == WEFT_OK, "weft_dlclose(h) succeeded");
    CHECK(weft_dlclose(w, h) != WEFT_OK,
          "second weft_dlclose(h) returns error");
    check_consumed_error(w, "double dlclose sets error", NULL);
    CHECK(weft_dlinfo(w, h, RTLD_DI_LINKMAP, &lm) != WEFT_OK,
          "weft_dlinfo(closed handle) returns error");
    check_consumed_error(w, "dlinfo(closed handle) sets error", NULL);
    CHECK(weft_dlsym(w, h, "add") == NULL,
          "weft_dlsym(closed handle) returns NULL");
    check_consumed_error(w, "dlsym(closed handle) sets error", NULL);

    CHECK(weft_unload(w) == WEFT_OK, "weft_unload(w) succeeded");
    return 0;
}

static void run_repeat_and_unload_paths(const char *guest)
{
    weft_ctx *w;
    void *h1;
    void *h2;
    int i;

    w = weft_load(NULL);
    CHECK(w != NULL, "repeat: weft_load succeeded");
    if (w == NULL)
        return;

    /* Reference counting: two opens, one close keeps library usable. */
    h1 = weft_dlopen(w, guest, RTLD_NOW);
    h2 = weft_dlopen(w, guest, RTLD_NOW);
    CHECK(h1 != NULL && h2 != NULL, "repeat: double dlopen succeeded");
    if (h1 != NULL && h2 != NULL) {
        CHECK(weft_dlclose(w, h1) == WEFT_OK, "repeat: first dlclose succeeded");
        CHECK(weft_dlsym(w, h2, "add") != NULL,
              "repeat: symbol still resolvable after one close");
        CHECK(weft_dlclose(w, h2) == WEFT_OK, "repeat: second dlclose succeeded");
        h1 = weft_dlopen(w, guest, RTLD_NOW);
        CHECK(h1 != NULL, "repeat: reopen after refcount zero succeeded");
        if (h1 != NULL) {
            void *p = weft_dlsym_with_signature(w, h1, "add", "iFii");
            CHECK(p != NULL && ((int (*)(int, int))p)(5, 6) == 11,
                  "repeat: reopened add(5,6) == 11");
            CHECK(weft_dlclose(w, h1) == WEFT_OK,
                  "repeat: reopened close succeeded");
        }
    }

    /* Multi-context handle isolation. */
    {
        weft_ctx *w2 = weft_load(NULL);
        CHECK(w2 != NULL, "repeat: second context load succeeded");
        if (w2 != NULL) {
            h1 = weft_dlopen(w, guest, RTLD_NOW);
            CHECK(h1 != NULL, "repeat: dlopen in first context succeeded");
            if (h1 != NULL) {
                CHECK(weft_dlsym(w2, h1, "add") == NULL,
                      "repeat: handle from w1 rejected for w2");
                check_consumed_error(w2, "repeat: w2 unknown handle sets error",
                                     NULL);
                CHECK(weft_dlsym(w, h1, "add") != NULL,
                      "repeat: same handle still valid in w1");
                CHECK(weft_dlclose(w, h1) == WEFT_OK,
                      "repeat: close handle in w1 succeeded");
            }
            CHECK(weft_unload(w2) == WEFT_OK,
                  "repeat: second context unload succeeded");
        }
    }

    CHECK(weft_unload(w) == WEFT_OK, "repeat: weft_unload succeeded");

    /* Stale context after unload must fail safely. */
    CHECK(weft_dlopen(w, guest, RTLD_NOW) == NULL,
          "unload: stale ctx dlopen returns NULL");
    check_consumed_error(w, "unload: stale ctx sets error", NULL);
    CHECK(weft_unload(w) != WEFT_OK, "unload: double unload returns error");

    CHECK(weft_unload(NULL) != WEFT_OK, "unload: NULL ctx returns error");
    check_consumed_error(NULL, "unload: NULL ctx sets error", NULL);

    /* Repeated load/unload cycles (also exercises ctx address reuse). */
    for (i = 0; i < 3; ++i) {
        char label[128];
        weft_ctx *loop_w = weft_load(NULL);
        snprintf(label, sizeof(label), "loop[%d]: weft_load succeeded", i);
        CHECK(loop_w != NULL, label);
        if (loop_w == NULL)
            continue;
        h1 = weft_dlopen(loop_w, guest, RTLD_NOW);
        snprintf(label, sizeof(label), "loop[%d]: dlopen succeeded", i);
        CHECK(h1 != NULL, label);
        if (h1 != NULL) {
            void *p = weft_dlsym_with_signature(loop_w, h1, "hello", "pFv");
            int ok = p != NULL &&
                     strcmp(((const char *(*)(void))p)(), "hello from x86_64") == 0;
            snprintf(label, sizeof(label), "loop[%d]: signature call succeeded", i);
            CHECK(ok, label);
            snprintf(label, sizeof(label), "loop[%d]: dlclose succeeded", i);
            CHECK(weft_dlclose(loop_w, h1) == WEFT_OK, label);
        }
        snprintf(label, sizeof(label), "loop[%d]: weft_unload succeeded", i);
        CHECK(weft_unload(loop_w) == WEFT_OK, label);
    }
}

int main(int argc, char **argv)
{
    const char *guest = (argc > 1) ? argv[1] : getenv("WEFT_GUEST_SO");

    if (guest == NULL || guest[0] == '\0') {
        fprintf(stderr, "usage: %s <guest.so>\n", argv[0]);
        return 2;
    }

    printf("public_loader_smoke: guest=%s\n", guest);
    run_basic_paths(guest);
    run_repeat_and_unload_paths(guest);

    printf("public_loader_smoke: %s (%d failure(s))\n",
           g_failures ? "FAIL" : "ALL PASS", g_failures);
    return g_failures ? 1 : 0;
}
