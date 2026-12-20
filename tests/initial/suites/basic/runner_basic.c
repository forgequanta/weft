/*
 * Basic end-to-end host runner for Weft.
 *
 * Each case runs in a forked child; the parent checks normal exit status,
 * termination signal, and file-descriptor count stability.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "common.h"
#include "weft.h"

typedef int (*case_fn)(const char *guest_so);

static int count_open_fds(void)
{
    DIR *dir = opendir("/proc/self/fd");
    struct dirent *ent;
    int count = 0;

    if (dir == NULL) {
        return -1;
    }
    while ((ent = readdir(dir)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) {
            continue;
        }
        count++;
    }
    closedir(dir);
    return count;
}

static int case_done(void)
{
    return weft_test_failures == 0 ? 0 : 1;
}

static int case_load_unload(const char *guest_so)
{
    int fds_before;
    weft_ctx *w;

    (void)guest_so;
    fds_before = count_open_fds();
    w = weft_load(NULL);
    ASSERT_NOT_NULL(w, "basic.load_unload");
    if (w == NULL) {
        return case_done();
    }
    ASSERT_EQ(weft_unload(w), WEFT_OK, "basic.load_unload");
    ASSERT_EQ(count_open_fds(), fds_before, "basic.load_unload.fd_leak");
    return case_done();
}

static int case_hello(const char *guest_so)
{
    weft_ctx *w;
    void *h;
    void *sym;
    const char *(*hello_fn)(void);
    const char *result;

    w = weft_load(NULL);
    ASSERT_NOT_NULL(w, "basic.hello");
    if (w == NULL) {
        return case_done();
    }
    h = weft_dlopen(w, guest_so, RTLD_NOW);
    ASSERT_NOT_NULL(h, "basic.hello");
    if (h == NULL) {
        weft_unload(w);
        return case_done();
    }
    sym = weft_dlsym_with_signature(w, h, "hello", "pFv");
    ASSERT_NOT_NULL(sym, "basic.hello.signature");
    if (sym != NULL) {
        hello_fn = (const char *(*)(void))sym;
        result = hello_fn();
        ASSERT_NOT_NULL(result, "basic.hello.result");
        if (result != NULL) {
            ASSERT_STREQ(result, "hello from x86_64", "basic.hello.result");
        }
    }
    ASSERT_EQ(weft_dlclose(w, h), WEFT_OK, "basic.hello");
    ASSERT_EQ(weft_unload(w), WEFT_OK, "basic.hello");
    return case_done();
}

static int case_add(const char *guest_so)
{
    weft_ctx *w;
    void *h;
    void *sym;
    int (*add_fn)(int, int);

    w = weft_load(NULL);
    ASSERT_NOT_NULL(w, "basic.add");
    if (w == NULL) {
        return case_done();
    }
    h = weft_dlopen(w, guest_so, RTLD_NOW);
    ASSERT_NOT_NULL(h, "basic.add");
    if (h == NULL) {
        weft_unload(w);
        return case_done();
    }
    sym = weft_dlsym_with_signature(w, h, "add", "iFii");
    ASSERT_NOT_NULL(sym, "basic.add.signature");
    if (sym != NULL) {
        add_fn = (int (*)(int, int))sym;
        ASSERT_EQ(add_fn(20, 22), 42, "basic.add.result");
        ASSERT_EQ(add_fn(-7, 7), 0, "basic.add.result");
    }
    ASSERT_EQ(weft_dlclose(w, h), WEFT_OK, "basic.add");
    ASSERT_EQ(weft_unload(w), WEFT_OK, "basic.add");
    return case_done();
}

static int case_string_ownership(const char *guest_so)
{
    weft_ctx *w;
    void *h;
    void *dup_sym;
    void *free_sym;
    char *(*dup_fn)(const char *);
    void (*free_fn)(char *);
    char *dup;

    w = weft_load(NULL);
    ASSERT_NOT_NULL(w, "basic.string_ownership");
    if (w == NULL) {
        return case_done();
    }
    h = weft_dlopen(w, guest_so, RTLD_NOW);
    ASSERT_NOT_NULL(h, "basic.string_ownership");
    if (h == NULL) {
        weft_unload(w);
        return case_done();
    }
    dup_sym = weft_dlsym_with_signature(w, h, "dup_str", "pFp");
    free_sym = weft_dlsym_with_signature(w, h, "free_str", "vFp");
    ASSERT_NOT_NULL(dup_sym, "basic.string_ownership.dup_str");
    ASSERT_NOT_NULL(free_sym, "basic.string_ownership.free_str");
    if (dup_sym != NULL && free_sym != NULL) {
        dup_fn = (char *(*)(const char *))dup_sym;
        free_fn = (void (*)(char *))free_sym;
        dup = dup_fn("weft guest string");
        ASSERT_NOT_NULL(dup, "basic.string_ownership.dup");
        if (dup != NULL) {
            ASSERT_STREQ(dup, "weft guest string", "basic.string_ownership.content");
            free_fn(dup);
        }
    }
    ASSERT_EQ(weft_dlclose(w, h), WEFT_OK, "basic.string_ownership");
    ASSERT_EQ(weft_unload(w), WEFT_OK, "basic.string_ownership");
    return case_done();
}

static int case_errno_boundary(const char *guest_so)
{
    weft_ctx *w;
    void *h;
    void *set_sym;
    void *get_sym;
    void *fopen_sym;
    void *add_sym;
    void (*set_errno_fn)(int);
    int (*get_errno_fn)(void);
    int (*fopen_errno_fn)(const char *);
    int (*add_fn)(int, int);
    int host_errno_before;

    w = weft_load(NULL);
    ASSERT_NOT_NULL(w, "basic.errno_boundary");
    if (w == NULL) {
        return case_done();
    }
    h = weft_dlopen(w, guest_so, RTLD_NOW);
    ASSERT_NOT_NULL(h, "basic.errno_boundary");
    if (h == NULL) {
        weft_unload(w);
        return case_done();
    }
    set_sym = weft_dlsym_with_signature(w, h, "set_errno", "vFi");
    get_sym = weft_dlsym_with_signature(w, h, "get_errno", "iFv");
    fopen_sym = weft_dlsym_with_signature(w, h, "fopen_errno", "iFp");
    add_sym = weft_dlsym_with_signature(w, h, "add", "iFii");
    ASSERT_NOT_NULL(set_sym, "basic.errno_boundary.set_errno");
    ASSERT_NOT_NULL(get_sym, "basic.errno_boundary.get_errno");
    ASSERT_NOT_NULL(fopen_sym, "basic.errno_boundary.fopen_errno");
    ASSERT_NOT_NULL(add_sym, "basic.errno_boundary.add");

    if (set_sym != NULL && get_sym != NULL) {
        set_errno_fn = (void (*)(int))set_sym;
        get_errno_fn = (int (*)(void))get_sym;
        set_errno_fn(22);
        ASSERT_EQ(get_errno_fn(), 22, "basic.errno_boundary.set_get");
    }
    if (fopen_sym != NULL) {
        fopen_errno_fn = (int (*)(const char *))fopen_sym;
        ASSERT_EQ(fopen_errno_fn("/nonexistent/weft/definitely/missing"),
                  ENOENT, "basic.errno_boundary.libc_errno");
    }
    if (add_sym != NULL) {
        add_fn = (int (*)(int, int))add_sym;
        errno = 77;
        host_errno_before = errno;
        ASSERT_EQ(add_fn(1, 2), 3, "basic.errno_boundary.host_guard_call");
        ASSERT_EQ(errno, host_errno_before,
                  "basic.errno_boundary.host_errno_preserved");
    }

    ASSERT_EQ(weft_dlclose(w, h), WEFT_OK, "basic.errno_boundary");
    ASSERT_EQ(weft_unload(w), WEFT_OK, "basic.errno_boundary");
    return case_done();
}

static int case_repeated_dlopen(const char *guest_so)
{
    weft_ctx *w;
    void *h1;
    void *h2;
    void *sym;
    int (*add_fn)(int, int);

    w = weft_load(NULL);
    ASSERT_NOT_NULL(w, "basic.repeated_dlopen");
    if (w == NULL) {
        return case_done();
    }
    h1 = weft_dlopen(w, guest_so, RTLD_NOW);
    h2 = weft_dlopen(w, guest_so, RTLD_NOW);
    ASSERT_NOT_NULL(h1, "basic.repeated_dlopen.first");
    ASSERT_NOT_NULL(h2, "basic.repeated_dlopen.second");
    if (h1 == NULL || h2 == NULL) {
        if (h1 != NULL) {
            weft_dlclose(w, h1);
        }
        if (h2 != NULL) {
            weft_dlclose(w, h2);
        }
        weft_unload(w);
        return case_done();
    }

    ASSERT_EQ(weft_dlclose(w, h1), WEFT_OK, "basic.repeated_dlopen.close_one");
    sym = weft_dlsym_with_signature(w, h2, "add", "iFii");
    ASSERT_NOT_NULL(sym, "basic.repeated_dlopen.usable_after_one_close");
    if (sym != NULL) {
        add_fn = (int (*)(int, int))sym;
        ASSERT_EQ(add_fn(40, 2), 42, "basic.repeated_dlopen.add");
    }
    ASSERT_EQ(weft_dlclose(w, h2), WEFT_OK, "basic.repeated_dlopen.close_two");

    /* After the reference count reaches zero, reopening must work. */
    h1 = weft_dlopen(w, guest_so, RTLD_NOW);
    ASSERT_NOT_NULL(h1, "basic.repeated_dlopen.reopen");
    if (h1 != NULL) {
        sym = weft_dlsym_with_signature(w, h1, "hello", "pFv");
        ASSERT_NOT_NULL(sym, "basic.repeated_dlopen.reopen_symbol");
        ASSERT_EQ(weft_dlclose(w, h1), WEFT_OK, "basic.repeated_dlopen.reopen_close");
    }
    ASSERT_EQ(weft_unload(w), WEFT_OK, "basic.repeated_dlopen");
    return case_done();
}

