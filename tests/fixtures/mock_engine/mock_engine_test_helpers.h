/*
 * Shared runtime helpers for task 2.1 mock-engine red tests.
 *
 * Static inline/static functions only; each test binary includes this header
 * directly from tests/unit/... via a relative path. No CMake changes are
 * required: mock shared objects are compiled at test time with the system cc.
 */
#ifndef WEFT_MOCK_ENGINE_TEST_HELPERS_H
#define WEFT_MOCK_ENGINE_TEST_HELPERS_H

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static const char *mock_repo_root(void)
{
    static char root[1024];
    static int ready = 0;

    if (!ready) {
        const char *file = __FILE__;
        const char *marker = strstr(file, "/tests/fixtures/mock_engine/");
        if (marker == NULL)
            marker = strstr(file, "/tests/");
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

static int mock_find_build_file(const char *name, char *out, size_t outcap)
{
    const char *env = getenv("WEFT_BUILD_DIR");
    const char *root = mock_repo_root();
    char candidates[6][1024];
    int i;

    if (env && env[0])
        snprintf(candidates[0], sizeof(candidates[0]), "%s/%s", env, name);
    else
        candidates[0][0] = '\0';
    snprintf(candidates[1], sizeof(candidates[1]), "./%s", name);
    snprintf(candidates[2], sizeof(candidates[2]), "build/%s", name);
    snprintf(candidates[3], sizeof(candidates[3]), "build-clean/%s", name);
    snprintf(candidates[4], sizeof(candidates[4]), "%s/build/%s", root, name);
    snprintf(candidates[5], sizeof(candidates[5]), "%s/build-clean/%s", root,
             name);
    for (i = 0; i < 6; i++) {
        if (candidates[i][0] && access(candidates[i], R_OK) == 0) {
            snprintf(out, outcap, "%s", candidates[i]);
            return 1;
        }
    }
    return 0;
}

static int mock_make_tmpdir(const char *prefix, char *out, size_t outcap)
{
    const char *base = getenv("TMPDIR");
    int n;

    if (base == NULL || base[0] == '\0')
        base = "/tmp";
    n = snprintf(out, outcap, "%s/%s.XXXXXX", base, prefix);
    if (n <= 0 || (size_t)n >= outcap)
        return 0;
    return mkdtemp(out) != NULL;
}

static void mock_remove_tree(const char *path)
{
    struct stat st;
    if (path == NULL || path[0] == '\0')
        return;
    if (lstat(path, &st) == 0 && S_ISDIR(st.st_mode)) {
        DIR *d = opendir(path);
        if (d != NULL) {
            struct dirent *e;
            while ((e = readdir(d)) != NULL) {
                char child[1024];
                if (strcmp(e->d_name, ".") == 0 ||
                    strcmp(e->d_name, "..") == 0)
                    continue;
                if (snprintf(child, sizeof(child), "%s/%s", path, e->d_name) <
                    (int)sizeof(child))
                    mock_remove_tree(child);
            }
            closedir(d);
        }
        rmdir(path);
    } else {
        unlink(path);
    }
}

static int mock_copy_file(const char *src, const char *dst)
{
    int in = open(src, O_RDONLY);
    int out;
    char buf[64 * 1024];
    ssize_t n;

    if (in < 0)
        return -1;
    out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0755);
    if (out < 0) {
        close(in);
        return -1;
    }
    while ((n = read(in, buf, sizeof(buf))) > 0) {
        ssize_t off = 0;
        while (off < n) {
            ssize_t w = write(out, buf + off, (size_t)(n - off));
            if (w <= 0) {
                close(in);
                close(out);
                return -1;
            }
            off += w;
        }
    }
    close(in);
    if (n < 0) {
        close(out);
        return -1;
    }
    if (close(out) != 0)
        return -1;
    return 0;
}

static int mock_run_cmd(const char *fmt, ...)
{
    char cmd[8192];
    va_list ap;
    int rc;

    va_start(ap, fmt);
    vsnprintf(cmd, sizeof(cmd), fmt, ap);
    va_end(ap);
    rc = system(cmd);
    return rc;
}

static int mock_compile_shared(const char *src, const char *out,
                               const char *extra_flags)
{
    const char *root = mock_repo_root();
    return mock_run_cmd(
        "cc -std=gnu11 -O0 -g -shared -fPIC -D_GNU_SOURCE -I'%s/include' "
        "-I'%s/src' %s '%s' -o '%s'",
        root, root, extra_flags ? extra_flags : "", src, out);
}

static int mock_wait_child(pid_t pid, int timeout_ms)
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
        long long elapsed_ms =
            (long long)(now.tv_sec - start.tv_sec) * 1000LL +
            (long long)(now.tv_nsec - start.tv_nsec) / 1000000LL;
        if (elapsed_ms >= timeout_ms) {
            kill(pid, SIGKILL);
            (void)waitpid(pid, &status, 0);
            return -2;
        }
        {
            struct timespec ts = {0, 5 * 1000 * 1000};
            nanosleep(&ts, NULL);
        }
    }
}

static int mock_status_ok(int status)
{
    return status >= 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

/*
 * Fork + exec this test binary in a controlled child mode with an optional
 * LD_PRELOAD library. This is used by task 2.1 tests that must interpose
 * dlopen inside shared libraries; the test executable itself is built with
 * hidden visibility, so only a startup LD_PRELOAD object reliably interposes.
 */
static int mock_touch_file(const char *path)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0)
        return -1;
    close(fd);
    return 0;
}

static int mock_run_self_mode(const char *mode, const char *dir,
                              const char *backup, const char *flag_file,
                              const char *preload_so, int timeout_ms)
{
    pid_t pid = fork();

    if (pid < 0)
        return -1;
    if (pid == 0) {
        if (mode)
            setenv("WEFT_D2_MODE", mode, 1);
        if (dir)
            setenv("WEFT_D2_DIR", dir, 1);
        if (backup)
            setenv("WEFT_D2_ENGINE_BACKUP", backup, 1);
        if (flag_file)
            setenv("WEFT_D2_FAIL_ENGINE_FLAG", flag_file, 1);
        if (preload_so)
            setenv("LD_PRELOAD", preload_so, 1);
        execl("/proc/self/exe", "weft-unit-test", (char *)NULL);
        _exit(127);
    }
    return mock_wait_child(pid, timeout_ms);
}

#endif /* WEFT_MOCK_ENGINE_TEST_HELPERS_H */
