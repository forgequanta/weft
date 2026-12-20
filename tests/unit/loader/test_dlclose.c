/* Unit + real-engine integration tests for dlclose/RTLD_NODELETE/dlinfo
 * lifecycle (tasks 3.2/5.3).
 *
 * Integration tests dlopen build/libweft-engine.so, compile a tiny x86_64
 * guest .so with zig into a temp dir, and exercise real box64 dlopen/dlclose
 * under dynarec=0 and dynarec=1:
 *  - normal close runs guest atexit + destructor once, reload runs ctor again
 *    and is callable (JIT block cleanup/reload),
 *  - RTLD_NODELETE close keeps mapping/symbols alive and RTLD_NOLOAD succeeds
 *    repeatedly,
 *  - forged/double handle close errors, dlinfo LINKMAP + unsupported req,
 *  - NOLOAD on an unloaded library fails with dlerror.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <limits.h>
#include <link.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "loader/dl_api.h"
#include "weft.h"
#include "weft_engine.h"
#include "../../fixtures/mock_engine/mock_engine_test_helpers.h"

static const char g_dl_mock_engine_src[] =
    "#include \"weft.h\"\n"
    "#include \"weft_engine.h\"\n"
    "#include \"weft_engine_protocol.h\"\n"
    "#include <dlfcn.h>\n"
    "#include <stdatomic.h>\n"
    "#include <stdint.h>\n"
    "#include <string.h>\n"
    "static int g_tok_a, g_tok_b, g_tok_c, g_tok_u;\n"
    "static int g_refs[4];\n"
    "static int g_nodelete[4];\n"
    "static int g_gnuunique[4];\n"
    "static int g_fail[4];\n"
    "static int g_call_calls;\n"
    "static int g_fail_linkmap;\n"
    "static int g_find_owner_busy_count;\n"
    "static int g_find_owner_calls;\n"
    "_Atomic int g_dl_mock_call_calls;\n"
    "static int token_index(void *h) {\n"
    "    if (h == (void *)&g_tok_a) return 0;\n"
    "    if (h == (void *)&g_tok_b) return 1;\n"
    "    if (h == (void *)&g_tok_c) return 2;\n"
    "    if (h == (void *)&g_tok_u) return 3;\n"
    "    return -1;\n"
    "}\n"
    "static void *token_handle(int i) {\n"
    "    if (i == 0) return &g_tok_a;\n"
    "    if (i == 1) return &g_tok_b;\n"
    "    if (i == 2) return &g_tok_c;\n"
    "    return &g_tok_u;\n"
    "}\n"
    "static int path_index(const char *p) {\n"
    "    if (!p) return -1;\n"
    "    if (strstr(p, \"B.so\")) return 1;\n"
    "    if (strstr(p, \"C.so\")) return 2;\n"
    "    if (strstr(p, \"U.so\")) return 3;\n"
    "    return 0;\n"
    "}\n"
    "static int id_mapped(int i) {\n"
    "    if (i < 0 || i > 3) return 0;\n"
    "    if (g_refs[i] > 0 || g_nodelete[i] || g_gnuunique[i]) return 1;\n"
    "    if (i == 1 && (g_refs[0] > 0 || g_refs[2] > 0)) return 1;\n"
    "    return 0;\n"
    "}\n"
    "static void *entry_for(int id, const char *n) {\n"
    "    unsigned char c = (unsigned char)(n && n[0] ? n[0] : '?');\n"
    "    return (void *)(uintptr_t)(0x100000u + (unsigned)id * 0x10000u + c);\n"
    "}\n"
    "static int entry_owner_id(const void *e) {\n"
    "    uintptr_t v = (uintptr_t)e;\n"
    "    if (v < 0x100000u) return -1;\n"
    "    int id = (int)((v - 0x100000u) / 0x10000u);\n"
    "    return id >= 0 && id <= 3 ? id : -1;\n"
    "}\n"
    "int weft_engine_init(const weft_engine_config *cfg, weft_engine **out)\n"
    "{ (void)cfg; if (!out) return WEFT_ERR_INVALID; g_gnuunique[3] = 1; *out = (weft_engine *)&g_tok_c; return WEFT_OK; }\n"
    "void weft_engine_cleanup(weft_engine *e) { (void)e; }\n"
    "void *weft_engine_dlopen(weft_engine *e, const char *p, int mode)\n"
    "{\n"
    "    int i = path_index(p);\n"
    "    (void)e;\n"
    "    if (i < 0) return NULL;\n"
    "    g_refs[i]++;\n"
    "    if (mode & RTLD_NODELETE) g_nodelete[i] = 1;\n"
    "    return token_handle(i);\n"
    "}\n"
    "void *weft_engine_dlsym(weft_engine *e, void *h, const char *n)\n"
    "{\n"
    "    int i;\n"
    "    (void)e;\n"
    "    if (h == NULL) {\n"
    "        if (n && strstr(n, \"U\")) i = 3;\n"
    "        else if (n && strstr(n, \"B\")) i = 1;\n"
    "        else if (n && strstr(n, \"C\")) i = 2;\n"
    "        else i = 0;\n"
    "    } else i = token_index(h);\n"
    "    if (i < 0 || !id_mapped(i)) return NULL;\n"
    "    return entry_for(i, n);\n"
    "}\n"
    "int weft_engine_dlclose(weft_engine *e, void *h)\n"
    "{\n"
    "    int i = token_index(h);\n"
    "    (void)e;\n"
    "    if (i < 0) return WEFT_ERR_NOT_FOUND;\n"
    "    if (g_fail[i]) return WEFT_ERR_IO;\n"
    "    if (g_refs[i] <= 0) return WEFT_ERR_NOT_FOUND;\n"
    "    g_refs[i]--;\n"
    "    return WEFT_OK;\n"
    "}\n"
    "static int find_owner_ex(int id, void **out, uint32_t *flags) {\n"
    "    if (out) *out = NULL;\n"
    "    if (flags) *flags = 0;\n"
    "    g_find_owner_calls++;\n"
    "    if (g_find_owner_busy_count > 0) { g_find_owner_busy_count--; return WEFT_ERR_BUSY; }\n"
    "    if (id < 0 || id > 3 || !id_mapped(id)) return WEFT_ERR_NOT_FOUND;\n"
    "    if (id == 1) {\n"
    "        if (g_refs[1] > 0) { if (out) *out = &g_tok_b; return WEFT_OK; }\n"
    "        if (g_refs[0] > 0) { if (out) *out = &g_tok_a; return WEFT_OK; }\n"
    "        if (g_refs[2] > 0) { if (out) *out = &g_tok_c; return WEFT_OK; }\n"
    "        if (out) *out = &g_tok_b;\n"
    "        if (flags) *flags = WEFT_ENGINE_FIND_OWNER_RESULT_RETAINED;\n"
    "        return WEFT_OK;\n"
    "    }\n"
    "    if (g_refs[id] > 0) { if (out) *out = token_handle(id); return WEFT_OK; }\n"
    "    if (flags) *flags = WEFT_ENGINE_FIND_OWNER_RESULT_RETAINED;\n"
    "    return WEFT_OK;\n"
    "}\n"
    "int weft_engine_dlinfo(weft_engine *e, void *h, int req, void *arg)\n"
    "{\n"
    "    (void)e;\n"
    "    if (req == (int)WEFT_ENGINE_PROTOCOL_FIND_OWNER) {\n"
    "        weft_engine_find_owner_request *r = (weft_engine_find_owner_request *)arg;\n"
    "        void *owner = NULL; uint32_t flags = 0; int rc;\n"
    "        if (!r || !weft_engine_protocol_header_valid(&r->header, sizeof(*r))) return WEFT_ERR_INVALID;\n"
    "        rc = find_owner_ex(entry_owner_id(r->entry), &owner, &flags);\n"
    "        if (rc != WEFT_OK) return rc;\n"
    "        r->owner = owner; r->result_flags = flags;\n"
    "        return WEFT_OK;\n"
    "    }\n"
    "    if (req == RTLD_DI_LINKMAP) {\n"
    "        struct link_map **out = (struct link_map **)arg;\n"
    "        if (g_fail_linkmap) return WEFT_ERR_IO;\n"
    "        if (out) *out = NULL;\n"
    "        (void)h; return WEFT_OK;\n"
    "    }\n"
    "    (void)h; return WEFT_ERR_UNSUPPORTED;\n"
    "}\n"
    "const char *weft_engine_dlerror(weft_engine *e) { (void)e; return \"mock dlclose engine error\"; }\n"
    "int weft_engine_call(weft_engine *e, void *entry, weft_guest_regs *regs)\n"
    "{ (void)e; (void)entry; g_call_calls++; atomic_fetch_add(&g_dl_mock_call_calls, 1); if (regs) regs->rax = 123; return WEFT_OK; }\n"
    "void *weft_engine_make_callback_bridge(weft_engine *e, const void *he, const char *sig, uint32_t tok)\n"
    "{ (void)e; (void)he; (void)sig; (void)tok; return &g_tok_c; }\n"
    "int weft_engine_set_symbol_resolver(weft_engine *e, void *f, void *u)\n"
    "{ (void)e; (void)f; (void)u; return WEFT_OK; }\n"
    "int weft_engine_handle_signal(weft_engine *e, int s, siginfo_t *i, ucontext_t *u)\n"
    "{ (void)e; (void)s; (void)i; (void)u; return WEFT_SIGNAL_UNHANDLED; }\n"
    "int weft_engine_set_callback_dispatcher(weft_engine *e, weft_engine_callback_dispatch_fn f, void *u)\n"
    "{ (void)e; (void)f; (void)u; return WEFT_OK; }\n"
    "int weft_engine_invalidate_callback_bridge(weft_engine *e, const void *h, const char *s)\n"
    "{ (void)e; (void)h; (void)s; return WEFT_OK; }\n"
    "void *mock_handle_a(void) { return &g_tok_a; }\n"
    "void *mock_handle_b(void) { return &g_tok_b; }\n"
    "void *mock_handle_c(void) { return &g_tok_c; }\n"
    "void *mock_handle_u(void) { return &g_tok_u; }\n"
    "int mock_refs(void *h) { return g_refs[token_index(h)]; }\n"
    "void mock_set_fail(void *h, int f) { g_fail[token_index(h)] = f; }\n"
    "int mock_call_calls(void) { return g_call_calls; }\n"
    "void mock_set_fail_linkmap(int f) { g_fail_linkmap = f; }\n"
    "void mock_set_find_owner_busy_count(int c) { g_find_owner_busy_count = c; }\n"
    "int mock_find_owner_calls(void) { return g_find_owner_calls; }\n"
    "int mock_find_owner_busy_remaining(void) { return g_find_owner_busy_count; }\n"
    "void mock_reset(void) {\n"
    "    memset(g_refs, 0, sizeof(g_refs));\n"
    "    memset(g_nodelete, 0, sizeof(g_nodelete));\n"
    "    memset(g_gnuunique, 0, sizeof(g_gnuunique));\n"
    "    memset(g_fail, 0, sizeof(g_fail));\n"
    "    g_gnuunique[3] = 1;\n"
    "    g_call_calls = 0;\n"
    "    g_fail_linkmap = 0;\n"
    "    g_find_owner_busy_count = 0;\n"
    "    g_find_owner_calls = 0;\n"
    "    atomic_store(&g_dl_mock_call_calls, 0);\n"
    "}\n";

static void *g_dl_mock_lib;
static char g_dl_mock_dir[512];
static atomic_int *p_g_dl_mock_call_calls;
static void *(*mock_handle_a)(void);
static void *(*mock_handle_b)(void);
static void *(*mock_handle_c)(void);
static void *(*mock_handle_u)(void);
static int (*mock_refs)(void *);
static void (*mock_set_fail)(void *, int);
static void (*mock_set_fail_linkmap)(int);
static void (*mock_set_find_owner_busy_count)(int);
static int (*mock_find_owner_calls)(void);
static int (*mock_find_owner_busy_remaining)(void);
static void (*mock_reset)(void);

#define g_dl_mock_call_calls (*p_g_dl_mock_call_calls)

static int bind_dl_mock_controls(void)
{
    char path[1024];
    const char *dir = getenv("WEFT_DLCLOSE_DIR");
    if (!dir || !dir[0])
        return 0;
    snprintf(g_dl_mock_dir, sizeof(g_dl_mock_dir), "%s", dir);
    snprintf(path, sizeof(path), "%s/libweft-engine.so", dir);
    g_dl_mock_lib = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!g_dl_mock_lib)
        return 0;
    p_g_dl_mock_call_calls =
        (atomic_int *)dlsym(g_dl_mock_lib, "g_dl_mock_call_calls");
    mock_handle_a = (void *(*)(void))dlsym(g_dl_mock_lib, "mock_handle_a");
    mock_handle_b = (void *(*)(void))dlsym(g_dl_mock_lib, "mock_handle_b");
    mock_handle_c = (void *(*)(void))dlsym(g_dl_mock_lib, "mock_handle_c");
    mock_handle_u = (void *(*)(void))dlsym(g_dl_mock_lib, "mock_handle_u");
    mock_refs = (int (*)(void *))dlsym(g_dl_mock_lib, "mock_refs");
    mock_set_fail = (void (*)(void *, int))dlsym(g_dl_mock_lib,
                                                 "mock_set_fail");
    mock_set_fail_linkmap =
        (void (*)(int))dlsym(g_dl_mock_lib, "mock_set_fail_linkmap");
    mock_set_find_owner_busy_count =
        (void (*)(int))dlsym(g_dl_mock_lib,
                             "mock_set_find_owner_busy_count");
    mock_find_owner_calls =
        (int (*)(void))dlsym(g_dl_mock_lib, "mock_find_owner_calls");
    mock_find_owner_busy_remaining =
        (int (*)(void))dlsym(g_dl_mock_lib,
                             "mock_find_owner_busy_remaining");
    mock_reset = (void (*)(void))dlsym(g_dl_mock_lib, "mock_reset");
    return p_g_dl_mock_call_calls && mock_handle_a && mock_handle_b &&
           mock_handle_c && mock_handle_u && mock_refs && mock_set_fail &&
           mock_set_fail_linkmap && mock_set_find_owner_busy_count &&
           mock_find_owner_calls && mock_find_owner_busy_remaining &&
           mock_reset;
}

static int write_file(const char *path, const char *text);

static int bootstrap_dlclose_harness(void)
{
    char tmpdir[512], src[1024], so[1024], bin[1024];
    pid_t pid;
    int status = 0;

    if (!mock_make_tmpdir("weft_dlclose_harness", tmpdir, sizeof(tmpdir)))
        return 2;
    snprintf(src, sizeof(src), "%s/mock_dlclose_engine.c", tmpdir);
    snprintf(so, sizeof(so), "%s/libweft-engine.so", tmpdir);
    snprintf(bin, sizeof(bin), "%s/dlclose_test", tmpdir);
    if (write_file(src, g_dl_mock_engine_src) != 0 ||
        mock_compile_shared(src, so, "") != 0 ||
        mock_copy_file("/proc/self/exe", bin) != 0) {
        fprintf(stderr, "dlclose tests: failed to prepare mock engine dir\n");
        mock_remove_tree(tmpdir);
        return 2;
    }
    fflush(NULL);
    pid = fork();
    if (pid < 0) {
        mock_remove_tree(tmpdir);
        return 2;
    }
    if (pid == 0) {
        setenv("WEFT_DLCLOSE_DIR", tmpdir, 1);
        execl(bin, bin, (char *)NULL);
        _exit(127);
    }
    if (waitpid(pid, &status, 0) != pid) {
        mock_remove_tree(tmpdir);
        return 2;
    }
    mock_remove_tree(tmpdir);
    if (WIFEXITED(status))
        return WEXITSTATUS(status);
    if (WIFSIGNALED(status))
        return 128 + WTERMSIG(status);
    return 2;
}

static int g_pass = 0;
static int g_fail = 0;
static int g_skipped = 0;

#ifndef WEFT_TEST_SKIP_RETURN_CODE
#define WEFT_TEST_SKIP_RETURN_CODE 77
#endif

static int test_force_no_engine(void)
{
    const char *v = getenv("WEFT_FORCE_NO_ENGINE");
    return v != NULL && v[0] != '\0' && strcmp(v, "0") != 0;
}

static int test_force_no_zig(void)
{
    const char *v = getenv("WEFT_FORCE_NO_ZIG");
    return v != NULL && v[0] != '\0' && strcmp(v, "0") != 0;
}

static int test_zig_available(void)
{
    if (test_force_no_zig())
        return 0;
    return system("command -v zig >/dev/null 2>&1") == 0;
}

#define CHECK(cond)                                                        \
    do {                                                                   \
        if (cond) {                                                        \
            g_pass++;                                                      \
        } else {                                                           \
            g_fail++;                                                      \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__,        \
                    #cond);                                                \
        }                                                                  \
    } while (0)

#define CHECK_RC(expr, expected)                                           \
    do {                                                                   \
        int _rc = (expr);                                                  \
        if (_rc == (expected)) {                                           \
            g_pass++;                                                      \
        } else {                                                           \
            g_fail++;                                                      \
            fprintf(stderr, "FAIL %s:%d: %s = %d, expected %d\n",          \
                    __FILE__, __LINE__, #expr, _rc, (expected));           \
        }                                                                  \
    } while (0)

/* ---------------- mock engine loader lifecycle tests ---------------- */

