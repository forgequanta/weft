/*
 * Unit tests for the Weft runtime context / error / log module.
 *
 * Engine loading is deterministic from $ORIGIN/libweft-engine.so. The test
 * compiles a controlled mock engine into a temporary directory, copies itself
 * beside it and re-executes from there, then resolves mock control variables
 * from the loaded engine shared object via dlsym.
 */
#define _GNU_SOURCE

#include <dirent.h>
#include <dlfcn.h>
#include <malloc.h>
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "loader/dl_api.h"
#include "runtime/weft_runtime.h"
#include "../../fixtures/mock_engine/mock_engine_test_helpers.h"

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(cond)                                                            \
    do {                                                                       \
        g_checks++;                                                            \
        if (!(cond)) {                                                         \
            g_failures++;                                                      \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__,  \
                    #cond);                                                    \
        }                                                                      \
    } while (0)

#define CHECK_STR_CONTAINS(haystack, needle)                                   \
    do {                                                                       \
        const char *_hs = (haystack);                                          \
        const char *_nd = (needle);                                            \
        g_checks++;                                                            \
        if (_hs == NULL || strstr(_hs, _nd) == NULL) {                         \
            g_failures++;                                                      \
            fprintf(stderr, "%s:%d: expected '%s' to contain '%s' (got: %s)\n",\
                    __FILE__, __LINE__, _hs ? _hs : "<null>", _nd,             \
                    _hs ? _hs : "<null>");                                     \
        }                                                                      \
    } while (0)

/* Temp directories follow TMPDIR, are unique, and are removed on normal exit,
 * failure returns, and atexit cleanup. */
static char g_test_tmpdirs[16][512];
static int g_test_tmpdirs_count = 0;
static int g_test_tmpdirs_atexit = 0;

static void remove_tree(const char *path)
{
    DIR *d = opendir(path);
    if (d != NULL) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            char child[1024];
            struct stat st;
            if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
                continue;
            if (snprintf(child, sizeof(child), "%s/%s", path, e->d_name) >=
                (int)sizeof(child))
                continue;
            if (lstat(child, &st) == 0 && S_ISDIR(st.st_mode))
                remove_tree(child);
            else
                unlink(child);
        }
        closedir(d);
    }
    rmdir(path);
}

static void cleanup_test_tmpdirs(void);

static void cleanup_tmpdir_signal(int sig)
{
    cleanup_test_tmpdirs();
    signal(sig, SIG_DFL);
    raise(sig);
}

static void cleanup_test_tmpdirs(void)
{
    int i;
    for (i = 0; i < g_test_tmpdirs_count; i++) {
        if (g_test_tmpdirs[i][0] != '\0') {
            remove_tree(g_test_tmpdirs[i]);
            g_test_tmpdirs[i][0] = '\0';
        }
    }
    g_test_tmpdirs_count = 0;
}

static int make_test_tmpdir(char *out, size_t cap, const char *prefix)
{
    const char *base = getenv("TMPDIR");
    int n;
    if (base == NULL || base[0] == '\0')
        base = "/tmp";
    n = snprintf(out, cap, "%s/%s.XXXXXX", base, prefix);
    if (n <= 0 || (size_t)n >= cap)
        return 0;
    if (mkdtemp(out) == NULL)
        return 0;
    if (!g_test_tmpdirs_atexit) {
        atexit(cleanup_test_tmpdirs);
        signal(SIGINT, cleanup_tmpdir_signal);
        signal(SIGTERM, cleanup_tmpdir_signal);
        signal(SIGABRT, cleanup_tmpdir_signal);
        g_test_tmpdirs_atexit = 1;
    }
    if (g_test_tmpdirs_count < (int)(sizeof(g_test_tmpdirs) /
                                     sizeof(g_test_tmpdirs[0]))) {
        snprintf(g_test_tmpdirs[g_test_tmpdirs_count],
                 sizeof(g_test_tmpdirs[0]), "%s", out);
        g_test_tmpdirs_count++;
    }
    return 1;
}

/* ------------------------------------------------------------------------- */
/* Controlled mock libweft-engine.so + re-exec from its $ORIGIN directory    */
/* ------------------------------------------------------------------------- */

static const char g_mock_engine_src[] =
    "#include \"weft.h\"\n"
    "#include \"weft_engine.h\"\n"
    "#include <pthread.h>\n"
    "#include <stdio.h>\n"
    "#include <string.h>\n"
    "pthread_mutex_t g_mock_mu = PTHREAD_MUTEX_INITIALIZER;\n"
    "int g_mock_token = 0x5EED;\n"
    "int g_init_calls;\n"
    "int g_cleanup_calls;\n"
    "int g_live_engines;\n"
    "int g_last_cleanup_was_null;\n"
    "weft_engine *g_last_cleanup_engine;\n"
    "weft_engine_config g_last_cfg;\n"
    "int g_last_cfg_valid;\n"
    "int g_last_lib_was_null;\n"
    "int g_last_log_was_null;\n"
    "char g_last_library_paths[512];\n"
    "char g_last_log_path[512];\n"
    "int g_mock_init_status = WEFT_OK;\n"
    "int g_mock_init_fail_with_out;\n"
    "int g_mock_init_out_null;\n"
    "const char *g_mock_error_text;\n"
    "static int s_mock_token;\n"
    "int weft_engine_init(const weft_engine_config *cfg, weft_engine **out)\n"
    "{\n"
    "    int status;\n"
    "    if (!cfg || cfg->struct_size != sizeof(weft_engine_config) ||\n"
    "        cfg->abi_version != WEFT_ABI_VERSION) {\n"
    "        g_mock_error_text = \"mock engine: invalid ABI handshake\";\n"
    "        if (out) *out = NULL;\n"
    "        return WEFT_ERR_INVALID;\n"
    "    }\n"
    "    pthread_mutex_lock(&g_mock_mu);\n"
    "    g_init_calls++;\n"
    "    g_last_cfg = *cfg;\n"
    "    g_last_cfg_valid = 1;\n"
    "    g_last_lib_was_null = (cfg->library_paths == NULL);\n"
    "    g_last_log_was_null = (cfg->log_path == NULL);\n"
    "    if (cfg->library_paths)\n"
    "        snprintf(g_last_library_paths, sizeof(g_last_library_paths), \"%s\", cfg->library_paths);\n"
    "    else g_last_library_paths[0] = '\\0';\n"
    "    if (cfg->log_path)\n"
    "        snprintf(g_last_log_path, sizeof(g_last_log_path), \"%s\", cfg->log_path);\n"
    "    else g_last_log_path[0] = '\\0';\n"
    "    status = g_mock_init_status;\n"
    "    if (out) *out = NULL;\n"
    "    if (status != WEFT_OK) {\n"
    "        if (out && g_mock_init_fail_with_out) *out = (weft_engine *)(void *)&g_mock_token;\n"
    "        pthread_mutex_unlock(&g_mock_mu);\n"
    "        return status;\n"
    "    }\n"
    "    if (g_mock_init_out_null) { pthread_mutex_unlock(&g_mock_mu); return WEFT_OK; }\n"
    "    if (!out) { pthread_mutex_unlock(&g_mock_mu); return WEFT_ERR_INVALID; }\n"
    "    g_live_engines++;\n"
    "    *out = (weft_engine *)(void *)&g_mock_token;\n"
    "    pthread_mutex_unlock(&g_mock_mu);\n"
    "    return WEFT_OK;\n"
    "}\n"
    "void weft_engine_cleanup(weft_engine *e)\n"
    "{\n"
    "    pthread_mutex_lock(&g_mock_mu);\n"
    "    g_cleanup_calls++;\n"
    "    g_last_cleanup_engine = e;\n"
    "    if (!e) g_last_cleanup_was_null = 1;\n"
    "    else if (e == (weft_engine *)(void *)&g_mock_token) {\n"
    "        if (g_live_engines > 0) g_live_engines--;\n"
    "    }\n"
    "    pthread_mutex_unlock(&g_mock_mu);\n"
    "}\n"
    "const char *weft_engine_dlerror(weft_engine *e)\n"
    "{ (void)e; return g_mock_error_text ? g_mock_error_text : \"mock engine error\"; }\n"
    "void *weft_engine_dlopen(weft_engine *e, const char *p, int m)\n"
    "{ (void)e; (void)p; (void)m; return (void *)&s_mock_token; }\n"
    "void *weft_engine_dlsym(weft_engine *e, void *h, const char *n)\n"
    "{ (void)e; (void)h; (void)n; return (void *)&s_mock_token; }\n"
    "int weft_engine_dlclose(weft_engine *e, void *h)\n"
    "{ (void)e; (void)h; return WEFT_OK; }\n"
    "int weft_engine_dlinfo(weft_engine *e, void *h, int r, void *a)\n"
    "{ (void)e; (void)h; (void)r; (void)a; return WEFT_OK; }\n"
    "int weft_engine_call(weft_engine *e, void *en, weft_guest_regs *regs)\n"
    "{ (void)e; (void)en; if (regs) regs->rax = 42; return WEFT_OK; }\n"
    "void *weft_engine_make_callback_bridge(weft_engine *e, const void *he,\n"
    "                                       const char *sig, uint32_t tok)\n"
    "{ (void)e; (void)he; (void)sig; (void)tok; return (void *)&s_mock_token; }\n"
    "int weft_engine_set_symbol_resolver(weft_engine *e, void *f, void *u)\n"
    "{ (void)e; (void)f; (void)u; return WEFT_OK; }\n"
    "int weft_engine_handle_signal(weft_engine *e, int s, siginfo_t *i, ucontext_t *u)\n"
    "{ (void)e; (void)s; (void)i; (void)u; return WEFT_SIGNAL_HANDLED; }\n"
    "int weft_engine_set_callback_dispatcher(weft_engine *e, weft_engine_callback_dispatch_fn f, void *u)\n"
    "{ (void)e; (void)f; (void)u; return WEFT_OK; }\n"
    "int weft_engine_invalidate_callback_bridge(weft_engine *e, const void *h, const char *s)\n"
    "{ (void)e; (void)h; (void)s; return WEFT_OK; }\n";

