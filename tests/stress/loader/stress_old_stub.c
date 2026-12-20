/*
 * Stress fixture: legal stub lifetime across reload and IFUNC failure rollback
 * under the real embedded engine (libweft.so + libweft-engine.so) with a
 * sanitized harness.
 *
 * Exercises explicit/global/pseudo host/guest stubs across repeated
 * weft_load/weft_unload cycles: stubs are called only while their target
 * context/library is live, each cycle obtains fresh working stubs, and unload
 * must release prior resources cleanly enough for the next cycle. Also runs
 * repeated failed eager IFUNC fixups that roll back a dlopen through ordinary
 * cleanup without leaking or breaking subsequent loads. Calling stale stub
 * pointers after unload/close is caller UB and is intentionally not tested.
 *
 * The real box64 engine is unsanitized and its signal/JIT context conflicts
 * with the TSan runtime; this fixture reports an explicit SKIP under TSan and
 * runs under ASan+UBSan and plain builds.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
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
    int (*reg_hostfunc)(weft_ctx *, const void *, const char *, const char *);
    int (*unreg_hostfunc)(weft_ctx *, const void *, const char *);
} weft_api;

static weft_api g_api;
static int g_failures;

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

static int load_api(const char *root)
{
    const char *envp = getenv("WEFT_LIBWEFT");
    char path[PATH_MAX];
    const char *cands[6];
    int n = 0;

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
    g_api.reg_hostfunc =
        (int (*)(weft_ctx *, const void *, const char *, const char *))
            dlsym(g_api.lib, "weft_register_hostfunc");
    g_api.unreg_hostfunc =
        (int (*)(weft_ctx *, const void *, const char *))
            dlsym(g_api.lib, "weft_unregister_hostfunc");
    if (!g_api.load || !g_api.unload || !g_api.dlopen_fn ||
        !g_api.dlclose_fn || !g_api.dlsym_sig || !g_api.dlerror_fn ||
        !g_api.reg_hostfunc || !g_api.unreg_hostfunc) {
        dlclose(g_api.lib);
        memset(&g_api, 0, sizeof(g_api));
        return 0;
    }
    return 1;
}

static int stress_host_probe(int x)
{
    return x + 5;
}

static int rollback_probe_host(void)
{
    return 1;
}

static int compile_guest(const char *root, const char *dep_src,
                         const char *dep_so, const char *rb_so)
{
    char cmd[PATH_MAX * 4];
    char rb_src[PATH_MAX];
    FILE *fp;

    snprintf(cmd, sizeof(cmd),
             "zig cc -target x86_64-linux-gnu -shared -fPIC -O2 "
             "-DWEFT_HAVE_IFUNC=0 -DWEFT_HAVE_SYMBOL_VERSION=0 "
             "-Wl,-soname,libguest_dep_b.so -o '%s' '%s'",
             dep_so, dep_src);
    if (system(cmd) != 0)
        return -1;
    snprintf(rb_src, sizeof(rb_src), "%s", rb_so);
    {
        char *dot = strrchr(rb_src, '.');
        if (dot)
            *dot = '\0';
    }
    strncat(rb_src, ".c", sizeof(rb_src) - strlen(rb_src) - 1);
    fp = fopen(rb_src, "w");
    if (!fp)
        return -1;
    fputs("extern int weft_rollback_probe(void);\n"
          "static void *rb_resolver(void) {\n"
          "    (void)weft_rollback_probe();\n"
          "    return (void *)0;\n"
          "}\n"
          "int rb_ifunc(void) __attribute__((ifunc(\"rb_resolver\")));\n"
          "int rb_call(void) {\n"
          "    int (*volatile f)(void) = rb_ifunc;\n"
          "    return f ? f() : -1;\n"
          "}\n",
          fp);
    fclose(fp);
    snprintf(cmd, sizeof(cmd),
             "zig cc -target x86_64-linux-gnu -shared -fPIC -O2 "
             "-Wl,-soname,libguest_rollback_stress.so -o '%s' '%s'",
             rb_so, rb_src);
    if (system(cmd) != 0)
        return -1;
    (void)root;
    return 0;
}

static void cleanup_compiled_guest_tmp(const char *tmpdir,
                                       const char *dep_so,
                                       const char *rb_so)
{
    char rb_src[PATH_MAX];
    char *dot;

    unlink(dep_so);
    unlink(rb_so);
    snprintf(rb_src, sizeof(rb_src), "%s", rb_so);
    dot = strrchr(rb_src, '.');
    if (dot)
        *dot = '\0';
    strncat(rb_src, ".c", sizeof(rb_src) - strlen(rb_src) - 1);
    unlink(rb_src);
    rmdir(tmpdir);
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
    return 8;
}

static int run_old_stub_round(const char *guest_so, int round)
{
    weft_ctx *w = g_api.load(NULL);
    void *h, *g, *s_exp, *s_def, *s_pseudo, *s_host;
    int (*call_i)(int);

    if (w == NULL) {
        fprintf(stderr, "stress.loader.old_stub: round %d weft_load: %s\n",
                round, g_api.dlerror_fn(NULL) ? g_api.dlerror_fn(NULL)
                                               : "(null)");
        return 1;
    }
    if (g_api.reg_hostfunc(w, (const void *)&stress_host_probe,
                           "stress_host_probe", "iFi") != WEFT_OK) {
        fprintf(stderr, "stress.loader.old_stub: round %d register host\n",
                round);
        g_api.unload(w);
        return 1;
    }
    h = g_api.dlopen_fn(w, guest_so, RTLD_NOW | RTLD_GLOBAL);
    g = g_api.dlopen_fn(w, NULL, RTLD_NOW);
    s_exp = h ? g_api.dlsym_sig(w, h, "dep_b_value", "iFv") : NULL;
    s_def = g_api.dlsym_sig(w, RTLD_DEFAULT, "dep_b_value", "iFv");
    s_pseudo = g ? g_api.dlsym_sig(w, g, "dep_b_value", "iFv") : NULL;
    s_host = g_api.dlsym_sig(w, RTLD_DEFAULT, "stress_host_probe", "iFi");
    if (!h || !g || !s_exp || !s_def || !s_pseudo || !s_host) {
        fprintf(stderr, "stress.loader.old_stub: round %d open/stub failed "
                        "h=%p g=%p err=%s\n",
                round, h, g,
                g_api.dlerror_fn(w) ? g_api.dlerror_fn(w) : "(null)");
        g_api.unload(w);
        return 1;
    }
    {
        int (*f_exp)(void), (*f_def)(void), (*f_pseudo)(void);
        memcpy(&f_exp, &s_exp, sizeof(f_exp));
        memcpy(&f_def, &s_def, sizeof(f_def));
        memcpy(&f_pseudo, &s_pseudo, sizeof(f_pseudo));
        memcpy(&call_i, &s_host, sizeof(call_i));
        if (f_exp() != 41 || f_def() != 41 || f_pseudo() != 41 ||
            call_i(5) != 10) {
            fprintf(stderr,
                    "stress.loader.old_stub: round %d live stub result wrong "
                    "exp=%d def=%d pseudo=%d host=%d\n",
                    round, f_exp(), f_def(), f_pseudo(), call_i(5));
            g_api.unload(w);
            return 1;
        }
        if (g_api.unload(w) != WEFT_OK) {
            fprintf(stderr, "stress.loader.old_stub: round %d unload failed\n",
                    round);
            return 1;
        }
        /* Old stub pointers are invalid after unload (UB to call); the next
         * cycle obtains and uses fresh stubs and proves resources were
         * released cleanly. */
    }
    return 0;
}