static int dl_call_stub(void *stub)
{
    int (*fn)(int) = NULL;
    memcpy(&fn, &stub, sizeof(fn));
    return fn ? fn(7) : -999;
}

static uint64_t dl_mono_ms(void);

static weft_ctx *fresh_dl_mock_ctx(void)
{
    weft_ctx *w;

    mock_reset();
    w = weft_load(NULL);
    CHECK(w != NULL);
    return w;
}

static void close_dl_mock_ctx(weft_ctx *w)
{
    if (w != NULL)
        CHECK_RC(weft_unload(w), WEFT_OK);
}

static void test_dlclose_precise_stub_invalidation(void)
{
    weft_ctx *w = fresh_dl_mock_ctx();
    void *hA, *hB, *hA1, *hA2, *hC = NULL;
    void *stubA, *stubB, *globalA, *globalB;
    int before;

    if (w == NULL)
        return;

    /* Unrelated close and non-final close keep valid stubs usable. */
    hA = weft_dlopen(w, "/mock/A.so", RTLD_NOW);
    hB = weft_dlopen(w, "/mock/B.so", RTLD_NOW);
    CHECK(hA != NULL && hB != NULL && hA != hB);
    stubA = weft_dlsym_with_signature(w, hA, "symA", "iFi");
    stubB = weft_dlsym_with_signature(w, hB, "symB", "iFi");
    CHECK(stubA != NULL && stubB != NULL);
    CHECK(dl_call_stub(stubA) == 123);
    CHECK(dl_call_stub(stubB) == 123);

    CHECK_RC(weft_dlclose(w, hB), WEFT_OK);
    before = atomic_load(&g_dl_mock_call_calls);
    CHECK(dl_call_stub(stubA) == 123);
    CHECK(atomic_load(&g_dl_mock_call_calls) == before + 1);

    hA1 = weft_dlopen(w, "/mock/A.so", RTLD_NOW);
    hA2 = weft_dlopen(w, "/mock/A.so", RTLD_NOW);
    CHECK(hA1 != NULL && hA1 == hA2);
    stubA = weft_dlsym_with_signature(w, hA1, "symA", "iFi");
    CHECK(stubA != NULL);
    CHECK_RC(weft_dlclose(w, hA1), WEFT_OK);
    before = atomic_load(&g_dl_mock_call_calls);
    CHECK(dl_call_stub(stubA) == 123);
    CHECK(atomic_load(&g_dl_mock_call_calls) == before + 1);
    CHECK_RC(weft_dlclose(w, hA2), WEFT_OK);
    CHECK_RC(weft_dlclose(w, hA), WEFT_OK);
    /* Old stub after final close is caller UB and is not called. */
    close_dl_mock_ctx(w);

    /* Failed final close preserves handle, resolution visibility and both
     * explicit and global stubs; retry succeeds. */
    w = fresh_dl_mock_ctx();
    if (w == NULL)
        return;
    hA = weft_dlopen(w, "/mock/A.so", RTLD_NOW | RTLD_GLOBAL);
    CHECK(hA != NULL);
    stubA = weft_dlsym_with_signature(w, hA, "symA", "iFi");
    globalA = weft_dlsym_with_signature(w, RTLD_DEFAULT, "symA", "iFi");
    CHECK(stubA != NULL && globalA != NULL);
    mock_set_fail(hA, 1);
    CHECK(weft_dlclose(w, hA) != WEFT_OK);
    CHECK(mock_refs(hA) == 1);
    before = atomic_load(&g_dl_mock_call_calls);
    CHECK(dl_call_stub(stubA) == 123);
    CHECK(dl_call_stub(globalA) == 123);
    CHECK(atomic_load(&g_dl_mock_call_calls) == before + 2);
    CHECK(weft_dlsym(w, hA, "symA") != NULL);
    {
        void *again = weft_dlsym_with_signature(w, hA, "symA", "iFi");
        CHECK(again != NULL && dl_call_stub(again) == 123);
    }
    mock_set_fail(hA, 0);
    CHECK_RC(weft_dlclose(w, hA), WEFT_OK);
    CHECK(mock_refs(hA) == 0);
    close_dl_mock_ctx(w);

    /* Shared dependency: close explicit B while A still needs B; global B stub
     * remains valid and ownership migrates to A. */
    w = fresh_dl_mock_ctx();
    if (w == NULL)
        return;
    hB = weft_dlopen(w, "/mock/B.so", RTLD_NOW | RTLD_GLOBAL);
    hA = weft_dlopen(w, "/mock/A.so", RTLD_NOW);
    CHECK(hB != NULL && hA != NULL);
    globalB = weft_dlsym_with_signature(w, RTLD_DEFAULT, "symB", "iFi");
    CHECK(globalB != NULL && dl_call_stub(globalB) == 123);
    CHECK_RC(weft_dlclose(w, hB), WEFT_OK);
    before = atomic_load(&g_dl_mock_call_calls);
    CHECK(dl_call_stub(globalB) == 123);
    CHECK(atomic_load(&g_dl_mock_call_calls) == before + 1);
    CHECK_RC(weft_dlclose(w, hA), WEFT_OK);
    close_dl_mock_ctx(w);

    /* Multi-dependency migration chain A/C -> B. */
    w = fresh_dl_mock_ctx();
    if (w == NULL)
        return;
    hB = weft_dlopen(w, "/mock/B.so", RTLD_NOW | RTLD_GLOBAL);
    hA = weft_dlopen(w, "/mock/A.so", RTLD_NOW);
    hC = weft_dlopen(w, "/mock/C.so", RTLD_NOW);
    CHECK(hB != NULL && hA != NULL && hC != NULL);
    globalB = weft_dlsym_with_signature(w, RTLD_DEFAULT, "symB", "iFi");
    CHECK(globalB != NULL && dl_call_stub(globalB) == 123);
    CHECK_RC(weft_dlclose(w, hB), WEFT_OK);
    CHECK(dl_call_stub(globalB) == 123);
    CHECK_RC(weft_dlclose(w, hA), WEFT_OK);
    CHECK(dl_call_stub(globalB) == 123);
    CHECK_RC(weft_dlclose(w, hC), WEFT_OK);
    close_dl_mock_ctx(w);

    /* RTLD_NODELETE retained mapping (including RTLD_NOLOAD reopen without
     * NODELETE flag) keeps global stub usable and can create new global stubs. */
    w = fresh_dl_mock_ctx();
    if (w == NULL)
        return;
    hB = weft_dlopen(w, "/mock/B.so", RTLD_NOW | RTLD_NODELETE | RTLD_GLOBAL);
    CHECK(hB != NULL);
    globalB = weft_dlsym_with_signature(w, RTLD_DEFAULT, "symB", "iFi");
    CHECK(globalB != NULL && dl_call_stub(globalB) == 123);
    CHECK_RC(weft_dlclose(w, hB), WEFT_OK);
    CHECK(dl_call_stub(globalB) == 123);
    {
        void *g_after =
            weft_dlsym_with_signature(w, RTLD_DEFAULT, "symB", "iFi");
        CHECK(g_after != NULL && dl_call_stub(g_after) == 123);
    }
    hB = weft_dlopen(w, "/mock/B.so", RTLD_NOW | RTLD_NOLOAD);
    CHECK(hB != NULL);
    CHECK_RC(weft_dlclose(w, hB), WEFT_OK);
    CHECK(dl_call_stub(globalB) == 123);
    close_dl_mock_ctx(w);

    /* GNU_UNIQUE retained mapping (ownerless + RETAINED) keeps global stub. */
    w = fresh_dl_mock_ctx();
    if (w == NULL)
        return;
    {
        void *hU = weft_dlopen(w, "/mock/U.so", RTLD_NOW | RTLD_GLOBAL);
        CHECK(hU != NULL);
        void *globalU =
            weft_dlsym_with_signature(w, RTLD_DEFAULT, "symU", "iFi");
        CHECK(globalU != NULL && dl_call_stub(globalU) == 123);
        CHECK_RC(weft_dlclose(w, hU), WEFT_OK);
        CHECK(mock_refs(mock_handle_u()) == 0);
        CHECK(dl_call_stub(globalU) == 123);
        {
            void *g2 =
                weft_dlsym_with_signature(w, RTLD_DEFAULT, "symU", "iFi");
            CHECK(g2 != NULL && dl_call_stub(g2) == 123);
        }
    }
    close_dl_mock_ctx(w);

    /* find_owner BUSY >1 is re-queried within the same close (two BUSY
     * results then NOT_FOUND), invalidating the old entry discovered from a
     * fresh mock state (no stale NODELETE retention). */
    w = fresh_dl_mock_ctx();
    if (w == NULL)
        return;
    hB = weft_dlopen(w, "/mock/B.so", RTLD_NOW | RTLD_GLOBAL);
    CHECK(hB != NULL);
    globalB = weft_dlsym_with_signature(w, RTLD_DEFAULT, "symB", "iFi");
    CHECK(globalB != NULL && dl_call_stub(globalB) == 123);
    before = mock_find_owner_calls();
    mock_set_find_owner_busy_count(2);
    CHECK_RC(weft_dlclose(w, hB), WEFT_OK);
    CHECK(mock_refs(hB) == 0);
    CHECK(mock_find_owner_calls() == before + 3);
    CHECK(mock_find_owner_busy_remaining() == 0);
    /* Consume freed closure storage through unrelated explicit stubs so the
     * fresh post-close stub cannot reuse the old stub address unless the old
     * record was left cached. */
    {
        void *churn[16];
        void *h_churn = weft_dlopen(w, "/mock/A.so", RTLD_NOW);
        CHECK(h_churn != NULL);
        for (int i = 0; i < 16; i++) {
            char sname[32];
            snprintf(sname, sizeof(sname), "churn_sym_%d", i);
            churn[i] = weft_dlsym_with_signature(w, h_churn, sname, "iFi");
            CHECK(churn[i] != NULL);
        }
        hB = weft_dlopen(w, "/mock/B.so", RTLD_NOW | RTLD_GLOBAL);
        CHECK(hB != NULL);
        void *globalB2 =
            weft_dlsym_with_signature(w, RTLD_DEFAULT, "symB", "iFi");
        CHECK(globalB2 != NULL && dl_call_stub(globalB2) == 123);
        CHECK(globalB2 != globalB);
        CHECK_RC(weft_dlclose(w, hB), WEFT_OK);
        CHECK_RC(weft_dlclose(w, h_churn), WEFT_OK);
        (void)churn;
    }
    close_dl_mock_ctx(w);

    /* find_owner BUSY >4: close stays bounded, leaves the unresolved entry in
     * the deferred queue, and a later close revisits it (two entry queries for
     * the reopened own entry plus the retained deferred entry). */
    w = fresh_dl_mock_ctx();
    if (w == NULL)
        return;
    hB = weft_dlopen(w, "/mock/B.so", RTLD_NOW | RTLD_GLOBAL);
    CHECK(hB != NULL);
    globalB = weft_dlsym_with_signature(w, RTLD_DEFAULT, "symB", "iFi");
    CHECK(globalB != NULL && dl_call_stub(globalB) == 123);
    before = mock_find_owner_calls();
    mock_set_find_owner_busy_count(6);
    {
        uint64_t t0 = dl_mono_ms();
        CHECK_RC(weft_dlclose(w, hB), WEFT_OK);
        CHECK(dl_mono_ms() - t0 < 1000);
    }
    CHECK(mock_refs(hB) == 0);
    CHECK(mock_find_owner_calls() == before + 4);
    CHECK(mock_find_owner_busy_remaining() == 2);
    mock_set_find_owner_busy_count(0);
    hB = weft_dlopen(w, "/mock/B.so", RTLD_NOW | RTLD_GLOBAL);
    CHECK(hB != NULL);
    {
        void *reopened =
            weft_dlsym_with_signature(w, RTLD_DEFAULT, "symB", "iFi");
        CHECK(reopened != NULL && dl_call_stub(reopened) == 123);
    }
    before = mock_find_owner_calls();
    CHECK_RC(weft_dlclose(w, hB), WEFT_OK);
    CHECK(mock_find_owner_calls() == before + 2);
    close_dl_mock_ctx(w);

    /* IFUNC fixup failure rolls back through ordinary engine dlclose without
     * disturbing existing unrelated handle/stub state; a retry succeeds. */
    w = fresh_dl_mock_ctx();
    if (w == NULL)
        return;
    hC = weft_dlopen(w, "/mock/C.so", RTLD_NOW);
    CHECK(hC != NULL);
    {
        void *stubC = weft_dlsym_with_signature(w, hC, "symC", "iFi");
        CHECK(stubC != NULL && dl_call_stub(stubC) == 123);
    }
    mock_set_fail_linkmap(1);
    hA = weft_dlopen(w, "/mock/A.so", RTLD_NOW);
    mock_set_fail_linkmap(0);
    CHECK(hA == NULL);
    CHECK(mock_refs(mock_handle_a()) == 0);
    CHECK(dl_call_stub(weft_dlsym_with_signature(w, hC, "symC", "iFi")) == 123);
    hA = weft_dlopen(w, "/mock/A.so", RTLD_NOW);
    CHECK(hA != NULL);
    CHECK_RC(weft_dlclose(w, hA), WEFT_OK);
    CHECK_RC(weft_dlclose(w, hC), WEFT_OK);
    close_dl_mock_ctx(w);
}

