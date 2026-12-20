/*
 * Task 6.8 exit/cleanup stress fixture.
 *
 * Exercises the real embedded engine through libweft.so with the x86_64 guest
 * fixture from tests/initial/suites/exit/guest_exit.c:
 *   1. concurrent guest exit vs slow atexit cleanup (known-red until 6.9:
 *      the second exit must not truncate in-progress process cleanup);
 *   2. repeated concurrent __cxa_finalize(NULL) over mixed per-ELF/context
 *      cleanup lists (regression guard for duplicate execution/list races).
 *
 * Each scenario runs in a forked child with its own process group and bounded
 * timeout; temporary files live under TMPDIR and are removed on exit.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef WEFT_TEST_SKIP_RETURN_CODE
#define WEFT_TEST_SKIP_RETURN_CODE 77
#endif

#include "weft.h"

static int g_failures = 0;
static int g_passes = 0;

static long stress_rounds(void)
{
    const char *v = getenv("WEFT_STRESS_ITERS");
    long n;

    if (v == NULL || v[0] == '\0')
        return 40;
    n = strtol(v, NULL, 10);
    if (n <= 0)
        return 1;
    if (n > 500)
        return 500;
    return n;
}

static int find_repo_root(char *out, size_t cap)
{
    const char *file = __FILE__;
    const char *marker = strstr(file, "/tests/stress/exit/");
    size_t len;

    if (marker == NULL || file[0] != '/')
        return 0;
    len = (size_t)(marker - file);
    if (len + 1 > cap)
        return 0;
    memcpy(out, file, len);
    out[len] = '\0';
    return 1;
}

static int read_file(const char *path, char *out, size_t cap)
{
    int fd = open(path, O_RDONLY);
    ssize_t n;

    if (fd < 0)
        return -1;
    n = read(fd, out, cap - 1);
    close(fd);
    if (n < 0)
        return -1;
    out[n] = '\0';
    return (int)n;
}

static int wait_child(pid_t pid, int timeout_ms)
{
    struct timespec start, now;
    int status = 0;

    clock_gettime(CLOCK_MONOTONIC, &start);
    for (;;) {
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid)
            return status;
        if (r < 0)
            return -1;
        clock_gettime(CLOCK_MONOTONIC, &now);
        if ((now.tv_sec - start.tv_sec) * 1000 +
                (now.tv_nsec - start.tv_nsec) / 1000000 >= timeout_ms) {
            kill(-pid, SIGKILL);
            kill(pid, SIGKILL);
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
                ;
            return -2;
        }
        {
            struct timespec ts = {0, 5 * 1000 * 1000};
            nanosleep(&ts, NULL);
        }
    }
}

struct weft_api {
    void *lib;
    weft_ctx *(*load)(const weft_config *);
    int (*unload)(weft_ctx *);
    void *(*dlopen_fn)(weft_ctx *, const char *, int);
    void *(*dlsym_sig)(weft_ctx *, void *, const char *, const char *);
    const char *(*dlerror_fn)(weft_ctx *);
};

static int load_weft_api(struct weft_api *api, const char *root)
{
    char path[PATH_MAX];
    const char *envp = getenv("WEFT_LIBWEFT");
    const char *cands[6];
    int n = 0;

    memset(api, 0, sizeof(*api));
    if (envp != NULL && envp[0] != '\0')
        cands[n++] = envp;
    snprintf(path, sizeof(path), "%s/build/libweft.so", root);
    cands[n++] = path;
    cands[n++] = "./libweft.so";
    cands[n++] = "build/libweft.so";
    cands[n++] = "../libweft.so";
    cands[n] = NULL;
    for (int i = 0; cands[i] != NULL; i++) {
        api->lib = dlopen(cands[i], RTLD_NOW | RTLD_LOCAL);
        if (api->lib != NULL)
            break;
    }
    if (api->lib == NULL)
        return 0;
    api->load = (weft_ctx *(*)(const weft_config *))dlsym(api->lib,
                                                          "weft_load");
    api->unload = (int (*)(weft_ctx *))dlsym(api->lib, "weft_unload");
    api->dlopen_fn = (void *(*)(weft_ctx *, const char *, int))dlsym(
        api->lib, "weft_dlopen");
    api->dlsym_sig = (void *(*)(weft_ctx *, void *, const char *,
                                const char *))dlsym(
        api->lib, "weft_dlsym_with_signature");
    api->dlerror_fn = (const char *(*)(weft_ctx *))dlsym(api->lib,
                                                         "weft_dlerror");
    if (!api->load || !api->unload || !api->dlopen_fn || !api->dlsym_sig ||
        !api->dlerror_fn) {
        dlclose(api->lib);
        memset(api, 0, sizeof(*api));
        return 0;
    }
    return 1;
}

static struct weft_api g_api;

static int probe_engine_available(struct weft_api *api, char *reason,
                                  size_t cap)
{
    weft_ctx *w;

    if (api->load == NULL || api->unload == NULL) {
        snprintf(reason, cap, "libweft-engine.so not available (no API)");
        return 0;
    }
    w = api->load(NULL);
    if (w == NULL) {
        const char *err =
            api->dlerror_fn != NULL ? api->dlerror_fn(NULL) : NULL;
        snprintf(reason, cap, "libweft-engine.so not available%s%s",
                 (err != NULL && err[0] != '\0') ? ": " : "",
                 (err != NULL && err[0] != '\0') ? err : "");
        return 0;
    }
    if (api->unload(w) != WEFT_OK) {
        snprintf(reason, cap,
                 "libweft-engine.so not available (probe unload failed)");
        return 0;
    }
    return 1;
}

static void *resolve_stub(weft_ctx *w, void *h, const char *name,
                          const char *sig)
{
    return g_api.dlsym_sig(w, h, name, sig);
}

static int compile_guest(const char *root, const char *guest_out)
{
    char cmd[PATH_MAX * 3];
    char src[PATH_MAX];

    snprintf(src, sizeof(src), "%s/tests/initial/suites/exit/guest_exit.c",
             root);
    if (access(src, R_OK) != 0)
        return -1;
    snprintf(cmd, sizeof(cmd),
             "zig cc -target x86_64-linux-gnu -shared -fPIC -O2 -o '%s' "
             "'%s' >/dev/null 2>&1",
             guest_out, src);
    return system(cmd) == 0 ? 0 : -1;
}

static int child_cleanup_race(const char *guest_so, const char *marker)
{
    weft_ctx *w = g_api.load(NULL);
    void *h;
    void (*fn)(int, const char *);

    if (w == NULL)
        return 90;
    h = g_api.dlopen_fn(w, guest_so, RTLD_NOW);
    if (h == NULL) {
        fprintf(stderr, "dlopen failed: %s\n",
                g_api.dlerror_fn(w) ? g_api.dlerror_fn(w) : "(null)");
        return 91;
    }
    fn = (void (*)(int, const char *))resolve_stub(
        w, h, "exit_two_threads_race", "vFip");
    if (fn == NULL)
        return 92;
    fn(500, marker);
    return 93;
}

static int child_finalize_rounds(const char *guest_so, const char *marker)
{
    weft_ctx *w = g_api.load(NULL);
    void *h;
    void (*fn)(int, int, const char *);
    void (*fn_mod)(int, int, const char *);
    long rounds = stress_rounds();

    if (w == NULL)
        return 90;
    h = g_api.dlopen_fn(w, guest_so, RTLD_NOW);
    if (h == NULL)
        return 91;
    fn = (void (*)(int, int, const char *))resolve_stub(
        w, h, "cxa_finalize_threads", "vFiip");
    fn_mod = (void (*)(int, int, const char *))resolve_stub(
        w, h, "cxa_finalize_while_register", "vFiip");
    if (fn == NULL || fn_mod == NULL)
        return 92;
    for (long r = 0; r < rounds; r++) {
        char buf[128];
        int n;
        (void)unlink(marker);
        fn(8, 16, marker);
        n = read_file(marker, buf, sizeof(buf));
        if (n != 32) {
            fprintf(stderr,
                    "finalize round %ld: expected 32 callbacks, got %d\n",
                    r, n);
            return 94;
        }
        for (int i = 0; i < n; i++) {
            if (buf[i] != 'R') {
                fprintf(stderr,
                        "finalize round %ld: unexpected marker byte %d\n",
                        r, (unsigned char)buf[i]);
                return 95;
            }
        }
    }
    for (long r = 0; r < rounds; r++) {
        char buf[256];
        int n;
        (void)unlink(marker);
        fn_mod(8, 16, marker);
        n = read_file(marker, buf, sizeof(buf));
        if (n != 128) {
            fprintf(stderr,
                    "register/finalize round %ld: expected 128 callbacks, got "
                    "%d\n", r, n);
            return 96;
        }
        for (int i = 0; i < n; i++) {
            if (buf[i] != 'R') {
                fprintf(stderr,
                        "register/finalize round %ld: unexpected marker byte "
                        "%d\n", r, (unsigned char)buf[i]);
                return 97;
            }
        }
    }
    return 0;
}

int main(void)
{
#if defined(__SANITIZE_THREAD__) && __SANITIZE_THREAD__
    /* The guest cleanup path loads the unsanitized box64 engine; its signal
     * handler is incompatible with the TSan signal interceptor (DEADLYSIGNAL
     * in my_box64signalhandler). Run this real-engine probe under ASan+UBSan
     * and plain builds; the pure-Weft fork/atexit stress fixture provides
     * instrumented TSan coverage. */
    printf("[SKIP] exit.stress.cleanup: TSan runtime cannot coexist with "
           "unsanitized box64 guest signal/exit path; covered by ASan+UBSan "
           "and plain runs plus the pure-Weft mock-engine "
           "stress_exit_fork_atexit_core fixture under TSan\n");
    return WEFT_TEST_SKIP_RETURN_CODE;