static int case_unload_with_open_handle(const char *guest_so)
{
    int fds_before;
    weft_ctx *w;
    void *h;
    void *sym;
    int (*add_fn)(int, int);

    fds_before = count_open_fds();
    w = weft_load(NULL);
    ASSERT_NOT_NULL(w, "basic.unload_cleans_handles");
    if (w == NULL) {
        return case_done();
    }
    h = weft_dlopen(w, guest_so, RTLD_NOW);
    ASSERT_NOT_NULL(h, "basic.unload_cleans_handles");
    if (h != NULL) {
        sym = weft_dlsym_with_signature(w, h, "add", "iFii");
        ASSERT_NOT_NULL(sym, "basic.unload_cleans_handles.symbol");
        if (sym != NULL) {
            add_fn = (int (*)(int, int))sym;
            ASSERT_EQ(add_fn(2, 3), 5, "basic.unload_cleans_handles.call");
        }
    }
    /* Intentionally leave the library handle open; unload must clean it. */
    ASSERT_EQ(weft_unload(w), WEFT_OK, "basic.unload_cleans_handles");
    ASSERT_EQ(count_open_fds(), fds_before, "basic.unload_cleans_handles.fd_leak");
    return case_done();
}

static int case_timeout_ms(void)
{
    const char *v = getenv("WEFT_CASE_TIMEOUT");
    if (v != NULL && v[0] != '\0') {
        char *end = NULL;
        long sec = strtol(v, &end, 10);
        if (end != NULL && *end == '\0' && sec > 0)
            return (int)(sec * 1000);
    }
    return 10000;
}