/* ---------------- legal unload/reload and dl_api ops pin ---------------- */

static uint64_t dl_mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static void dl_sleep_ms(int ms)
{
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}

static int dl_run_child_probe(const char *name, int (*fn)(void))
{
    pid_t pid = fork();
    int status = 0;
    uint64_t deadline;
    int timed_out = 0;

    if (pid < 0) {
        fprintf(stderr, "FAIL child probe %s: fork failed\n", name);
        return 0;
    }
    if (pid == 0) {
        int rc;
        (void)setpgid(0, 0);
        alarm(20);
        rc = fn();
        _exit(rc);
    }
    (void)setpgid(pid, pid);
    deadline = dl_mono_ms() + 15000;
    for (;;) {
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid)
            break;
        if (r < 0) {
            fprintf(stderr, "FAIL child probe %s: waitpid failed\n", name);
            return 0;
        }
        if (dl_mono_ms() >= deadline) {
            timed_out = 1;
            (void)kill(-pid, SIGKILL);
            (void)kill(pid, SIGKILL);
            (void)waitpid(pid, &status, 0);
            break;
        }
        dl_sleep_ms(1);
    }
    (void)kill(-pid, SIGKILL);
    if (timed_out) {
        fprintf(stderr, "FAIL child probe %s: timed out\n", name);
        return 0;
    }
    if (WIFEXITED(status)) {
        if (WEXITSTATUS(status) != 0) {
            fprintf(stderr, "FAIL child probe %s: exit=%d\n", name,
                    WEXITSTATUS(status));
            return 0;
        }
        return 1;
    }
    if (WIFSIGNALED(status))
        fprintf(stderr, "FAIL child probe %s: signal=%d\n", name,
                WTERMSIG(status));
    else
        fprintf(stderr, "FAIL child probe %s: abnormal status=%d\n", name,
                status);
    return 0;
}