static void *g_mock_lib;
static char g_context_dir[512];
static pthread_mutex_t *p_g_mock_mu;
static int *p_g_mock_token;
static int *p_g_init_calls;
static int *p_g_cleanup_calls;
static int *p_g_live_engines;
static int *p_g_last_cleanup_was_null;
static weft_engine **p_g_last_cleanup_engine;
static weft_engine_config *p_g_last_cfg;
static int *p_g_last_cfg_valid;
static int *p_g_last_lib_was_null;
static int *p_g_last_log_was_null;
static char (*p_g_last_library_paths)[512];
static char (*p_g_last_log_path)[512];
static int *p_g_mock_init_status;
static int *p_g_mock_init_fail_with_out;
static int *p_g_mock_init_out_null;
static const char **p_g_mock_error_text;

#define g_mock_mu (*p_g_mock_mu)
#define g_mock_token (*p_g_mock_token)
#define g_init_calls (*p_g_init_calls)
#define g_cleanup_calls (*p_g_cleanup_calls)
#define g_live_engines (*p_g_live_engines)
#define g_last_cleanup_was_null (*p_g_last_cleanup_was_null)
#define g_last_cleanup_engine (*p_g_last_cleanup_engine)
#define g_last_cfg (*p_g_last_cfg)
#define g_last_cfg_valid (*p_g_last_cfg_valid)
#define g_last_lib_was_null (*p_g_last_lib_was_null)
#define g_last_log_was_null (*p_g_last_log_was_null)
#define g_last_library_paths (*p_g_last_library_paths)
#define g_last_log_path (*p_g_last_log_path)
#define g_mock_init_status (*p_g_mock_init_status)
#define g_mock_init_fail_with_out (*p_g_mock_init_fail_with_out)
#define g_mock_init_out_null (*p_g_mock_init_out_null)
#define g_mock_error_text (*p_g_mock_error_text)

static int bind_mock_engine_controls(void)
{
    char path[1024];
    void *lib;
    const char *dir = getenv("WEFT_CONTEXT_DIR");
    if (!dir || !dir[0])
        return 0;
    snprintf(g_context_dir, sizeof(g_context_dir), "%s", dir);
    snprintf(path, sizeof(path), "%s/libweft-engine.so", dir);
    lib = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!lib)
        return 0;
    g_mock_lib = lib;
    p_g_mock_mu = (pthread_mutex_t *)dlsym(lib, "g_mock_mu");
    p_g_mock_token = (int *)dlsym(lib, "g_mock_token");
    p_g_init_calls = (int *)dlsym(lib, "g_init_calls");
    p_g_cleanup_calls = (int *)dlsym(lib, "g_cleanup_calls");
    p_g_live_engines = (int *)dlsym(lib, "g_live_engines");
    p_g_last_cleanup_was_null = (int *)dlsym(lib, "g_last_cleanup_was_null");
    p_g_last_cleanup_engine =
        (weft_engine **)dlsym(lib, "g_last_cleanup_engine");
    p_g_last_cfg = (weft_engine_config *)dlsym(lib, "g_last_cfg");
    p_g_last_cfg_valid = (int *)dlsym(lib, "g_last_cfg_valid");
    p_g_last_lib_was_null = (int *)dlsym(lib, "g_last_lib_was_null");
    p_g_last_log_was_null = (int *)dlsym(lib, "g_last_log_was_null");
    p_g_last_library_paths = (char (*)[512])dlsym(lib, "g_last_library_paths");
    p_g_last_log_path = (char (*)[512])dlsym(lib, "g_last_log_path");
    p_g_mock_init_status = (int *)dlsym(lib, "g_mock_init_status");
    p_g_mock_init_fail_with_out =
        (int *)dlsym(lib, "g_mock_init_fail_with_out");
    p_g_mock_init_out_null = (int *)dlsym(lib, "g_mock_init_out_null");
    p_g_mock_error_text = (const char **)dlsym(lib, "g_mock_error_text");
    return p_g_mock_mu && p_g_mock_token && p_g_init_calls &&
           p_g_cleanup_calls && p_g_live_engines &&
           p_g_last_cleanup_was_null && p_g_last_cleanup_engine &&
           p_g_last_cfg && p_g_last_cfg_valid && p_g_last_lib_was_null &&
           p_g_last_log_was_null && p_g_last_library_paths &&
           p_g_last_log_path && p_g_mock_init_status &&
           p_g_mock_init_fail_with_out && p_g_mock_init_out_null &&
           p_g_mock_error_text;
}

static int write_text_file(const char *path, const char *text)
{
    FILE *f = fopen(path, "w");
    if (!f)
        return -1;
    fputs(text, f);
    if (fclose(f) != 0)
        return -1;
    return 0;
}