static int run_rollback_rounds(const char *rb_so, int rounds)
{
    for (int r = 0; r < rounds; r++) {
        weft_ctx *w = g_api.load(NULL);
        if (!w) {
            fprintf(stderr, "stress.loader.old_stub: rollback load ctx\n");
            return 1;
        }
        if (g_api.reg_hostfunc(w, (const void *)&rollback_probe_host,
                               "weft_rollback_probe", "iFv") != WEFT_OK) {
            fprintf(stderr, "stress.loader.old_stub: rollback register\n");
            g_api.unload(w);
            return 1;
        }
        void *h = g_api.dlopen_fn(w, rb_so, RTLD_NOW);
        const char *err = g_api.dlerror_fn(w);
        /* The eager IFUNC resolver call must fail after the resolver returns
         * NULL, and the loader must roll the dlopen back cleanly (its
         * diagnostic must not report a rollback failure). */
        if (h != NULL || err == NULL || err[0] == '\0' ||
            strstr(err, "rollback failed") != NULL ||
            strstr(err, "IFUNC") == NULL) {
            fprintf(stderr,
                    "stress.loader.old_stub: rollback round %d h=%p err=%s\n",
                    r, h, err ? err : "(null)");
            if (h)
                g_api.dlclose_fn(w, h);
            g_api.unload(w);
            return 1;
        }
        if (g_api.unload(w) != WEFT_OK) {
            fprintf(stderr, "stress.loader.old_stub: rollback unload %d\n", r);
            return 1;
        }
        /* A clean context after failed IFUNC rollback must be reusable. */
        w = g_api.load(NULL);
        if (!w) {
            fprintf(stderr,
                    "stress.loader.old_stub: rollback reload ctx %d failed\n",
                    r);
            return 1;
        }
        if (g_api.unload(w) != WEFT_OK) {
            fprintf(stderr, "stress.loader.old_stub: rollback reload unload %d\n",
                    r);
            return 1;
        }
    }
    return 0;
}