/* Legal unload/reload with live stubs: stubs work while the context is
 * valid; after final unload old stub pointers are caller UB and are not
 * invoked. Reload initializes a fresh context. */
static int unload_live_stub_child(void)
{
    weft_ctx *w = weft_load(NULL);
    void *h;
    void *stub;

    if (w == NULL)
        return 10;
    h = weft_dlopen(w, "/mock/A.so", RTLD_NOW);
    if (h == NULL) {
        weft_unload(w);
        return 11;
    }
    stub = weft_dlsym_with_signature(w, h, "live_sym", "iFi");
    if (stub == NULL) {
        weft_unload(w);
        return 12;
    }
    if (dl_call_stub(stub) != 123) {
        weft_unload(w);
        return 13;
    }
    if (weft_unload(w) != WEFT_OK)
        return 14;
    w = weft_load(NULL);
    if (w == NULL)
        return 15;
    h = weft_dlopen(w, "/mock/A.so", RTLD_NOW);
    if (h == NULL) {
        weft_unload(w);
        return 16;
    }
    if (weft_unload(w) != WEFT_OK)
        return 17;
    return 0;
}

/* LIF-17: direct dl_api ops lifecycle, independent from signature ops. */
#define DL_PIN_MAGIC 0x51A7C0DE

typedef struct dl_pin_user {
    int magic;
    int pad[7];
} dl_pin_user;