#endif
    char root[PATH_MAX];
    char tmp_template[PATH_MAX];
    char *tmpdir;
    char guest_so[PATH_MAX];
    char marker[PATH_MAX];
    const char *base;
    pid_t pid;
    int status;
    char skip_reason[512];

    if (!find_repo_root(root, sizeof(root))) {
        printf("[FAIL] exit.stress.cleanup: cannot locate repo root\n");
        return 1;
    }
    if (!load_weft_api(&g_api, root)) {
        printf("[SKIP] exit.stress.cleanup: libweft.so/engine not available\n");
        return WEFT_TEST_SKIP_RETURN_CODE;
    }
    if (!probe_engine_available(&g_api, skip_reason, sizeof(skip_reason))) {
        printf("[SKIP] exit.stress.cleanup: %s\n", skip_reason);
        dlclose(g_api.lib);
        return WEFT_TEST_SKIP_RETURN_CODE;
    }
    if (system("command -v zig >/dev/null 2>&1") != 0) {
        printf("[SKIP] exit.stress.cleanup: zig not available\n");
        dlclose(g_api.lib);
        return WEFT_TEST_SKIP_RETURN_CODE;
    }
    base = getenv("TMPDIR");
    if (base == NULL || base[0] == '\0')
        base = "/tmp";
    snprintf(tmp_template, sizeof(tmp_template),
             "%s/weft-exit-stress.XXXXXX", base);
    tmpdir = mkdtemp(tmp_template);
    if (tmpdir == NULL) {
        printf("[FAIL] exit.stress.cleanup: mkdtemp failed: %s\n",
               strerror(errno));
        dlclose(g_api.lib);
        return 1;
    }
    snprintf(guest_so, sizeof(guest_so), "%s/guest_exit.so", tmpdir);
    snprintf(marker, sizeof(marker), "%s/marker", tmpdir);
    if (compile_guest(root, guest_so) != 0) {
        printf("[FAIL] exit.stress.cleanup: failed to compile guest fixture\n");
        rmdir(tmpdir);
        dlclose(g_api.lib);
        return 1;
    }

    (void)unlink(marker);
    fflush(NULL);
    pid = fork();
    if (pid == 0) {
        (void)setpgid(0, 0);
        _exit(child_cleanup_race(guest_so, marker));
    }
    (void)setpgid(pid, pid);
    status = wait_child(pid, 10000);
    if (status == -2) {
        printf("[FAIL] exit.stress.cleanup_race: timed out\n");
        g_failures++;
    } else if (status < 0 || !WIFEXITED(status) ||
               WEXITSTATUS(status) != 42) {
        printf("[FAIL] exit.stress.cleanup_race: child status=0x%x (expected "
               "exit 42)\n", status);
        g_failures++;
    } else {
        char buf[64];
        int n = read_file(marker, buf, sizeof(buf));
        if (n < 0 || strcmp(buf, "SE") != 0) {
            printf("[FAIL] exit.stress.cleanup_race: cleanup marker expected "
                   "'SE', got '%s'\n", n >= 0 ? buf : "(missing)");
            g_failures++;
        } else {
            printf("[PASS] exit.stress.cleanup_race: concurrent exit did not "
                   "truncate in-flight cleanup\n");
            g_passes++;
        }
    }

    (void)unlink(marker);
    fflush(NULL);
    pid = fork();
    if (pid == 0) {
        (void)setpgid(0, 0);
        _exit(child_finalize_rounds(guest_so, marker));
    }
    (void)setpgid(pid, pid);
    status = wait_child(pid, 30000);
    if (status == -2) {
        printf("[FAIL] exit.stress.finalize_threads: timed out\n");
        g_failures++;
    } else if (status < 0 || !WIFEXITED(status) ||
               WEXITSTATUS(status) != 0) {
        printf("[FAIL] exit.stress.finalize_threads: child failed/status=0x%x\n",
               status);
        g_failures++;
    } else {
        printf("[PASS] exit.stress.finalize_threads: %ld rounds of concurrent "
               "per-ELF/global finalize exact-once\n", stress_rounds());
        g_passes++;
    }

    unlink(guest_so);
    unlink(marker);
    rmdir(tmpdir);
    dlclose(g_api.lib);
    return g_failures == 0 ? 0 : 1;
}