static int wait_child_timeout(pid_t pid, int *status, int timeout_ms,
                              int *timed_out)
{
    int elapsed = 0;
    *timed_out = 0;
    for (;;) {
        pid_t r = waitpid(pid, status, WNOHANG);
        if (r == pid) {
            if (WIFSIGNALED(*status))
                (void)kill(-pid, SIGKILL);
            return 0;
        }
        if (r < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (elapsed >= timeout_ms) {
            *timed_out = 1;
            (void)kill(-pid, SIGKILL);
            (void)kill(pid, SIGKILL);
            while (waitpid(pid, status, 0) < 0 && errno == EINTR)
                ;
            return 0;
        }
        usleep(10000);
        elapsed += 10;
    }
}

static int run_case(const char *name, case_fn fn, const char *guest_so, int no_fork)
{
    weft_test_failures = 0;

    if (no_fork) {
        int rc = fn(guest_so);
        if (rc == 0 && weft_test_failures == 0) {
            TEST_PASS(name);
            return 0;
        }
        if (weft_test_failures == 0) {
            TEST_FAIL(name, "case returned %d", rc);
        }
        return 1;
    }

    {
        int fds_before = count_open_fds();
        pid_t pid;
        int status = 0;
        int failed = 0;
        int fds_after;

        pid = fork();
        if (pid < 0) {
            TEST_FAIL(name, "fork failed: %s", strerror(errno));
            return 1;
        }
        if (pid == 0) {
            (void)setpgid(0, 0);
            int rc = fn(guest_so);
            fflush(stdout);
            _exit((rc == 0 && weft_test_failures == 0) ? 0 : 1);
        }
        (void)setpgid(pid, pid);
        {
            int timed_out = 0;
            int timeout_ms = case_timeout_ms();
            if (wait_child_timeout(pid, &status, timeout_ms, &timed_out) != 0) {
                TEST_FAIL(name, "waitpid failed: %s", strerror(errno));
                return 1;
            }
            if (timed_out) {
                TEST_FAIL(name, "child timed out after %dms", timeout_ms);
                return 1;
            }
        }
        fds_after = count_open_fds();
        if (!WIFEXITED(status)) {
            if (WIFSIGNALED(status)) {
                TEST_FAIL(name, "child terminated by signal %d", WTERMSIG(status));
            } else {
                TEST_FAIL(name, "child did not exit normally (status=0x%x)", status);
            }
            failed = 1;
        } else if (WEXITSTATUS(status) != 0) {
            TEST_FAIL(name, "child exited with code %d", WEXITSTATUS(status));
            failed = 1;
        }
        if (fds_after >= 0 && fds_before >= 0 && fds_after != fds_before) {
            TEST_FAIL(name, "runner fd count changed: before=%d after=%d",
                      fds_before, fds_after);
            failed = 1;
        }
        if (!failed) {
            TEST_PASS(name);
            return 0;
        }
        return 1;
    }
}

struct test_case {
    const char *name;
    case_fn fn;
};

int main(int argc, char **argv)
{
    static const struct test_case cases[] = {
        {"basic.load_unload", case_load_unload},
        {"basic.hello_pFv", case_hello},
        {"basic.add_iFii", case_add},
        {"basic.string_ownership", case_string_ownership},
        {"basic.errno_boundary", case_errno_boundary},
        {"basic.repeated_dlopen_dlclose", case_repeated_dlopen},
        {"basic.unload_cleans_handles", case_unload_with_open_handle},
    };
    const char *guest_so = NULL;
    int no_fork = 0;
    int i;
    int failed = 0;
    int total = 0;
    const char *env_no_fork;

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--no-fork") == 0) {
            no_fork = 1;
        } else if (guest_so == NULL) {
            guest_so = argv[i];
        } else {
            fprintf(stderr, "[FAIL] basic: unexpected argument: %s\n", argv[i]);
            return 2;
        }
    }
    env_no_fork = getenv("WEFT_NO_FORK");
    if (env_no_fork != NULL && env_no_fork[0] != '\0' &&
        strcmp(env_no_fork, "0") != 0) {
        no_fork = 1;
    }
    if (guest_so == NULL) {
        fprintf(stderr, "[FAIL] basic: missing guest shared library path\n");
        return 2;
    }

    for (i = 0; i < (int)(sizeof(cases) / sizeof(cases[0])); i++) {
        total++;
        failed += run_case(cases[i].name, cases[i].fn, guest_so, no_fork);
    }

    printf("basic summary: %d/%d cases passed\n", total - failed, total);
    return failed == 0 ? 0 : 1;
}