static atomic_int g_dl_pin_entered;
static atomic_int g_dl_pin_freed;
static atomic_int g_dl_pin_ok;

static void dl_pin_hook_common(void *user)
{
    dl_pin_user *u = (dl_pin_user *)user;
    uint64_t deadline;

    atomic_store_explicit(&g_dl_pin_entered, 1, memory_order_release);
    deadline = dl_mono_ms() + 200;
    while (!atomic_load_explicit(&g_dl_pin_freed, memory_order_acquire) &&
           dl_mono_ms() < deadline)
        dl_sleep_ms(1);
    if (u != NULL && u->magic == DL_PIN_MAGIC)
        atomic_store_explicit(&g_dl_pin_ok, 1, memory_order_release);
}

static int dl_pin_dlsym_hook(const weft_ctx *ctx, void *handle,
                             const char *symbol, void **out, void *user)
{
    (void)ctx;
    (void)handle;
    (void)symbol;
    if (out)
        *out = NULL;
    dl_pin_hook_common(user);
    return WEFT_ERR_NOT_FOUND;
}

static int dl_pin_dlinfo_hook(const weft_ctx *ctx, void *handle, int request,
                              void *arg, void *user)
{
    (void)ctx;
    (void)handle;
    (void)request;
    (void)arg;
    dl_pin_hook_common(user);
    return WEFT_OK;
}