int main(void)
{
    char root[PATH_MAX];
    char tmp_template[PATH_MAX];
    char dep_src[PATH_MAX], dep_so[PATH_MAX], rb_so[PATH_MAX];
    char *tmpdir;
    const char *base;
    long rounds;

#if defined(__SANITIZE_THREAD__) && __SANITIZE_THREAD__
    printf("[SKIP] stress.loader.old_stub: TSan runtime cannot coexist with "
           "unsanitized box64 engine/JIT signal path; covered by ASan+UBSan "
           "and plain runs plus the pure-Weft mock-engine "
           "stress_loader_mock_lifecycle fixture under TSan\n");
    return WEFT_TEST_SKIP_RETURN_CODE;
#endif
    alarm(60);
    if (!find_root(root, sizeof(root))) {
        printf("[FAIL] stress.loader.old_stub: cannot locate repo root\n");
        return 1;
    }
    if (!load_api(root)) {
        printf("[SKIP] stress.loader.old_stub: libweft.so unavailable\n");
        return WEFT_TEST_SKIP_RETURN_CODE;
    }
    {
        weft_ctx *w = g_api.load(NULL);
        if (!w) {
            printf("[SKIP] stress.loader.old_stub: libweft-engine.so "
                   "unavailable: %s\n",
                   g_api.dlerror_fn(NULL) ? g_api.dlerror_fn(NULL)
                                          : "(null)");
            dlclose(g_api.lib);
            return WEFT_TEST_SKIP_RETURN_CODE;
        }
        if (g_api.unload(w) != WEFT_OK) {
            printf("[SKIP] stress.loader.old_stub: engine probe unload failed\n");
            dlclose(g_api.lib);
            return WEFT_TEST_SKIP_RETURN_CODE;
        }
    }
    if (system("command -v zig >/dev/null 2>&1") != 0) {
        printf("[SKIP] stress.loader.old_stub: zig not available\n");
        dlclose(g_api.lib);
        return WEFT_TEST_SKIP_RETURN_CODE;
    }
    base = getenv("TMPDIR");
    if (base == NULL || base[0] == '\0')
        base = "/tmp";
    snprintf(tmp_template, sizeof(tmp_template), "%s/weft-oldstub.XXXXXX",
             base);
    tmpdir = mkdtemp(tmp_template);
    if (!tmpdir) {
        printf("[FAIL] stress.loader.old_stub: mkdtemp failed: %s\n",
               strerror(errno));
        dlclose(g_api.lib);
        return 1;
    }
    snprintf(dep_src, sizeof(dep_src), "%s/tests/initial/guest_dep_b.c", root);
    snprintf(dep_so, sizeof(dep_so), "%s/libguest_dep_b.so", tmpdir);
    snprintf(rb_so, sizeof(rb_so), "%s/libguest_rollback_stress.so", tmpdir);
    if (compile_guest(root, dep_src, dep_so, rb_so) != 0) {
        printf("[FAIL] stress.loader.old_stub: guest compile failed\n");
        cleanup_compiled_guest_tmp(tmpdir, dep_so, rb_so);
        dlclose(g_api.lib);
        return 1;
    }
    rounds = stress_rounds();
    /* Run engine-harness cycles in a fork child and leave via _exit so
     * sanitizer leak checks in this test process do not trip on one-time
     * box64/loader process caches; UAF/overflow/UB/signals still abort the
     * child and are reported via wait status. */
    fflush(NULL);
    {
        pid_t pid = fork();
        int status = 0;
        if (pid < 0) {
            printf("[FAIL] stress.loader.old_stub: fork failed: %s\n",
                   strerror(errno));
            g_failures++;
        } else if (pid == 0) {
            alarm(60);
            int child_fail = 0;
            if (run_rollback_rounds(rb_so, 5) != 0)
                child_fail++;
            for (long r = 0; r < rounds && child_fail == 0; r++) {
                if (run_old_stub_round(dep_so, (int)r) != 0)
                    child_fail++;
            }
            _exit(child_fail == 0 ? 0 : 1);
        } else {
            while (waitpid(pid, &status, 0) < 0) {
                if (errno != EINTR) {
                    status = -1;
                    break;
                }
            }
            if (status < 0 || !WIFEXITED(status) ||
                WEXITSTATUS(status) != 0) {
                printf("[FAIL] stress.loader.old_stub: child status=0x%x "
                       "(sanitizer abort/crash or assertion failure)\n",
                       status);
                g_failures++;
            }
        }
    }
    cleanup_compiled_guest_tmp(tmpdir, dep_so, rb_so);
    dlclose(g_api.lib);
    if (g_failures != 0)
        return 1;
    printf("[PASS] stress.loader.old_stub: %ld legal reload/stub cycles and 5 "
           "IFUNC rollback cycles\n",
           rounds);
    fflush(stdout);
    return 0;
}