static int bootstrap_context_harness(void)
{
    char tmpdir[512], src[1024], so[1024], bin[1024];
    pid_t pid;
    int status = 0;

    if (!mock_make_tmpdir("weft_context_harness", tmpdir, sizeof(tmpdir)))
        return 2;
    snprintf(src, sizeof(src), "%s/mock_engine.c", tmpdir);
    snprintf(so, sizeof(so), "%s/libweft-engine.so", tmpdir);
    snprintf(bin, sizeof(bin), "%s/context_test", tmpdir);
    if (write_text_file(src, g_mock_engine_src) != 0 ||
        mock_compile_shared(src, so, "") != 0 ||
        mock_copy_file("/proc/self/exe", bin) != 0) {
        fprintf(stderr, "runtime_context: failed to prepare mock engine dir\n");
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
        setenv("WEFT_CONTEXT_DIR", tmpdir, 1);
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

static void mock_reset(void)
{
    pthread_mutex_lock(&g_mock_mu);
    g_init_calls = 0;
    g_cleanup_calls = 0;
    g_live_engines = 0;
    g_last_cleanup_was_null = 0;
    g_last_cleanup_engine = NULL;
    memset(&g_last_cfg, 0, sizeof(g_last_cfg));
    g_last_cfg_valid = 0;
    g_last_lib_was_null = 0;
    g_last_log_was_null = 0;
    g_last_library_paths[0] = '\0';
    g_last_log_path[0] = '\0';
    g_mock_init_status = WEFT_OK;
    g_mock_init_fail_with_out = 0;
    g_mock_init_out_null = 0;
    g_mock_error_text = NULL;
    pthread_mutex_unlock(&g_mock_mu);
}

static int mock_get_init_calls(void)
{
    int v;
    pthread_mutex_lock(&g_mock_mu);
    v = g_init_calls;
    pthread_mutex_unlock(&g_mock_mu);
    return v;
}

static int mock_get_cleanup_calls(void)
{
    int v;
    pthread_mutex_lock(&g_mock_mu);
    v = g_cleanup_calls;
    pthread_mutex_unlock(&g_mock_mu);
    return v;
}

static int mock_get_live_engines(void)
{
    int v;
    pthread_mutex_lock(&g_mock_mu);
    v = g_live_engines;
    pthread_mutex_unlock(&g_mock_mu);
    return v;
}

/* ------------------------------------------------------------------------- */
/* File helpers                                                              */
/* ------------------------------------------------------------------------- */

static char *read_file_text(const char *path, size_t *out_len)
{
    FILE *f = fopen(path, "rb");
    long sz;
    char *buf;

    if (!f)
        return NULL;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    sz = ftell(f);
    if (sz < 0) {
        fclose(f);
        return NULL;
    }
    rewind(f);
    buf = (char *)malloc((size_t)sz + 1);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    if (fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
        free(buf);
        fclose(f);
        return NULL;
    }
    buf[sz] = '\0';
    fclose(f);
    if (out_len)
        *out_len = (size_t)sz;
    return buf;
}

static int count_lines(const char *text)
{
    int lines = 0;
    const char *p;

    if (!text)
        return 0;
    for (p = text; *p; p++) {
        if (*p == '\n')
            lines++;
    }
    return lines;
}

/* ------------------------------------------------------------------------- */
/* Configuration and lifecycle tests                                         */
/* ------------------------------------------------------------------------- */

static void test_default_config_and_forwarding(void)
{
    weft_ctx *w;

    mock_reset();
    w = weft_load(NULL);
    CHECK(w != NULL);
    if (!w)
        return;
    CHECK(w->engine == (weft_engine *)(void *)&g_mock_token);
    CHECK(mock_get_init_calls() == 1);
    CHECK(mock_get_cleanup_calls() == 0);
    CHECK(mock_get_live_engines() == 1);

    pthread_mutex_lock(&g_mock_mu);
    CHECK(g_last_cfg_valid == 1);
    CHECK(g_last_cfg.dynarec == -1);
    CHECK(g_last_cfg.trace == 0);
    CHECK(g_last_cfg.exit_policy == WEFT_EXIT_LINUX);
    CHECK(g_last_cfg.host_dispatch_signal == 0);
    CHECK(g_last_cfg.guest_stack_size == 0);
    CHECK(g_last_lib_was_null == 1);
    CHECK(g_last_log_was_null == 1);
    CHECK(g_last_cfg.library_paths == NULL);
    CHECK(g_last_cfg.log_path == NULL);
    pthread_mutex_unlock(&g_mock_mu);

    /* Successful weft_load clears any previous global error. */
    CHECK(weft_error_set(NULL, "stale-global-error") == WEFT_OK);
    CHECK(weft_dlerror(NULL) != NULL);

    CHECK(weft_unload(w) == WEFT_OK);
    CHECK(mock_get_cleanup_calls() == 1);
    CHECK(mock_get_live_engines() == 0);
    CHECK(weft_dlerror(NULL) == NULL);

    /* Explicit configuration forwarding, dynarec=0 and dynarec=1. */
    {
        char dir[512];
        char logpath[512];
        char libbuf[256] = "/opt/weft/libA:/opt/weft/libB";
        char expected_lib[256];
        int dyn;

        if (!make_test_tmpdir(dir, sizeof(dir), "weft_ctx")) {
            CHECK(0);
            return;
        }
        snprintf(logpath, sizeof(logpath), "%s/engine.log", dir);
        snprintf(expected_lib, sizeof(expected_lib), "%s", libbuf);

        for (dyn = 0; dyn <= 1; dyn++) {
            weft_config cfg;
            int i;
            memset(&cfg, 0, sizeof(cfg));
            cfg.struct_size = sizeof(cfg);
            cfg.abi_version = WEFT_ABI_VERSION;
            cfg.library_paths = libbuf;
            cfg.dynarec = dyn;
            cfg.trace = 1;
            cfg.log_path = logpath;
            cfg.exit_policy =
                dyn == 0 ? WEFT_EXIT_PARK : WEFT_EXIT_RETURN_ERROR;
            cfg.host_dispatch_signal = 1;
            cfg.guest_stack_size = 128u * 1024u;

            mock_reset();
            /* Let weft_load clear the stale global error set above. */
            CHECK(weft_error_set(NULL, "should-be-cleared") == WEFT_OK);
            w = weft_load(&cfg);
            CHECK(w != NULL);
            if (!w)
                continue;
            CHECK(weft_dlerror(NULL) == NULL);
            CHECK(w->engine == (weft_engine *)(void *)&g_mock_token);
            CHECK(mock_get_init_calls() == 1);

            pthread_mutex_lock(&g_mock_mu);
            CHECK(g_last_cfg_valid == 1);
            CHECK(g_last_cfg.dynarec == dyn);
            CHECK(g_last_cfg.trace == 1);
            CHECK(g_last_cfg.exit_policy ==
                  (dyn == 0 ? WEFT_EXIT_PARK : WEFT_EXIT_RETURN_ERROR));
            CHECK(g_last_cfg.host_dispatch_signal == 1);
            CHECK(g_last_cfg.guest_stack_size == 128u * 1024u);
            CHECK(g_last_lib_was_null == 0);
            CHECK(g_last_log_was_null == 0);
            CHECK(strcmp(g_last_library_paths, expected_lib) == 0);
            CHECK(strcmp(g_last_log_path, logpath) == 0);
            pthread_mutex_unlock(&g_mock_mu);

            /* Context owns copies of config strings. */
            CHECK(w->library_paths != NULL);
            CHECK(w->log_path != NULL);
            CHECK(w->library_paths != libbuf);
            CHECK(strcmp(w->library_paths, expected_lib) == 0);
            CHECK(strcmp(w->log_path, logpath) == 0);
            for (i = 0; libbuf[i]; i++)
                libbuf[i] = 'X';
            CHECK(strcmp(w->library_paths, expected_lib) == 0);
            snprintf(libbuf, sizeof(libbuf), "%s", expected_lib);

            CHECK(weft_unload(w) == WEFT_OK);
            CHECK(mock_get_cleanup_calls() == 1);
        }
        unlink(logpath);
        rmdir(dir);
    }
}

static void check_invalid_config(const weft_config *cfg, const char *needle)
{
    weft_ctx *w;
    const char *err;

    mock_reset();
    w = weft_load(cfg);
    CHECK(w == NULL);
    if (w)
        weft_unload(w);
    CHECK(mock_get_init_calls() == 0);
    CHECK(mock_get_cleanup_calls() == 0);
    err = weft_dlerror(NULL);
    CHECK(err != NULL);
    if (err) {
        CHECK(err[0] != '\0');
        if (needle)
            CHECK_STR_CONTAINS(err, needle);
    }
    /* POSIX dlerror semantics: consumed on read. */
    CHECK(weft_dlerror(NULL) == NULL);
}

static void test_invalid_configs(void)
{
    weft_config cfg;

    memset(&cfg, 0, sizeof(cfg));

    cfg.struct_size = sizeof(cfg);

    cfg.abi_version = WEFT_ABI_VERSION;
    cfg.exit_policy = (weft_exit_policy)123;
    check_invalid_config(&cfg, "exit_policy");

    memset(&cfg, 0, sizeof(cfg));

    cfg.struct_size = sizeof(cfg);

    cfg.abi_version = WEFT_ABI_VERSION;
    cfg.exit_policy = (weft_exit_policy)-1;
    check_invalid_config(&cfg, "exit_policy");

    memset(&cfg, 0, sizeof(cfg));

    cfg.struct_size = sizeof(cfg);

    cfg.abi_version = WEFT_ABI_VERSION;
    cfg.dynarec = 2;
    check_invalid_config(&cfg, "dynarec");

    memset(&cfg, 0, sizeof(cfg));

    cfg.struct_size = sizeof(cfg);

    cfg.abi_version = WEFT_ABI_VERSION;
    cfg.dynarec = -2;
    check_invalid_config(&cfg, "dynarec");

    memset(&cfg, 0, sizeof(cfg));

    cfg.struct_size = sizeof(cfg);

    cfg.abi_version = WEFT_ABI_VERSION;
    cfg.trace = 2;
    check_invalid_config(&cfg, "trace");

    memset(&cfg, 0, sizeof(cfg));

    cfg.struct_size = sizeof(cfg);

    cfg.abi_version = WEFT_ABI_VERSION;
    cfg.trace = -1;
    check_invalid_config(&cfg, "trace");

    memset(&cfg, 0, sizeof(cfg));

    cfg.struct_size = sizeof(cfg);

    cfg.abi_version = WEFT_ABI_VERSION;
    cfg.host_dispatch_signal = 2;
    check_invalid_config(&cfg, "host_dispatch_signal");

    memset(&cfg, 0, sizeof(cfg));

    cfg.struct_size = sizeof(cfg);

    cfg.abi_version = WEFT_ABI_VERSION;
    cfg.host_dispatch_signal = -1;
    check_invalid_config(&cfg, "host_dispatch_signal");

    memset(&cfg, 0, sizeof(cfg));

    cfg.struct_size = sizeof(cfg);

    cfg.abi_version = WEFT_ABI_VERSION;
    cfg.guest_stack_size = 1;
    check_invalid_config(&cfg, "guest_stack_size");

    memset(&cfg, 0, sizeof(cfg));

    cfg.struct_size = sizeof(cfg);

    cfg.abi_version = WEFT_ABI_VERSION;
    cfg.guest_stack_size = 4096;
    check_invalid_config(&cfg, "guest_stack_size");

    memset(&cfg, 0, sizeof(cfg));

    cfg.struct_size = sizeof(cfg);

    cfg.abi_version = WEFT_ABI_VERSION;
    cfg.guest_stack_size = (size_t)2 * 1024u * 1024u * 1024u;
    check_invalid_config(&cfg, "guest_stack_size");

    memset(&cfg, 0, sizeof(cfg));

    cfg.struct_size = sizeof(cfg);

    cfg.abi_version = WEFT_ABI_VERSION;
    cfg.guest_stack_size = (size_t)-1;
    check_invalid_config(&cfg, "guest_stack_size");

    /* Valid boundary values pass validation and reach the engine. */
    memset(&cfg, 0, sizeof(cfg));
    cfg.struct_size = sizeof(cfg);
    cfg.abi_version = WEFT_ABI_VERSION;
    cfg.guest_stack_size = 64u * 1024u;
    mock_reset();
    {
        weft_ctx *w = weft_load(&cfg);
        CHECK(w != NULL);
        if (w) {
            CHECK(mock_get_init_calls() == 1);
            pthread_mutex_lock(&g_mock_mu);
            CHECK(g_last_cfg.guest_stack_size == 64u * 1024u);
            pthread_mutex_unlock(&g_mock_mu);
            CHECK(weft_unload(w) == WEFT_OK);
        }
    }

    memset(&cfg, 0, sizeof(cfg));

    cfg.struct_size = sizeof(cfg);

    cfg.abi_version = WEFT_ABI_VERSION;
    cfg.guest_stack_size = (size_t)1024u * 1024u * 1024u;
    mock_reset();
    {
        weft_ctx *w = weft_load(&cfg);
        CHECK(w != NULL);
        if (w) {
            pthread_mutex_lock(&g_mock_mu);
            CHECK(g_last_cfg.guest_stack_size ==
                  (size_t)1024u * 1024u * 1024u);
            pthread_mutex_unlock(&g_mock_mu);
            CHECK(weft_unload(w) == WEFT_OK);
        }
    }
}

static void test_config_abi_handshake_rejects(void)
{
    weft_config bad;
    weft_ctx *active;
    const char *err;
    int init_before;
    int i;

    mock_reset();
    active = weft_load(NULL);
    CHECK(active != NULL);
    if (!active)
        return;
    init_before = mock_get_init_calls();
    CHECK(init_before == 1);

    for (i = 0; i < 5; i++) {
        memset(&bad, 0, sizeof(bad));
        bad.struct_size = sizeof(bad);
        bad.abi_version = WEFT_ABI_VERSION;
        bad.dynarec = -1;
        bad.exit_policy = WEFT_EXIT_LINUX;
        switch (i) {
        case 0:
            bad.struct_size = 0;
            break;
        case 1:
            bad.struct_size = sizeof(bad) - 1;
            break;
        case 2:
            bad.struct_size = sizeof(bad) + 16;
            break;
        case 3:
            bad.abi_version = WEFT_ABI_VERSION + 1u;
            break;
        default:
            bad.abi_version = 0;
            break;
        }
        CHECK(weft_load(&bad) == NULL);
        err = weft_dlerror(NULL);
        CHECK(err != NULL && err[0] != '\0');
        if (err)
            CHECK_STR_CONTAINS(err, "ABI handshake");
        /* Rejected before engine init and without disturbing active context. */
        CHECK(mock_get_init_calls() == init_before);
        CHECK(weft_ctx_is_live(active) == 1);
    }
    CHECK(weft_error_set(active, "active-still-usable") == WEFT_OK);
    CHECK_STR_CONTAINS(weft_error_get(active), "active-still-usable");
    CHECK(weft_unload(active) == WEFT_OK);
    CHECK(mock_get_cleanup_calls() == 1);
    mock_reset();
}

static void test_reference_counting_and_stale_handles(void)
{
    weft_ctx *w1;
    weft_ctx *w2;
    int i;

    mock_reset();
    w1 = weft_load(NULL);
    CHECK(w1 != NULL);
    if (!w1)
        return;
    CHECK(mock_get_init_calls() == 1);
    CHECK(mock_get_cleanup_calls() == 0);

    /* D1 singleton contract: repeated load with the same configuration returns
     * the same active handle and increments its reference count. Current
     * implementation returns a distinct pointer (red evidence). */
    w2 = weft_load(NULL);
    CHECK(w2 != NULL);
    CHECK(w2 == w1);
    CHECK(mock_get_init_calls() == 1);
    CHECK(mock_get_cleanup_calls() == 0);
    if (w2) {
        CHECK(w2->engine == (weft_engine *)(void *)&g_mock_token);
        CHECK(weft_error_set(w2, "still-usable") == WEFT_OK);
        CHECK_STR_CONTAINS(weft_error_peek(w2), "still-usable");
    }

    /* First unload only drops one reference; the singleton handle stays live
     * and usable. */
    CHECK(weft_unload(w1) == WEFT_OK);
    CHECK(mock_get_cleanup_calls() == 0);
    CHECK(mock_get_live_engines() == 1);
    CHECK(weft_ctx_is_live(w2) == 1);

    CHECK(weft_error_set(w2, "post-unload-w1") == WEFT_OK);
    CHECK_STR_CONTAINS(weft_error_get(w2), "post-unload-w1");

    /* Second unload releases the last reference and destroys the engine. */
    CHECK(weft_unload(w2) == WEFT_OK);
    CHECK(mock_get_cleanup_calls() == 1);
    CHECK(mock_get_live_engines() == 0);
    CHECK(weft_ctx_is_live(w1) == 0);
    CHECK(weft_ctx_is_live(w2) == 0);

    /* NULL unload returns WEFT_ERR_INVALID and is observable via dlerror. */
    CHECK(weft_unload(NULL) == WEFT_ERR_INVALID);
    CHECK(weft_dlerror(NULL) != NULL);
    CHECK(weft_dlerror(NULL) == NULL);

    /* The runtime never calls cleanup(NULL). */
    CHECK(g_last_cleanup_was_null == 0);
    mock_reset();

    /* Repeated load/unload cycles remain stable. */
    for (i = 0; i < 100; i++) {
        weft_ctx *w = weft_load(NULL);
        CHECK(w != NULL);
        if (!w)
            break;
        CHECK(weft_ctx_is_live(w) == 1);
        CHECK(weft_unload(w) == WEFT_OK);
    }
    CHECK(mock_get_init_calls() == 100);
    CHECK(mock_get_cleanup_calls() == 100);
    CHECK(mock_get_live_engines() == 0);
}

static void test_engine_init_failures(void)
{
    weft_config cfg;
    weft_ctx *w;
    const char *err;

    memset(&cfg, 0, sizeof(cfg));

    cfg.struct_size = sizeof(cfg);

    cfg.abi_version = WEFT_ABI_VERSION;

    /* Engine reports an error status and leaves out NULL. */
    mock_reset();
    g_mock_init_status = WEFT_ERR_IO;
    g_mock_error_text = "mock engine cannot open log";
    w = weft_load(&cfg);
    CHECK(w == NULL);
    CHECK(mock_get_init_calls() == 1);
    CHECK(mock_get_cleanup_calls() == 0);
    err = weft_dlerror(NULL);
    CHECK(err != NULL);
    if (err) {
        CHECK(err[0] != '\0');
        CHECK_STR_CONTAINS(err, "engine");
    }
    CHECK(weft_dlerror(NULL) == NULL);

    /* Engine reports an error and also returns a non-NULL engine: include
     * the engine's diagnostic text when available. */
    mock_reset();
    g_mock_init_status = WEFT_ERR_IO;
    g_mock_init_fail_with_out = 1;
    g_mock_error_text = "mock log_path open failed: /bad/log";
    w = weft_load(&cfg);
    CHECK(w == NULL);
    CHECK(mock_get_init_calls() == 1);
    err = weft_dlerror(NULL);
    CHECK(err != NULL);
    if (err) {
        CHECK_STR_CONTAINS(err, "mock log_path open failed");
        CHECK_STR_CONTAINS(err, "/bad/log");
    }
    CHECK(weft_dlerror(NULL) == NULL);

    /* Engine returns WEFT_OK but out == NULL: must be treated as failure. */
    mock_reset();
    g_mock_init_out_null = 1;
    w = weft_load(&cfg);
    CHECK(w == NULL);
    CHECK(mock_get_init_calls() == 1);
    CHECK(mock_get_cleanup_calls() == 0);
    err = weft_dlerror(NULL);
    CHECK(err != NULL);
    if (err)
        CHECK(err[0] != '\0');
    CHECK(weft_dlerror(NULL) == NULL);
    mock_reset();
}

/* ------------------------------------------------------------------------- */
/* Error module tests                                                        */
/* ------------------------------------------------------------------------- */

static void test_error_module(void)
{
    weft_ctx *w1;
    weft_ctx *w2;
    char *long_text;
    size_t long_len;
    const char *msg;
    int i;

    mock_reset();
    w1 = weft_load(NULL);
    w2 = weft_load(NULL);
    CHECK(w1 != NULL);
    CHECK(w2 != NULL);
    if (!w1 || !w2) {
        if (w1)
            weft_unload(w1);
        if (w2)
            weft_unload(w2);
        return;
    }

    /* NULL context (global) error via weft_dlapi internals. */
    weft_error_clear(NULL);
    CHECK(weft_error_peek(NULL) == NULL);
    CHECK(weft_dlerror(NULL) == NULL);
    CHECK(weft_error_set(NULL, "default error %d", 7) == WEFT_OK);
    CHECK_STR_CONTAINS(weft_error_peek(NULL), "default error 7");
    CHECK_STR_CONTAINS(weft_dlerror(NULL), "default error 7");
    CHECK(weft_dlerror(NULL) == NULL);

    /* Singleton context error is isolated from the global NULL-key error. */
    CHECK(weft_error_set(NULL, "global-iso-%d", 1) == WEFT_OK);
    CHECK(weft_error_set(w1, "ctx-one-%d", 1) == WEFT_OK);
    CHECK_STR_CONTAINS(weft_error_peek(NULL), "global-iso-1");
    CHECK_STR_CONTAINS(weft_error_peek(w1), "ctx-one-1");
    CHECK_STR_CONTAINS(weft_dlerror(NULL), "global-iso-1");
    CHECK(weft_dlerror(NULL) == NULL);
    CHECK_STR_CONTAINS(weft_dlerror(w1), "ctx-one-1");
    CHECK(weft_dlerror(w1) == NULL);

    /* Explicit clear. */
    CHECK(weft_error_set(w1, "to-clear") == WEFT_OK);
    weft_error_clear(w1);
    CHECK(weft_error_peek(w1) == NULL);
    CHECK(weft_dlerror(w1) == NULL);

    /* Invalid arguments. */
    CHECK(weft_error_set(w1, NULL) == WEFT_ERR_INVALID);
    CHECK(weft_error_set_text(w1, NULL) == WEFT_ERR_INVALID);
    CHECK(weft_error_set_text(NULL, NULL) == WEFT_ERR_INVALID);

    /* Formatting and truncation. */
    long_len = (size_t)WEFT_DLAPI_ERROR_MAX * 4;
    long_text = (char *)malloc(long_len + 1);
    CHECK(long_text != NULL);
    if (long_text) {
        for (i = 0; i < (int)long_len; i++)
            long_text[i] = (char)('a' + (i % 26));
        long_text[long_len] = '\0';
        CHECK(weft_error_set(w1, "prefix:%s:suffix", long_text) == WEFT_OK);
        msg = weft_error_get(w1);
        CHECK(msg != NULL);
        if (msg) {
            CHECK(strlen(msg) == (size_t)WEFT_DLAPI_ERROR_MAX - 1);
            CHECK(strncmp(msg, "prefix:", 7) == 0);
        }
        CHECK(weft_dlerror(w1) == NULL);
        CHECK(weft_error_set_text(NULL, long_text) == WEFT_OK);
        msg = weft_dlerror(NULL);
        CHECK(msg != NULL);
        if (msg)
            CHECK(strlen(msg) == (size_t)WEFT_DLAPI_ERROR_MAX - 1);
        CHECK(weft_dlerror(NULL) == NULL);
        free(long_text);
    }

    /* Successful weft_load clears the global error. */
    CHECK(weft_error_set(NULL, "clear-on-success") == WEFT_OK);
    {
        weft_ctx *w3 = weft_load(NULL);
        CHECK(w3 != NULL);
        CHECK(weft_dlerror(NULL) == NULL);
        if (w3)
            CHECK(weft_unload(w3) == WEFT_OK);
    }

    CHECK(weft_unload(w1) == WEFT_OK);
    CHECK(weft_unload(w2) == WEFT_OK);
    mock_reset();
}

typedef struct {
    int id;
    weft_ctx *shared_ctx;
    pthread_barrier_t *barrier;
    atomic_int failures;
} tls_arg;

static void *tls_error_thread(void *arg)
{
    tls_arg *a = (tls_arg *)arg;
    int i;

    pthread_barrier_wait(a->barrier);
    for (i = 0; i < 200; i++) {
        char expect_null[64];
        char expect_ctx[64];

        snprintf(expect_null, sizeof(expect_null), "global-t%d-i%d", a->id, i);
        snprintf(expect_ctx, sizeof(expect_ctx), "ctx-t%d-i%d", a->id, i);

        if (weft_error_set(NULL, "%s", expect_null) != WEFT_OK)
            atomic_fetch_add(&a->failures, 1);
        if (weft_error_set(a->shared_ctx, "%s", expect_ctx) != WEFT_OK)
            atomic_fetch_add(&a->failures, 1);

        sched_yield();

        {
            const char *g = weft_error_peek(NULL);
            const char *c = weft_error_peek(a->shared_ctx);
            if (!g || strcmp(g, expect_null) != 0)
                atomic_fetch_add(&a->failures, 1);
            if (!c || strcmp(c, expect_ctx) != 0)
                atomic_fetch_add(&a->failures, 1);
        }
        if (weft_error_get(a->shared_ctx) == NULL)
            atomic_fetch_add(&a->failures, 1);
        if (weft_error_peek(a->shared_ctx) != NULL)
            atomic_fetch_add(&a->failures, 1);
        weft_error_clear(NULL);
    }
    return NULL;
}

static void test_concurrent_error_tls_isolation(void)
{
    enum { NTHREADS = 8 };
    pthread_t tids[NTHREADS];
    tls_arg args[NTHREADS];
    pthread_barrier_t barrier;
    weft_ctx *w;
    int i;

    mock_reset();
    w = weft_load(NULL);
    CHECK(w != NULL);
    if (!w)
        return;

    pthread_barrier_init(&barrier, NULL, NTHREADS);
    for (i = 0; i < NTHREADS; i++) {
        args[i].id = i;
        args[i].shared_ctx = w;
        args[i].barrier = &barrier;
        atomic_init(&args[i].failures, 0);
        CHECK(pthread_create(&tids[i], NULL, tls_error_thread, &args[i]) == 0);
    }
    for (i = 0; i < NTHREADS; i++) {
        pthread_join(tids[i], NULL);
        CHECK(atomic_load(&args[i].failures) == 0);
    }
    pthread_barrier_destroy(&barrier);

    /* Main thread's error state was never touched by worker threads. */
    CHECK(weft_error_peek(w) == NULL);
    CHECK(weft_error_peek(NULL) == NULL);
    CHECK(weft_unload(w) == WEFT_OK);
    mock_reset();
}

/* ------------------------------------------------------------------------- */
/* Log module tests                                                          */
/* ------------------------------------------------------------------------- */

typedef struct {
    weft_log *log;
    int id;
    atomic_int failures;
} log_arg;

static void *log_writer_thread(void *arg)
{
    log_arg *a = (log_arg *)arg;
    int i;

    for (i = 0; i < 25; i++) {
        if (weft_log_write(a->log, "thread-%d-line-%d", a->id, i) != WEFT_OK)
            atomic_fetch_add(&a->failures, 1);
    }
    return NULL;
}

static void test_log_module(void)
{
    char dir[512];
    char path[512];
    char badpath[512];
    char errbuf[256];
    weft_log *log = NULL;
    enum { NTHREADS = 8 };
    pthread_t tids[NTHREADS];
    log_arg args[NTHREADS];
    char *text;
    size_t text_len = 0;
    int i;

    if (!make_test_tmpdir(dir, sizeof(dir), "weft_log")) {
        CHECK(0);
        return;
    }
    snprintf(path, sizeof(path), "%s/weft.log", dir);
    snprintf(badpath, sizeof(badpath), "%s/no_such_dir/weft.log", dir);

    /* Invalid arguments / invalid path. */
    errbuf[0] = '\0';
    CHECK(weft_log_open(NULL, path, errbuf, sizeof(errbuf)) ==
          WEFT_ERR_INVALID);
    CHECK(weft_log_open(&log, badpath, errbuf, sizeof(errbuf)) ==
          WEFT_ERR_IO);
    CHECK(log == NULL);
    CHECK(errbuf[0] != '\0');

    /* A directory path cannot be opened for writing. */
    log = NULL;
    CHECK(weft_log_open(&log, dir, errbuf, sizeof(errbuf)) == WEFT_ERR_IO);
    CHECK(log == NULL);

    /* NULL/empty path selects the stderr sink (no file creation). */
    log = NULL;
    CHECK(weft_log_open(&log, NULL, NULL, 0) == WEFT_OK);
    CHECK(log != NULL);
    weft_log_close(log);
    log = NULL;
    CHECK(weft_log_open(&log, "", NULL, 0) == WEFT_OK);
    CHECK(log != NULL);
    weft_log_close(log);
    log = NULL;
    weft_log_close(NULL);

    /* Open a real file and write from multiple threads. */
    CHECK(weft_log_open(&log, path, errbuf, sizeof(errbuf)) == WEFT_OK);
    CHECK(log != NULL);
    if (!log)
        return;
    CHECK(weft_log_write(NULL, "ignored") == WEFT_ERR_INVALID);
    CHECK(weft_log_write(log, NULL) == WEFT_ERR_INVALID);
    CHECK(weft_log_write(log, "alpha %d %s", 1, "line") == WEFT_OK);

    for (i = 0; i < NTHREADS; i++) {
        args[i].log = log;
        args[i].id = i;
        atomic_init(&args[i].failures, 0);
        CHECK(pthread_create(&tids[i], NULL, log_writer_thread, &args[i]) ==
              0);
    }
    for (i = 0; i < NTHREADS; i++) {
        pthread_join(tids[i], NULL);
        CHECK(atomic_load(&args[i].failures) == 0);
    }
    weft_log_close(log);
    log = NULL;

    text = read_file_text(path, &text_len);
    CHECK(text != NULL);
    CHECK(text_len > 0);
    if (text) {
        CHECK_STR_CONTAINS(text, "alpha 1 line");
        CHECK_STR_CONTAINS(text, "thread-0-line-0");
        CHECK_STR_CONTAINS(text, "thread-7-line-24");
        CHECK(count_lines(text) == 1 + NTHREADS * 25);
        free(text);
    }
    unlink(path);
    rmdir(dir);
}

static void test_context_log_integration(void)
{
    char dir[512];
    char path[512];
    char badpath[512];
    weft_config cfg;
    weft_ctx *w;
    const char *err;
    char *text;
    size_t len = 0;

    if (!make_test_tmpdir(dir, sizeof(dir), "weft_ctxlog")) {
        CHECK(0);
        return;
    }
    snprintf(path, sizeof(path), "%s/weft.log", dir);
    snprintf(badpath, sizeof(badpath), "%s/missing/weft.log", dir);

    /* Invalid log_path fails weft_load with a readable error and does not
     * reach engine_init. */
    memset(&cfg, 0, sizeof(cfg));
    cfg.struct_size = sizeof(cfg);
    cfg.abi_version = WEFT_ABI_VERSION;
    cfg.log_path = badpath;
    mock_reset();
    w = weft_load(&cfg);
    CHECK(w == NULL);
    CHECK(mock_get_init_calls() == 0);
    err = weft_dlerror(NULL);
    CHECK(err != NULL);
    if (err) {
        CHECK(err[0] != '\0');
        CHECK_STR_CONTAINS(err, "log");
    }
    CHECK(weft_dlerror(NULL) == NULL);

    /* Valid log_path records diagnostics at runtime. */
    memset(&cfg, 0, sizeof(cfg));
    cfg.struct_size = sizeof(cfg);
    cfg.abi_version = WEFT_ABI_VERSION;
    cfg.log_path = path;
    mock_reset();
    w = weft_load(&cfg);
    CHECK(w != NULL);
    if (w) {
        CHECK(weft_unload(w) == WEFT_OK);
    }
    text = read_file_text(path, &len);
    CHECK(text != NULL);
    CHECK(len > 0);
    if (text) {
        CHECK_STR_CONTAINS(text, "weft_load");
        CHECK_STR_CONTAINS(text, "weft_unload");
        free(text);
    }
    unlink(path);

    /* Engine failure at init (e.g. engine log_path handling) is propagated. */
    memset(&cfg, 0, sizeof(cfg));
    cfg.struct_size = sizeof(cfg);
    cfg.abi_version = WEFT_ABI_VERSION;
    cfg.log_path = path;
    mock_reset();
    g_mock_init_status = WEFT_ERR_IO;
    g_mock_init_fail_with_out = 1;
    g_mock_error_text = "engine failed to open configured log";
    w = weft_load(&cfg);
    CHECK(w == NULL);
    CHECK(mock_get_init_calls() == 1);
    err = weft_dlerror(NULL);
    CHECK(err != NULL);
    if (err)
        CHECK_STR_CONTAINS(err, "engine failed to open configured log");
    CHECK(weft_dlerror(NULL) == NULL);
    unlink(path);
    rmdir(dir);
    mock_reset();
}

/* ------------------------------------------------------------------------- */
/* Thread-safety / reference counting tests                                  */
/* ------------------------------------------------------------------------- */

typedef struct {
    int id;
    int iterations;
    pthread_barrier_t *barrier;
    atomic_int failures;
} ref_arg;

static void *ref_hold_outer_thread(void *arg)
{
    ref_arg *a = (ref_arg *)arg;
    int i;

    pthread_barrier_wait(a->barrier);
    for (i = 0; i < a->iterations; i++) {
        weft_ctx *w = weft_load(NULL);
        if (!w) {
            atomic_fetch_add(&a->failures, 1);
            continue;
        }
        if (w->engine != (weft_engine *)(void *)&g_mock_token)
            atomic_fetch_add(&a->failures, 1);
        sched_yield();
        if (weft_unload(w) != WEFT_OK)
            atomic_fetch_add(&a->failures, 1);
    }
    return NULL;
}

static void *ref_cycle_thread(void *arg)
{
    ref_arg *a = (ref_arg *)arg;
    int i;

    pthread_barrier_wait(a->barrier);
    for (i = 0; i < a->iterations; i++) {
        weft_ctx *w = weft_load(NULL);
        if (!w) {
            atomic_fetch_add(&a->failures, 1);
            continue;
        }
        sched_yield();
        if (weft_unload(w) != WEFT_OK)
            atomic_fetch_add(&a->failures, 1);
    }
    return NULL;
}

static void test_concurrent_reference_counting(void)
{
    enum { NTHREADS = 8, ITERS = 100 };
    pthread_t tids[NTHREADS];
    ref_arg args[NTHREADS];
    pthread_barrier_t barrier;
    weft_ctx *outer;
    int i;

    /* With an outer reference held, engine init happens once and cleanup
     * happens only when the outer reference is released. */
    mock_reset();
    outer = weft_load(NULL);
    CHECK(outer != NULL);
    if (!outer)
        return;

    pthread_barrier_init(&barrier, NULL, NTHREADS);
    for (i = 0; i < NTHREADS; i++) {
        args[i].id = i;
        args[i].iterations = ITERS;
        args[i].barrier = &barrier;
        atomic_init(&args[i].failures, 0);
        CHECK(pthread_create(&tids[i], NULL, ref_hold_outer_thread,
                             &args[i]) == 0);
    }
    for (i = 0; i < NTHREADS; i++) {
        pthread_join(tids[i], NULL);
        CHECK(atomic_load(&args[i].failures) == 0);
    }
    pthread_barrier_destroy(&barrier);
    CHECK(mock_get_init_calls() == 1);
    CHECK(mock_get_cleanup_calls() == 0);
    CHECK(mock_get_live_engines() == 1);
    CHECK(weft_unload(outer) == WEFT_OK);
    CHECK(mock_get_cleanup_calls() == 1);
    CHECK(mock_get_live_engines() == 0);

    /* Without an outer reference, concurrent load/unload must remain
     * balanced and never crash. */
    mock_reset();
    pthread_barrier_init(&barrier, NULL, NTHREADS);
    for (i = 0; i < NTHREADS; i++) {
        args[i].id = i;
        args[i].iterations = ITERS;
        args[i].barrier = &barrier;
        atomic_init(&args[i].failures, 0);
        CHECK(pthread_create(&tids[i], NULL, ref_cycle_thread, &args[i]) ==
              0);
    }
    for (i = 0; i < NTHREADS; i++) {
        pthread_join(tids[i], NULL);
        CHECK(atomic_load(&args[i].failures) == 0);
    }
    pthread_barrier_destroy(&barrier);
    CHECK(mock_get_init_calls() > 0);
    CHECK(mock_get_init_calls() == mock_get_cleanup_calls());
    CHECK(mock_get_live_engines() == 0);
    mock_reset();
}

/* ------------------------------------------------------------------------- */
/* Task 2.3 red contract (design D1/D2): singleton config and stress cases   */
/* ------------------------------------------------------------------------- */

static void d1_init_cfg(weft_config *cfg, const char *libs, const char *log)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->struct_size = sizeof(*cfg);
    cfg->abi_version = WEFT_ABI_VERSION;
    cfg->dynarec = 0;
    cfg->trace = 0;
    cfg->exit_policy = WEFT_EXIT_LINUX;
    cfg->host_dispatch_signal = 0;
    cfg->guest_stack_size = 128u * 1024u;
    cfg->library_paths = libs;
    cfg->log_path = log;
}

static int d1_error_mentions_conflict(const char *err)
{
    if (err == NULL || err[0] == '\0')
        return 0;
    return strstr(err, "conflict") != NULL ||
           strstr(err, "mismatch") != NULL ||
           strstr(err, "config") != NULL ||
           strstr(err, "differ") != NULL ||
           strstr(err, "identical") != NULL ||
           strstr(err, "inconsistent") != NULL ||
           strstr(err, "\xe4\xb8\x8d\xe4\xb8\x80\xe8\x87\xb4") != NULL;
}

static void test_d1_singleton_config_conflict(void)
{
    char tmpdir[512];
    char log_path[1024];
    char log_path2[1024];
    char lib_a[256] = "/opt/weft/libA:/opt/weft/libB";
    char lib_a_copy[256];
    char lib_other[256] = "/opt/weft/libA:/opt/weft/libC";
    char log_copy[1024];
    weft_config cfg_a;
    weft_config cfg_b;
    weft_config bad;
    weft_ctx *w1;
    weft_ctx *w2;
    weft_ctx *w3;
    const char *err;

    if (!make_test_tmpdir(tmpdir, sizeof(tmpdir), "weft_ctx_d1")) {
        CHECK(0);
        return;
    }
    snprintf(log_path, sizeof(log_path), "%s/active.log", tmpdir);
    snprintf(log_path2, sizeof(log_path2), "%s/other.log", tmpdir);
    snprintf(lib_a_copy, sizeof(lib_a_copy), "%s", lib_a);
    snprintf(log_copy, sizeof(log_copy), "%s", log_path);

    d1_init_cfg(&cfg_a, lib_a, log_path);
    mock_reset();
    w1 = weft_load(&cfg_a);
    CHECK(w1 != NULL);
    if (!w1) {
        unlink(log_path);
        rmdir(tmpdir);
        return;
    }
    CHECK(mock_get_init_calls() == 1);

    /* Same configuration in different string buffers must deep-compare equal
     * and return the same active singleton handle with refcount incremented. */
    cfg_b = cfg_a;
    cfg_b.library_paths = lib_a_copy;
    cfg_b.log_path = log_copy;
    w2 = weft_load(&cfg_b);
    CHECK(w2 != NULL);
    CHECK(w2 == w1);
    CHECK(mock_get_init_calls() == 1);
    CHECK(mock_get_cleanup_calls() == 0);

    /* Every configuration field mismatch must be rejected with conflict
     * diagnostics while leaving the active context untouched. */
    {
        struct {
            const char *name;
            weft_config cfg;
        } variants[8];

        memset(variants, 0, sizeof(variants));
        variants[0].name = "dynarec";
        variants[0].cfg = cfg_a;
        variants[0].cfg.dynarec = 1;
        variants[1].name = "trace";
        variants[1].cfg = cfg_a;
        variants[1].cfg.trace = 1;
        variants[2].name = "exit_policy";
        variants[2].cfg = cfg_a;
        variants[2].cfg.exit_policy = WEFT_EXIT_RETURN_ERROR;
        variants[3].name = "host_dispatch_signal";
        variants[3].cfg = cfg_a;
        variants[3].cfg.host_dispatch_signal = 1;
        variants[4].name = "guest_stack_size";
        variants[4].cfg = cfg_a;
        variants[4].cfg.guest_stack_size = 256u * 1024u;
        variants[5].name = "library_paths";
        variants[5].cfg = cfg_a;
        variants[5].cfg.library_paths = lib_other;
        variants[6].name = "log_path";
        variants[6].cfg = cfg_a;
        variants[6].cfg.log_path = log_path2;
        variants[7].name = "log_path_null";
        variants[7].cfg = cfg_a;
        variants[7].cfg.log_path = NULL;

        for (size_t i = 0; i < sizeof(variants) / sizeof(variants[0]); i++) {
            weft_ctx *bad_ctx;
            weft_dlapi_error_clear(NULL);
            bad_ctx = weft_load(&variants[i].cfg);
            if (bad_ctx != NULL) {
                fprintf(stderr,
                        "runtime_context D1 RED: conflicting config (%s) was "
                        "accepted\n", variants[i].name);
                weft_unload(bad_ctx);
            }
            CHECK(bad_ctx == NULL);
            err = weft_dlerror(NULL);
            if (!d1_error_mentions_conflict(err)) {
                fprintf(stderr,
                        "runtime_context D1 RED: config conflict (%s) error "
                        "missing/readable: %s\n",
                        variants[i].name, err ? err : "<null>");
                g_failures++;
            }
            CHECK(weft_ctx_is_live(w1) == 1);
            CHECK(mock_get_init_calls() == 1);
            CHECK(mock_get_cleanup_calls() == 0);
        }
    }

    /* Release both references; final unload destroys the engine once and
     * allows reload with a different configuration. */
    CHECK(weft_unload(w1) == WEFT_OK);
    if (w2 && w2 != w1)
        CHECK(weft_unload(w2) == WEFT_OK);
    else
        CHECK(weft_unload(w2) == WEFT_OK);
    CHECK(mock_get_cleanup_calls() == 1);
    CHECK(mock_get_live_engines() == 0);

    {
        weft_config newcfg;
        d1_init_cfg(&newcfg, NULL, NULL);
        newcfg.dynarec = 1;
        mock_reset();
        w3 = weft_load(&newcfg);
        CHECK(w3 != NULL);
        if (w3) {
            CHECK(mock_get_init_calls() == 1);
            pthread_mutex_lock(&g_mock_mu);
            CHECK(g_last_cfg_valid == 1);
            CHECK(g_last_cfg.dynarec == 1);
            pthread_mutex_unlock(&g_mock_mu);
            CHECK(weft_unload(w3) == WEFT_OK);
            CHECK(mock_get_cleanup_calls() == 1);
            CHECK(mock_get_live_engines() == 0);
        }
    }

    unlink(log_path);
    unlink(log_path2);
    rmdir(tmpdir);
    mock_reset();
}

static void test_d1_reload_clears_stale_error(void)
{
    weft_ctx *w;
    weft_ctx *w2;
    weft_ctx *w3;

    mock_reset();
    w = weft_load(NULL);
    CHECK(w != NULL);
    if (!w)
        return;
    /* Pending error keyed by the persistent singleton handle address must be
     * cleared by a successful reload so it does not leak into the new
     * instance. */
    CHECK(weft_error_set(w, "stale-before-unload") == WEFT_OK);
    CHECK(weft_unload(w) == WEFT_OK);

    w2 = weft_load(NULL);
    CHECK(w2 != NULL);
    if (w2) {
        CHECK(weft_ctx_is_live(w2) == 1);
        CHECK(weft_error_peek(w2) == NULL);
        CHECK(weft_dlerror(w2) == NULL);

        /* A successful attach load also clears a pending error on the
         * currently active singleton context (same key). */
        CHECK(weft_error_set(w2, "pending-active-error") == WEFT_OK);
        CHECK(weft_error_peek(w2) != NULL);
        w3 = weft_load(NULL);
        CHECK(w3 != NULL);
        if (w3) {
            CHECK(w3 == w2);
            CHECK(weft_dlerror(w2) == NULL);
            CHECK(weft_unload(w3) == WEFT_OK);
        }
        CHECK(weft_unload(w2) == WEFT_OK);
    }
    mock_reset();
}

static int d1_long_cycle_child(void)
{
    enum { CYCLES = 4200 };
    const size_t max_growth = 512u * 1024u;
    struct mallinfo2 m0, m1;
    int i;
    int bad_live = 0;
    int bad_unload = 0;
    int first_bad_live = -1;
    weft_ctx *handles[CYCLES];
    size_t delta;
    int rc = 0;

    alarm(40);

    /* 1. Sequential load/unload cycles: retired ctx payload must not grow
     * without bound. */
    m0 = mallinfo2();
    for (i = 0; i < CYCLES; i++) {
        weft_ctx *w = weft_load(NULL);
        if (!w) {
            fprintf(stderr,
                    "runtime_context D1 RED: weft_load failed at sequential "
                    "cycle %d\n", i);
            rc = 20;
            break;
        }
        if (!weft_ctx_is_live(w)) {
            if (first_bad_live < 0)
                first_bad_live = i;
            bad_live++;
        }
        if (weft_unload(w) != WEFT_OK)
            bad_unload++;
    }
    m1 = mallinfo2();
    delta = m1.uordblks >= m0.uordblks ? m1.uordblks - m0.uordblks : 0;
    if (first_bad_live >= 0) {
        fprintf(stderr,
                "runtime_context D1 RED: live-slot table exhausted / false "
                "success at sequential cycle %d (%d bad live checks)\n",
                first_bad_live, bad_live);
        rc = 21;
    }
    if (bad_unload) {
        fprintf(stderr,
                "runtime_context D1 RED: %d sequential unload failures\n",
                bad_unload);
        rc = 22;
    }
    if (delta > max_growth) {
        fprintf(stderr,
                "runtime_context D1 RED: %d sequential cycles grew heap by "
                "%zu bytes (g_retired_ctxs/per-cycle state leak)\n",
                CYCLES, delta);
        rc = 23;
    }

    /* 2. 4200 simultaneous singleton references exceed the old 4096 live-slot
     * table: every returned handle must be live and all unloads must succeed. */
    memset(handles, 0, sizeof(handles));
    bad_live = 0;
    bad_unload = 0;
    first_bad_live = -1;
    m0 = mallinfo2();
    for (i = 0; i < CYCLES; i++) {
        handles[i] = weft_load(NULL);
        if (!handles[i]) {
            fprintf(stderr,
                    "runtime_context D1 RED: weft_load returned NULL at "
                    "simultaneous load %d\n", i);
            rc = 24;
            break;
        }
        if (!weft_ctx_is_live(handles[i])) {
            if (first_bad_live < 0)
                first_bad_live = i;
            bad_live++;
        }
    }
    m1 = mallinfo2();
    delta = m1.uordblks >= m0.uordblks ? m1.uordblks - m0.uordblks : 0;
    if (first_bad_live >= 0) {
        fprintf(stderr,
                "runtime_context D1 RED: live-slot table exhausted at "
                "simultaneous load %d (%d handles not live / false success)\n",
                first_bad_live, bad_live);
        rc = 25;
    }
    if (delta > max_growth) {
        fprintf(stderr,
                "runtime_context D1 RED: 4200 singleton loads grew heap by "
                "%zu bytes instead of sharing one handle\n", delta);
        rc = 26;
    }
    for (i = 0; i < CYCLES; i++) {
        if (handles[i] && weft_unload(handles[i]) != WEFT_OK)
            bad_unload++;
    }
    if (bad_unload) {
        fprintf(stderr,
                "runtime_context D1 RED: %d simultaneous unload failures\n",
                bad_unload);
        rc = 27;
    }
    _exit(rc);
}

static void test_d1_singleton_long_cycles(void)
{
    pid_t pid;
    int status = 0;
    int rc;

    fflush(NULL);
    pid = fork();
    if (pid < 0) {
        CHECK(0);
        return;
    }
    if (pid == 0)
        d1_long_cycle_child();
    if (waitpid(pid, &status, 0) != pid) {
        CHECK(0);
        return;
    }
    rc = WIFEXITED(status) ? WEXITSTATUS(status)
                           : (WIFSIGNALED(status) ? 128 + WTERMSIG(status) : -1);
    if (!(WIFEXITED(status) && WEXITSTATUS(status) == 0)) {
        fprintf(stderr,
                "runtime_context D1 RED: singleton/live-slot stress child "
                "failed (status exit=%d signal=%d)\n",
                WIFEXITED(status) ? WEXITSTATUS(status) : -1,
                WIFSIGNALED(status) ? WTERMSIG(status) : 0);
    }
    (void)rc;
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

/* ------------------------------------------------------------------------- */
/* ABI handshake probe (engine side; deterministic mock engine)              */
/* ------------------------------------------------------------------------- */

static const char *d2_repo_root(void)
{
    static char root[1024];
    static int ready = 0;

    if (!ready) {
        const char *file = __FILE__;
        const char *marker = strstr(file, "/tests/unit/runtime/");
        if (file[0] == '/' && marker != NULL) {
            size_t len = (size_t)(marker - file);
            if (len >= sizeof(root))
                len = sizeof(root) - 1;
            memcpy(root, file, len);
            root[len] = '\0';
        } else {
            snprintf(root, sizeof(root), ".");
        }
        ready = 1;
    }
    return root;
}

static void test_d2_abi_version_handshake_contract(void)
{
    char tmpdir[512];
    char probe_src[1200];
    char probe_bin[1024];
    char engine_lib[1024];
    char cmd[4096];
    const char *root = d2_repo_root();
    int rc;

    if (!make_test_tmpdir(tmpdir, sizeof(tmpdir), "weft_ctx_abi_d2")) {
        g_failures++;
        return;
    }
    snprintf(probe_bin, sizeof(probe_bin), "%s/engine_config_probe", tmpdir);
    snprintf(probe_src, sizeof(probe_src),
             "%s/tests/fixtures/mock_engine/engine_config_probe.c", root);
    snprintf(engine_lib, sizeof(engine_lib), "%s/libweft-engine.so",
             g_context_dir);
    snprintf(cmd, sizeof(cmd),
             "cc -std=gnu11 -O0 -g -I'%s/include' -I'%s/src' "
             "'%s' -ldl -o '%s'",
             root, root, probe_src, probe_bin);
    rc = system(cmd);
    CHECK(rc == 0);
    if (rc == 0) {
        snprintf(cmd, sizeof(cmd), "'%s' '%s' '%zu' '%u'", probe_bin,
                 engine_lib, sizeof(weft_engine_config),
                 (unsigned)WEFT_ABI_VERSION);
        rc = system(cmd);
        CHECK(rc == 0);
    }
    mock_remove_tree(tmpdir);
}

int main(void)
{
    const char *ctxdir = getenv("WEFT_CONTEXT_DIR");

    if (!ctxdir || !ctxdir[0])
        return bootstrap_context_harness();
    if (!bind_mock_engine_controls()) {
        fprintf(stderr, "runtime_context: cannot bind mock engine controls\n");
        return 2;
    }

    test_default_config_and_forwarding();
    test_invalid_configs();
    test_config_abi_handshake_rejects();
    test_reference_counting_and_stale_handles();
    test_engine_init_failures();
    test_error_module();
    test_concurrent_error_tls_isolation();
    test_log_module();
    test_context_log_integration();
    test_concurrent_reference_counting();
    test_d1_singleton_config_conflict();
    test_d1_reload_clears_stale_error();
    test_d1_singleton_long_cycles();
    test_d2_abi_version_handshake_contract();

    if (g_failures != 0) {
        fprintf(stderr, "runtime_context: %d/%d checks failed\n", g_failures,
                g_checks);
        return 1;
    }
    printf("runtime_context: %d checks passed\n", g_checks);
    return 0;
}