typedef struct dl_pin_clear_arg {
    dl_pin_user *u;
} dl_pin_clear_arg;

static void *dl_pin_clear_thread(void *opaque)
{
    dl_pin_clear_arg *a = (dl_pin_clear_arg *)opaque;
    size_t i;

    while (!atomic_load_explicit(&g_dl_pin_entered, memory_order_acquire))
        dl_sleep_ms(1);
    /* clear_ops/error_destroy quiesce in-flight hooks that already copied ops
     * before returning, so the caller may safely release ops.user after these
     * calls return. A blocking implementation is handled by the hook's bounded
     * 200ms wait above. */
    (void)weft_dlapi_clear_ops(NULL);
    weft_dlapi_error_destroy(NULL);
    memset(a->u, 0, sizeof(*a->u));
    free(a->u);
    for (i = 16; i <= 256; i += 16) {
        void *p = malloc(i);
        if (p != NULL)
            memset(p, 0x41, i);
    }
    atomic_store_explicit(&g_dl_pin_freed, 1, memory_order_release);
    return NULL;
}

static int dl_api_ops_pin_child(void)
{
    int mode;

    for (mode = 0; mode < 2; mode++) {
        dl_pin_user *u = (dl_pin_user *)calloc(1, sizeof(*u));
        weft_dlapi_ops ops;
        dl_pin_clear_arg ca;
        pthread_t th;
        void *handle = (void *)(uintptr_t)(0x12340 + mode);

        if (u == NULL)
            return 20;
        u->magic = DL_PIN_MAGIC;
        memset(&ops, 0, sizeof(ops));
        if (mode == 0)
            ops.dlsym = (weft_dlapi_dlsym_fn)dl_pin_dlsym_hook;
        else
            ops.dlinfo = dl_pin_dlinfo_hook;
        ops.user = u;
        if (weft_dlapi_set_ops(NULL, &ops) != WEFT_OK) {
            free(u);
            return 21;
        }
        if (weft_dlapi_register_handle(NULL, handle) != WEFT_OK) {
            free(u);
            return 22;
        }
        atomic_store(&g_dl_pin_entered, 0);
        atomic_store(&g_dl_pin_freed, 0);
        atomic_store(&g_dl_pin_ok, 0);
        ca.u = u;
        if (pthread_create(&th, NULL, dl_pin_clear_thread, &ca) != 0) {
            free(u);
            return 23;
        }
        if (mode == 0) {
            (void)weft_dlapi_dlsym(NULL, handle, "pinned_sym");
        } else {
            void *lm = NULL;
            (void)weft_dlapi_dlinfo(NULL, handle, RTLD_DI_LINKMAP, &lm);
        }
        pthread_join(th, NULL);
        if (atomic_load(&g_dl_pin_ok) != 1) {
            fprintf(stderr,
                    "FAIL dl_api_ops_pin: ops.user freed/changed while %s "
                    "hook in flight\n",
                    mode == 0 ? "dlsym" : "dlinfo");
            return 24;
        }
        weft_dlapi_error_destroy(NULL);
    }
    /* Regression: a configured node with only one hook must release the
     * active_ops pin taken by copy_ops when the missing hook path returns;
     * otherwise clear_ops/error_destroy would block forever. */
    {
        weft_dlapi_ops ops;
        void *hp = (void *)(uintptr_t)0x12399;
        void *lm = NULL;
        weft_dlapi_set_ops(NULL, NULL);
        weft_dlapi_error_destroy(NULL);
        memset(&ops, 0, sizeof(ops));
        ops.dlinfo = dl_pin_dlinfo_hook;
        ops.user = (void *)(uintptr_t)0x1;
        if (weft_dlapi_set_ops(NULL, &ops) != WEFT_OK ||
            weft_dlapi_register_handle(NULL, hp) != WEFT_OK)
            return 25;
        if (weft_dlapi_dlsym(NULL, hp, "missing_hook") != NULL)
            return 26;
        if (weft_dlapi_clear_ops(NULL) != WEFT_OK)
            return 27;
        weft_dlapi_error_destroy(NULL);

        memset(&ops, 0, sizeof(ops));
        ops.dlsym = (weft_dlapi_dlsym_fn)dl_pin_dlsym_hook;
        ops.user = (void *)(uintptr_t)0x2;
        if (weft_dlapi_set_ops(NULL, &ops) != WEFT_OK ||
            weft_dlapi_register_handle(NULL, hp) != WEFT_OK)
            return 28;
        if (weft_dlapi_dlinfo(NULL, hp, RTLD_DI_LINKMAP, &lm) == WEFT_OK)
            return 29;
        if (weft_dlapi_clear_ops(NULL) != WEFT_OK)
            return 30;
        weft_dlapi_error_destroy(NULL);
    }
    return 0;
}

static void test_legal_unload_and_dl_api_ops_pin(void)
{
    CHECK(dl_run_child_probe("unload_live_stub", unload_live_stub_child));
    CHECK(dl_run_child_probe("dl_api_ops_pin", dl_api_ops_pin_child));
}

/* ---------------- real engine integration ---------------- */

typedef int (*eng_init_fn)(const weft_engine_config *, weft_engine **);
typedef void (*eng_cleanup_fn)(weft_engine *);
typedef void *(*eng_dlopen_fn)(weft_engine *, const char *, int);
typedef void *(*eng_dlsym_fn)(weft_engine *, void *, const char *);
typedef int (*eng_dlclose_fn)(weft_engine *, void *);
typedef int (*eng_dlinfo_fn)(weft_engine *, void *, int, void *);
typedef const char *(*eng_dlerror_fn)(weft_engine *);
typedef int (*eng_call_fn)(weft_engine *, void *, weft_guest_regs *);

typedef struct engine_api {
    void *lib;
    eng_init_fn init;
    eng_cleanup_fn cleanup;
    eng_dlopen_fn dlopen;
    eng_dlsym_fn dlsym;
    eng_dlclose_fn dlclose;
    eng_dlinfo_fn dlinfo;
    eng_dlerror_fn dlerror;
    eng_call_fn call;
} engine_api;

static void *open_engine_lib(void)
{
    const char *envp = getenv("WEFT_ENGINE_PATH");
    const char *cands[5];
    int n = 0;
    void *lib = NULL;
    if (envp && envp[0])
        cands[n++] = envp;
    cands[n++] = "./libweft-engine.so";
    cands[n++] = "build/libweft-engine.so";
    cands[n++] = "libweft-engine.so";
    cands[n] = NULL;
    for (int i = 0; cands[i]; ++i) {
        lib = dlopen(cands[i], RTLD_NOW | RTLD_LOCAL);
        if (lib)
            break;
    }
    return lib;
}

static int load_engine_api(void *lib, engine_api *api)
{
    memset(api, 0, sizeof(*api));
    api->lib = lib;
    api->init = (eng_init_fn)dlsym(lib, "weft_engine_init");
    api->cleanup = (eng_cleanup_fn)dlsym(lib, "weft_engine_cleanup");
    api->dlopen = (eng_dlopen_fn)dlsym(lib, "weft_engine_dlopen");
    api->dlsym = (eng_dlsym_fn)dlsym(lib, "weft_engine_dlsym");
    api->dlclose = (eng_dlclose_fn)dlsym(lib, "weft_engine_dlclose");
    api->dlinfo = (eng_dlinfo_fn)dlsym(lib, "weft_engine_dlinfo");
    api->dlerror = (eng_dlerror_fn)dlsym(lib, "weft_engine_dlerror");
    api->call = (eng_call_fn)dlsym(lib, "weft_engine_call");
    return api->init && api->cleanup && api->dlopen && api->dlsym &&
           api->dlclose && api->dlinfo && api->dlerror && api->call;
}

static const char *const g_guest_src =
    "#define _GNU_SOURCE\n"
    "#include <fcntl.h>\n"
    "#include <stdlib.h>\n"
    "#include <unistd.h>\n"
    "static void mark(char c) {\n"
    "  const char *p = getenv(\"WEFT_DLCLOSE_MARKER\");\n"
    "  if (!p) return;\n"
    "  int fd = open(p, O_WRONLY | O_CREAT | O_APPEND, 0644);\n"
    "  if (fd >= 0) { ssize_t r = write(fd, &c, 1); (void)r; close(fd); }\n"
    "}\n"
    "extern int __cxa_atexit(void (*)(void *), void *, void *);\n"
    "static void atexit_cb(void *arg) { (void)arg; mark('X'); }\n"
    "__attribute__((constructor)) static void ctor(void) {\n"
    "  mark('C');\n"
    "  __cxa_atexit(atexit_cb, NULL, (void *)&atexit_cb);\n"
    "}\n"
    "__attribute__((destructor)) static void dtor(void) { mark('D'); }\n"
    "int guest_value(void) { return 42; }\n";

static int write_file(const char *path, const char *text)
{
    FILE *fp = fopen(path, "w");
    if (!fp)
        return -1;
    fputs(text, fp);
    fclose(fp);
    return 0;
}

static int read_marker(const char *path, char *buf, size_t cap)
{
    FILE *fp = fopen(path, "r");
    size_t n;
    if (!fp) {
        if (cap)
            buf[0] = '\0';
        return 0;
    }
    n = fread(buf, 1, cap - 1, fp);
    fclose(fp);
    buf[n] = '\0';
    return (int)n;
}

static int call_guest_value(const engine_api *api, weft_engine *e, void *fn,
                            int *out)
{
    weft_guest_regs r;
    memset(&r, 0, sizeof(r));
    r.rflags = 0x202;
    int rc = api->call(e, fn, &r);
    if (rc != WEFT_OK)
        return rc;
    *out = (int)r.rax;
    return WEFT_OK;
}

static void integration_engine_checks(const engine_api *api,
                                      const char *guest_so,
                                      const char *marker_path, int dynarec)
{
    weft_engine_config cfg;
    weft_engine *e = NULL;
    char buf[256];
    int rc, value = 0;
    struct link_map *lm = NULL;
    int dummy = 0;

    memset(&cfg, 0, sizeof(cfg));
    cfg.struct_size = sizeof(cfg);
    cfg.abi_version = WEFT_ABI_VERSION;
    cfg.dynarec = dynarec;
    cfg.exit_policy = WEFT_EXIT_LINUX;
    rc = api->init(&cfg, &e);
    CHECK(rc == WEFT_OK && e != NULL);
    if (rc != WEFT_OK || !e)
        return;

    unlink(marker_path);
    setenv("WEFT_DLCLOSE_MARKER", marker_path, 1);

    /* NOLOAD on a not-yet-loaded library fails with dlerror. */
    {
        void *h0 = api->dlopen(e, guest_so, RTLD_NOW | RTLD_NOLOAD);
        CHECK(h0 == NULL);
        const char *err = api->dlerror(e);
        CHECK(err != NULL && err[0] != '\0');
    }

    /* Normal open -> dlinfo -> JIT call -> close unloads (fini/atexit). */
    void *h = api->dlopen(e, guest_so, RTLD_NOW);
    CHECK(h != NULL);
    if (!h) {
        fprintf(stderr, "  dlopen failed: %s\n", api->dlerror(e));
        api->cleanup(e);
        return;
    }
    void *fn = api->dlsym(e, h, "guest_value");
    CHECK(fn != NULL);
    CHECK(call_guest_value(api, e, fn, &value) == WEFT_OK && value == 42);
    read_marker(marker_path, buf, sizeof(buf));
    CHECK(strcmp(buf, "C") == 0);

    lm = NULL;
    rc = api->dlinfo(e, h, RTLD_DI_LINKMAP, &lm);
    CHECK(rc == WEFT_OK && lm != NULL);
    if (rc == WEFT_OK && lm)
        CHECK(lm->l_name != NULL && lm->l_name[0] != '\0');
    CHECK(api->dlinfo(e, h, RTLD_DI_SERINFO, &dummy) ==
          WEFT_ERR_UNSUPPORTED);
    CHECK(api->dlinfo(e, h, 0x7fff, &dummy) == WEFT_ERR_UNSUPPORTED);
    CHECK(api->dlinfo(e, (void *)(uintptr_t)0x12345, RTLD_DI_LINKMAP,
                      &lm) != WEFT_OK);

    rc = api->dlclose(e, h);
    CHECK(rc == WEFT_OK);
    read_marker(marker_path, buf, sizeof(buf));
    CHECK(strcmp(buf, "CXD") == 0);
    CHECK(api->dlclose(e, h) != WEFT_OK);
    CHECK(api->dlclose(e, (void *)(uintptr_t)0x12345) != WEFT_OK);

    /* Reload after unload: ctor runs again, symbol callable (JIT cleanup). */
    h = api->dlopen(e, guest_so, RTLD_NOW);
    CHECK(h != NULL);
    if (h) {
        fn = api->dlsym(e, h, "guest_value");
        CHECK(fn != NULL);
        CHECK(call_guest_value(api, e, fn, &value) == WEFT_OK && value == 42);
        read_marker(marker_path, buf, sizeof(buf));
        CHECK(strcmp(buf, "CXDC") == 0);
        CHECK(api->dlclose(e, h) == WEFT_OK);
        read_marker(marker_path, buf, sizeof(buf));
        CHECK(strcmp(buf, "CXDCXD") == 0);
    }

    /* Multiple handles: one close keeps it loaded; final close runs fini. */
    unlink(marker_path);
    {
        void *hr1 = api->dlopen(e, guest_so, RTLD_NOW);
        void *hr2 = api->dlopen(e, guest_so, RTLD_NOW);
        CHECK(hr1 != NULL && hr2 != NULL);
        if (hr1 && hr2) {
            fn = api->dlsym(e, hr1, "guest_value");
            CHECK(fn != NULL);
            CHECK(call_guest_value(api, e, fn, &value) == WEFT_OK &&
                  value == 42);
            CHECK(api->dlclose(e, hr1) == WEFT_OK);
            read_marker(marker_path, buf, sizeof(buf));
            CHECK(strcmp(buf, "C") == 0);
            fn = api->dlsym(e, hr2, "guest_value");
            CHECK(fn != NULL);
            CHECK(call_guest_value(api, e, fn, &value) == WEFT_OK &&
                  value == 42);
            CHECK(api->dlclose(e, hr2) == WEFT_OK);
            read_marker(marker_path, buf, sizeof(buf));
            CHECK(strcmp(buf, "CXD") == 0);
        }
    }

    /* RTLD_NODELETE: close keeps mapped, NOLOAD finds it repeatedly. */
    unlink(marker_path);
    h = api->dlopen(e, guest_so, RTLD_NOW | RTLD_NODELETE);
    CHECK(h != NULL);
    if (h) {
        fn = api->dlsym(e, h, "guest_value");
        CHECK(fn != NULL);
        CHECK(call_guest_value(api, e, fn, &value) == WEFT_OK && value == 42);
        CHECK(api->dlclose(e, h) == WEFT_OK);
        read_marker(marker_path, buf, sizeof(buf));
        CHECK(strcmp(buf, "C") == 0);
        void *h2 = api->dlopen(e, guest_so, RTLD_NOW | RTLD_NOLOAD);
        CHECK(h2 != NULL);
        if (h2) {
            fn = api->dlsym(e, h2, "guest_value");
            CHECK(fn != NULL);
            CHECK(call_guest_value(api, e, fn, &value) == WEFT_OK &&
                  value == 42);
            CHECK(api->dlclose(e, h2) == WEFT_OK);
            read_marker(marker_path, buf, sizeof(buf));
            CHECK(strcmp(buf, "C") == 0);
            void *h3 = api->dlopen(e, guest_so, RTLD_NOW | RTLD_NOLOAD);
            CHECK(h3 != NULL);
            if (h3) {
                fn = api->dlsym(e, h3, "guest_value");
                CHECK(fn != NULL);
                CHECK(api->dlclose(e, h3) == WEFT_OK);
            }
        }
    }

    api->cleanup(e);
}

static void test_real_engine_integration(void)
{
    void *lib = NULL;
    engine_api api;
    char dir[PATH_MAX];
    const char *tmp_base = getenv("TMPDIR");
    char src_path[512], so_path[512], marker_path[512];
    char cmd[2048];
    int missing = 0;

    if (test_force_no_engine()) {
        printf("[SKIP] dlclose.engine: WEFT_FORCE_NO_ENGINE is set; engine "
               "integration not run\n");
        missing = 1;
    } else {
        lib = open_engine_lib();
        if (!lib) {
            printf("[SKIP] dlclose.engine: libweft-engine.so not available "
                   "(%s)\n", dlerror());
            missing = 1;
        }
    }
    if (!test_zig_available()) {
        printf("[SKIP] dlclose.engine: zig not available (set "
               "WEFT_FORCE_NO_ZIG to force)\n");
        missing = 1;
    }
    if (missing) {
        g_skipped++;
        if (lib)
            dlclose(lib);
        return;
    }
    if (!load_engine_api(lib, &api)) {
        fprintf(stderr, "FAIL dlclose.engine: missing engine API symbols\n");
        g_fail++;
        dlclose(lib);
        return;
    }
    if (tmp_base == NULL || tmp_base[0] == '\0')
        tmp_base = "/tmp";
    if (snprintf(dir, sizeof(dir), "%s/weft_dlclose_XXXXXX", tmp_base) >=
            (int)sizeof(dir) ||
        !mkdtemp(dir)) {
        fprintf(stderr, "FAIL dlclose.engine: mkdtemp failed under %s: %s\n",
                tmp_base, strerror(errno));
        g_fail++;
        dlclose(lib);
        return;
    }
    snprintf(src_path, sizeof(src_path), "%s/dlclose_guest.c", dir);
    snprintf(so_path, sizeof(so_path), "%s/libdlclose_guest.so", dir);
    snprintf(marker_path, sizeof(marker_path), "%s/marker", dir);
    if (write_file(src_path, g_guest_src) != 0) {
        fprintf(stderr, "FAIL dlclose.engine: write guest source failed\n");
        g_fail++;
        rmdir(dir);
        dlclose(lib);
        return;
    }
    snprintf(cmd, sizeof(cmd),
             "zig cc -target x86_64-linux-gnu -shared -fPIC -O2 -o '%s' '%s'",
             so_path, src_path);
    if (system(cmd) != 0) {
        fprintf(stderr, "FAIL dlclose.engine: zig guest compile failed\n");
        g_fail++;
        unlink(src_path);
        rmdir(dir);
        dlclose(lib);
        return;
    }

    integration_engine_checks(&api, so_path, marker_path, 0);
    integration_engine_checks(&api, so_path, marker_path, 1);

    unlink(marker_path);
    unlink(so_path);
    unlink(src_path);
    rmdir(dir);
    dlclose(lib);
}

int main(void)
{
    const char *dlclose_dir = getenv("WEFT_DLCLOSE_DIR");

    if (!dlclose_dir || !dlclose_dir[0])
        return bootstrap_dlclose_harness();
    if (!bind_dl_mock_controls()) {
        fprintf(stderr, "dlclose tests: cannot bind mock engine controls\n");
        return 2;
    }

    test_dlclose_precise_stub_invalidation();
    test_legal_unload_and_dl_api_ops_pin();
    test_real_engine_integration();

    if (g_fail != 0) {
        fprintf(stderr, "dlclose tests: %d passed, %d failed, %d skipped\n",
                g_pass, g_fail, g_skipped);
        return 1;
    }
    printf("dlclose tests: %d passed, %d failed, %d skipped\n", g_pass,
           g_fail, g_skipped);
    return g_skipped > 0 ? WEFT_TEST_SKIP_RETURN_CODE : 0;
}
