/*
 * Host runner for the Weft fork/zygote suite (task 6.5a).
 *
 * Flow:
 *   1. Initialize Weft in the runner parent and load the x86_64 guest library.
 *   2. Fork each case in isolation (unless --no-fork) and check exit status,
 *      signals and fd leaks.
 *   3. The host-fork case forks again after Weft initialization; its child
 *      calls guest, unloads Weft and exits with a known code while the parent
 *      keeps calling guest.
 *   4. The guest exit(45) case forks a grandchild so that the parent process
 *      survives the guest's process-terminating exit and continues calling.
 *
 * The runner links against $WEFT_BUILD_DIR/libweft.so (see run.sh).
 */
#define _GNU_SOURCE
#define _POSIX_C_SOURCE 200809L

#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "common.h"
#include "weft.h"

/* Task 2.9: observe process-wide pthread_atfork registrations across
 * load/unload cycles. The executable is linked with --export-dynamic so these
 * interposed wrappers also observe calls from libweft.so/libweft-engine.so. */
static _Atomic int g_pthread_atfork_calls;

typedef int (*real_atfork_fn)(void (*)(void), void (*)(void), void (*)(void));
typedef int (*real_register_atfork_fn)(void (*)(void), void (*)(void),
                                       void (*)(void), void*);
static real_atfork_fn g_real_pthread_atfork;
static real_register_atfork_fn g_real_register_atfork;
static pthread_once_t g_real_atfork_once = PTHREAD_ONCE_INIT;

static void resolve_real_atfork(void)
{
    g_real_pthread_atfork =
        (real_atfork_fn)dlsym(RTLD_NEXT, "pthread_atfork");
    g_real_register_atfork =
        (real_register_atfork_fn)dlsym(RTLD_NEXT, "__register_atfork");
}

int pthread_atfork(void (*prepare)(void), void (*parent)(void),
                   void (*child)(void))
{
    pthread_once(&g_real_atfork_once, resolve_real_atfork);
    atomic_fetch_add_explicit(&g_pthread_atfork_calls, 1,
                              memory_order_relaxed);
    if (g_real_pthread_atfork != NULL)
        return g_real_pthread_atfork(prepare, parent, child);
    return -1;
}

int __register_atfork(void (*prepare)(void), void (*parent)(void),
                      void (*child)(void), void *dso_handle)
{
    pthread_once(&g_real_atfork_once, resolve_real_atfork);
    atomic_fetch_add_explicit(&g_pthread_atfork_calls, 1,
                              memory_order_relaxed);
    if (g_real_register_atfork != NULL)
        return g_real_register_atfork(prepare, parent, child, dso_handle);
    return -1;
}

typedef int (*guest_ii_fn)(int, int);
typedef int (*guest_v_fn)(void);

typedef struct {
    weft_ctx *ctx;
    void *handle;
    guest_ii_fn add;
    guest_ii_fn mul;
    guest_v_fn fork_child_call;
    guest_v_fn fork_exit45;
    guest_v_fn exit45_direct;
    guest_v_fn atfork_pthread;
    guest_v_fn atfork_register;
    int (*atfork_register_burst)(uint64_t, int);
    int (*atfork_concurrent)(int, int, int, int, int, int);
    int (*atfork_owner_marker_register)(uint64_t);
    int (*atfork_owner_marker_reset)(void);
    int (*atfork_owner_marker_verify_removed)(void);
    guest_v_fn vfork_child_call;
    guest_v_fn clone_child_call;
} test_env;

static test_env g_env;
static const char *g_dummy_so;

#define CASE_PASS 0
#define CASE_FAIL 1
#define CASE_SKIP 77

static void reset_case_failures(void)
{
    weft_test_failures = 0;
}

/* ------------------------------------------------------------------------- */
/* Helpers                                                                   */
/* ------------------------------------------------------------------------- */

static int count_open_fds(void)
{
    DIR *d = opendir("/proc/self/fd");
    struct dirent *ent;
    int n = 0;

    if (d == NULL)
        return -1;
    while ((ent = readdir(d)) != NULL) {
        if (ent->d_name[0] != '.')
            n++;
    }
    closedir(d);
    /* Subtract the directory fd itself, which was open during the scan. */
    return n > 0 ? n - 1 : 0;
}

static int env_case_timeout_ms(void)
{
    const char *env = getenv("WEFT_CASE_TIMEOUT");
    if (env != NULL && env[0] != '\0') {
        char *end = NULL;
        long sec = strtol(env, &end, 10);
        if (end != NULL && *end == '\0' && sec > 0 && sec <= 120)
            return (int)(sec * 1000);
    }
    return 0;
}

/* Returns 0 if pid exited/terminated, -1 on error, -2 on timeout. */
static int wait_with_timeout(pid_t pid, int timeout_ms, int *status)
{
    struct timespec start, now;

    int env_ms = env_case_timeout_ms();
    if (env_ms > 0)
        timeout_ms = env_ms;
    clock_gettime(CLOCK_MONOTONIC, &start);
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
        clock_gettime(CLOCK_MONOTONIC, &now);
        long long elapsed_ms =
            (long long)(now.tv_sec - start.tv_sec) * 1000LL +
            (long long)(now.tv_nsec - start.tv_nsec) / 1000000LL;
        if (elapsed_ms >= timeout_ms) {
            (void)kill(-pid, SIGKILL);
            (void)kill(pid, SIGKILL);
            while (waitpid(pid, status, 0) < 0 && errno == EINTR)
                ;
            (void)kill(-pid, SIGKILL);
            return -2;
        }
        {
            struct timespec ts;
            ts.tv_sec = 0;
            ts.tv_nsec = 5 * 1000 * 1000; /* 5ms */
            nanosleep(&ts, NULL);
        }
    }
}

static void describe_status(int status, char *buf, size_t cap)
{
    if (WIFEXITED(status)) {
        snprintf(buf, cap, "exit code %d", WEXITSTATUS(status));
    } else if (WIFSIGNALED(status)) {
        snprintf(buf, cap, "signal %d", WTERMSIG(status));
    } else {
        snprintf(buf, cap, "status 0x%x", (unsigned)status);
    }
}

/* ------------------------------------------------------------------------- */
/* Cases                                                                     */
/* ------------------------------------------------------------------------- */

static int case_basic_guest(void)
{
    if (g_env.add(2, 3) != 5) {
        TEST_FAIL("fork.guest_basic", "guest_add(2,3) != 5");
        return CASE_FAIL;
    }
    if (g_env.mul(6, 7) != 42) {
        TEST_FAIL("fork.guest_basic", "guest_mul(6,7) != 42");
        return CASE_FAIL;
    }
    return CASE_PASS;
}

static int case_guest_fork_child_call(void)
{
    int rc = g_env.fork_child_call();
    if (rc != 0) {
        TEST_FAIL("fork.guest_fork_child_call",
                  "guest_fork_child_call returned %d", rc);
        return CASE_FAIL;
    }
    if (g_env.add(7, 8) != 15) {
        TEST_FAIL("fork.guest_fork_child_call",
                  "parent guest call failed after guest fork");
        return CASE_FAIL;
    }
    return CASE_PASS;
}

static int case_guest_fork_exit45(void)
{
    int rc = g_env.fork_exit45();
    if (rc != 0) {
        TEST_FAIL("fork.guest_fork_exit45",
                  "guest_fork_exit45 returned %d", rc);
        return CASE_FAIL;
    }
    if (g_env.mul(3, 4) != 12) {
        TEST_FAIL("fork.guest_fork_exit45",
                  "parent guest call failed after child exit(45)");
        return CASE_FAIL;
    }
    return CASE_PASS;
}

static int case_guest_atfork_pthread(void)
{
    int rc = g_env.atfork_pthread();
    if (rc != 0) {
        TEST_FAIL("fork.atfork_pthread",
                  "guest_atfork_pthread returned %d "
                  "(expected prepare=BA parent=AB child=AB)", rc);
        return CASE_FAIL;
    }
    return CASE_PASS;
}

static int case_guest_atfork_register(void)
{
    int rc = g_env.atfork_register();
    if (rc != 0) {
        TEST_FAIL("fork.atfork_register",
                  "guest_atfork_register returned %d "
                  "(expected prepare=BA parent=AB child=AB)", rc);
        return CASE_FAIL;
    }
    return CASE_PASS;
}

struct atfork_stress_thread_arg {
    int reg_threads;
    int reg_iters;
    int fork_threads;
    int fork_iters;
    int ready_fd;
    int release_fd;
    int rc;
};

static void *atfork_stress_thread(void *p)
{
    struct atfork_stress_thread_arg *a =
        (struct atfork_stress_thread_arg *)p;
    a->rc = g_env.atfork_concurrent(a->reg_threads, a->reg_iters,
                                    a->fork_threads, a->fork_iters,
                                    a->ready_fd, a->release_fd);
    return NULL;
}

static int read_one_byte(int fd)
{
    char c;
    ssize_t r;
    do {
        r = read(fd, &c, 1);
    } while (r < 0 && errno == EINTR);
    return r == 1 ? 0 : -1;
}

static int write_one_byte(int fd, char c)
{
    ssize_t r;
    do {
        r = write(fd, &c, 1);
    } while (r < 0 && errno == EINTR);
    return r == 1 ? 0 : -1;
}

/* Concurrent guest pthread_atfork/__register_atfork registration, guest fork
 * traversal, and host weft_dlclose removal of a foreign library's atfork
 * entries. Callbacks live in the main guest fixture so unloading the dummy
 * library only removes table entries. */
static int case_atfork_concurrent_register_unload_fork(void)
{
    const char *name = "fork.atfork_concurrent_register_unload_fork";
    int round;

    if (g_dummy_so == NULL || g_dummy_so[0] == '\0') {
        TEST_FAIL(name, "dummy guest library path not provided");
        return CASE_FAIL;
    }
    if (g_env.atfork_register_burst == NULL ||
        g_env.atfork_concurrent == NULL) {
        TEST_FAIL(name, "atfork stress guest symbols not resolved");
        return CASE_FAIL;
    }
    for (round = 0; round < 4; round++) {
        void *dh = weft_dlopen(g_env.ctx, g_dummy_so, RTLD_NOW);
        void *marker;
        uint64_t marker_addr;
        struct atfork_stress_thread_arg arg;
        pthread_t th;
        int ready_pipe[2] = { -1, -1 };
        int release_pipe[2] = { -1, -1 };
        int rc;
        int thread_started = 0;

        if (dh == NULL) {
            TEST_FAIL(name, "round %d: weft_dlopen(%s) failed: %s", round,
                      g_dummy_so, weft_dlerror(g_env.ctx));
            return CASE_FAIL;
        }
        marker = weft_dlsym(g_env.ctx, dh, "dummy_atfork_marker");
        if (marker == NULL) {
            TEST_FAIL(name, "round %d: weft_dlsym marker failed: %s", round,
                      weft_dlerror(g_env.ctx));
            weft_dlclose(g_env.ctx, dh);
            return CASE_FAIL;
        }
        marker_addr = (uint64_t)(uintptr_t)marker;
        rc = g_env.atfork_register_burst(marker_addr, 300);
        if (rc != 0) {
            TEST_FAIL(name, "round %d: register_burst failed rc=%d", round,
                      rc);
            weft_dlclose(g_env.ctx, dh);
            return CASE_FAIL;
        }
        rc = g_env.atfork_owner_marker_register(marker_addr);
        if (rc != 0) {
            TEST_FAIL(name, "round %d: owner marker register rc=%d", round,
                      rc);
            weft_dlclose(g_env.ctx, dh);
            return CASE_FAIL;
        }
        if (pipe(ready_pipe) != 0 || pipe(release_pipe) != 0) {
            TEST_FAIL(name, "round %d: pipe failed: %s", round,
                      strerror(errno));
            if (ready_pipe[0] >= 0) {
                close(ready_pipe[0]); close(ready_pipe[1]);
            }
            if (release_pipe[0] >= 0) {
                close(release_pipe[0]); close(release_pipe[1]);
            }
            weft_dlclose(g_env.ctx, dh);
            return CASE_FAIL;
        }
        memset(&arg, 0, sizeof(arg));
        arg.reg_threads = 4;
        arg.reg_iters = 100000;
        arg.fork_threads = 1;
        arg.fork_iters = 200;
        arg.ready_fd = ready_pipe[1];
        arg.release_fd = release_pipe[0];
        arg.rc = -99;
        if (pthread_create(&th, NULL, atfork_stress_thread, &arg) != 0) {
            TEST_FAIL(name, "round %d: stress pthread_create failed", round);
            close(ready_pipe[0]); close(ready_pipe[1]);
            close(release_pipe[0]); close(release_pipe[1]);
            weft_dlclose(g_env.ctx, dh);
            return CASE_FAIL;
        }
        thread_started = 1;
        if (read_one_byte(ready_pipe[0]) != 0) {
            TEST_FAIL(name, "round %d: guest stress did not signal ready",
                      round);
        }
        /* Workers are running (they stop only on release after dlclose). */
        rc = weft_dlclose(g_env.ctx, dh);
        if (write_one_byte(release_pipe[1], 'X') != 0) {
            TEST_FAIL(name, "round %d: cannot release guest stress", round);
            rc = rc == WEFT_OK ? WEFT_ERR_INVALID : rc;
        }
        if (thread_started)
            pthread_join(th, NULL);
        close(ready_pipe[0]); close(ready_pipe[1]);
        close(release_pipe[0]); close(release_pipe[1]);
        if (rc != WEFT_OK) {
            TEST_FAIL(name, "round %d: concurrent weft_dlclose failed rc=%d",
                      round, rc);
            return CASE_FAIL;
        }
        if (arg.rc != 0) {
            TEST_FAIL(name,
                      "round %d: concurrent atfork stress returned %d", round,
                      arg.rc);
            return CASE_FAIL;
        }
        rc = g_env.atfork_owner_marker_reset();
        if (rc != 0) {
            TEST_FAIL(name, "round %d: owner marker reset rc=%d", round, rc);
            return CASE_FAIL;
        }
        rc = g_env.atfork_owner_marker_verify_removed();
        if (rc != 0) {
            TEST_FAIL(name,
                      "round %d: dummy owner callbacks still ran after "
                      "weft_dlclose rc=%d", round, rc);
            return CASE_FAIL;
        }
    }
    {
        int rc = g_env.atfork_pthread();
        if (rc != 0) {
            TEST_FAIL(name,
                      "atfork ordering after concurrent stress returned %d "
                      "(expected prepare=BA parent=AB child=AB)", rc);
            return CASE_FAIL;
        }
    }
    return CASE_PASS;
}

/* Host forks after Weft initialization; child calls guest, unloads Weft and
 * exits with code 77.  Parent remains alive and keeps calling guest. */
/* Task 2.9 red contract: repeated engine init/cleanup must not keep adding
 * pthread_atfork entries (old contexts' child callbacks) to the process. */
static int case_atfork_single_registration(void)
{
    int before, after, delta, i;
    const char *name = "fork.atfork_single_registration";

    if (g_env.ctx != NULL) {
        if (weft_unload(g_env.ctx) != WEFT_OK) {
            TEST_FAIL(name, "cannot release inherited parent context");
            return CASE_FAIL;
        }
        g_env.ctx = NULL;
        g_env.handle = NULL;
    }
    before = atomic_load_explicit(&g_pthread_atfork_calls,
                                  memory_order_relaxed);
    for (i = 0; i < 8; i++) {
        weft_ctx *w = weft_load(NULL);
        if (w == NULL) {
            TEST_FAIL(name, "weft_load cycle %d failed", i);
            return CASE_FAIL;
        }
        if (weft_unload(w) != WEFT_OK) {
            TEST_FAIL(name, "weft_unload cycle %d failed", i);
            return CASE_FAIL;
        }
    }
    after = atomic_load_explicit(&g_pthread_atfork_calls,
                                 memory_order_relaxed);
    delta = after - before;
    if (delta > 1) {
        TEST_FAIL(name,
                  "pthread_atfork registrations grew by %d across 8 "
                  "load/unload cycles (expected single registration)",
                  delta);
        return CASE_FAIL;
    }
    return CASE_PASS;
}

static int case_host_fork_child_unload(void)
{
    pid_t pid;
    int status = 0;
    int wr;

    fflush(stdout);
    pid = fork();
    if (pid < 0) {
        TEST_FAIL("fork.host_fork_child_unload", "fork failed: %s",
                  strerror(errno));
        return CASE_FAIL;
    }
    if (pid == 0) {
        int v;
        (void)setpgid(0, 0);
        alarm(15);
        v = g_env.add(1, 2);
        if (v != 3)
            _exit(78);
        v = g_env.mul(9, 9);
        if (v != 81)
            _exit(79);
        if (weft_unload(g_env.ctx) != WEFT_OK)
            _exit(80);
        _exit(77);
    }
    (void)setpgid(pid, pid);

    wr = wait_with_timeout(pid, 15000, &status);
    if (wr == -2) {
        TEST_FAIL("fork.host_fork_child_unload",
                  "forked child timed out");
        return CASE_FAIL;
    }
    if (wr != 0) {
        TEST_FAIL("fork.host_fork_child_unload", "waitpid failed: %s",
                  strerror(errno));
        return CASE_FAIL;
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 77) {
        char desc[64];
        describe_status(status, desc, sizeof(desc));
        TEST_FAIL("fork.host_fork_child_unload",
                  "child exited unexpectedly: %s (expected exit code 77)", desc);
        return CASE_FAIL;
    }
    if (g_env.add(5, 6) != 11 || g_env.mul(6, 7) != 42) {
        TEST_FAIL("fork.host_fork_child_unload",
                  "parent guest calls broken after child weft_unload");
        return CASE_FAIL;
    }
    return CASE_PASS;
}

/* In a forked grandchild, guest calls exit(45); the parent process survives
 * and continues to call guest. */
static int case_guest_exit45_parent_alive(void)
{
    pid_t pid;
    int status = 0;
    int wr;

    fflush(stdout);
    pid = fork();
    if (pid < 0) {
        TEST_FAIL("fork.guest_exit45_parent_alive", "fork failed: %s",
                  strerror(errno));
        return CASE_FAIL;
    }
    if (pid == 0) {
        (void)setpgid(0, 0);
        alarm(15);
        g_env.exit45_direct();
        _exit(99);
    }
    (void)setpgid(pid, pid);

    wr = wait_with_timeout(pid, 15000, &status);
    if (wr == -2) {
        TEST_FAIL("fork.guest_exit45_parent_alive",
                  "child calling exit(45) timed out");
        return CASE_FAIL;
    }
    if (wr != 0) {
        TEST_FAIL("fork.guest_exit45_parent_alive", "waitpid failed: %s",
                  strerror(errno));
        return CASE_FAIL;
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 45) {
        char desc[64];
        describe_status(status, desc, sizeof(desc));
        TEST_FAIL("fork.guest_exit45_parent_alive",
                  "child exited with %s (expected exit code 45)", desc);
        return CASE_FAIL;
    }
    if (g_env.add(2, 2) != 4) {
        TEST_FAIL("fork.guest_exit45_parent_alive",
                  "parent guest call failed after child exit(45)");
        return CASE_FAIL;
    }
    return CASE_PASS;
}

/* Host vfork after Weft initialization: child only _exit()s (async-safe). */
static int case_host_vfork_exit(void)
{
    pid_t pid;
    int status = 0;
    int wr;

    fflush(stdout);
    pid = vfork();
    if (pid < 0) {
        TEST_FAIL("fork.host_vfork_exit", "vfork failed: %s", strerror(errno));
        return CASE_FAIL;
    }
    if (pid == 0) {
        _exit(33);
    }
    wr = wait_with_timeout(pid, 10000, &status);
    if (wr != 0) {
        TEST_FAIL("fork.host_vfork_exit", "waitpid failed/timeout");
        return CASE_FAIL;
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 33) {
        char desc[64];
        describe_status(status, desc, sizeof(desc));
        TEST_FAIL("fork.host_vfork_exit",
                  "vfork child exited with %s (expected 33)", desc);
        return CASE_FAIL;
    }
    if (g_env.add(4, 5) != 9) {
        TEST_FAIL("fork.host_vfork_exit",
                  "guest call failed after host vfork");
        return CASE_FAIL;
    }
    return CASE_PASS;
}

static int case_guest_vfork_child_call(void)
{
    int rc = g_env.vfork_child_call();
    if (rc == 100)
        return CASE_SKIP; /* vfork unsupported/refused by environment */
    if (rc != 0) {
        TEST_FAIL("fork.guest_vfork_child_call",
                  "guest_vfork_child_call returned %d", rc);
        return CASE_FAIL;
    }
    return CASE_PASS;
}

static int case_guest_clone_child_call(void)
{
    int rc = g_env.clone_child_call();
    if (rc == 100)
        return CASE_SKIP; /* clone unsupported/refused by environment */
    if (rc != 0) {
        TEST_FAIL("fork.guest_clone_child_call",
                  "guest_clone_child_call returned %d", rc);
        return CASE_FAIL;
    }
    return CASE_PASS;
}

/* ------------------------------------------------------------------------- */
/* Case table and isolation                                                  */
/* ------------------------------------------------------------------------- */

typedef struct {
    const char *name;
    int (*fn)(void);
} fork_case;

/* Only an explicit CASE_SKIP returned by the case itself (unsupported/refused
 * primitive) may be reported as [SKIP]. A child killed by any signal,
 * including SIGSEGV, is always a real failure. */
static const fork_case k_cases[] = {
    { "fork.guest_basic", case_basic_guest },
    { "fork.guest_fork_child_call", case_guest_fork_child_call },
    { "fork.guest_fork_exit45", case_guest_fork_exit45 },
    { "fork.atfork_pthread", case_guest_atfork_pthread },
    { "fork.atfork_register", case_guest_atfork_register },
    { "fork.atfork_concurrent_register_unload_fork",
      case_atfork_concurrent_register_unload_fork },
    { "fork.atfork_single_registration", case_atfork_single_registration },
    { "fork.host_fork_child_unload", case_host_fork_child_unload },
    { "fork.guest_exit45_parent_alive", case_guest_exit45_parent_alive },
    { "fork.host_vfork_exit", case_host_vfork_exit },
    { "fork.guest_vfork_child_call", case_guest_vfork_child_call },
    { "fork.guest_clone_child_call", case_guest_clone_child_call },
};

static int run_case_direct(const fork_case *tc)
{
    int rc;

    reset_case_failures();
    alarm(20);
    rc = tc->fn();
    alarm(0);
    if (rc == CASE_SKIP) {
        printf("[SKIP] %s: primitive unsupported or special semantics\n",
               tc->name);
        fflush(stdout);
        return 0;
    }
    if (rc == CASE_PASS) {
        printf("[PASS] %s\n", tc->name);
        fflush(stdout);
        return 0;
    }
    if (weft_test_failures == 0) {
        TEST_FAIL(tc->name, "case failed (direct mode)");
    }
    fflush(stdout);
    return 1;
}

static int run_case_isolated(const fork_case *tc)
{
    pid_t pid;
    int status = 0;
    int wr;
    int fd_before = count_open_fds();

    fflush(stdout);
    pid = fork();
    if (pid < 0) {
        TEST_FAIL(tc->name, "runner fork failed: %s", strerror(errno));
        return 1;
    }
    if (pid == 0) {
        int rc;
        int baseline;
        int after;

        (void)setpgid(0, 0);
        alarm(20);
        baseline = count_open_fds();
        rc = tc->fn();
        after = count_open_fds();
        if (rc != CASE_SKIP && baseline >= 0 && after > baseline) {
            TEST_FAIL(tc->name, "fd leak in case: before=%d after=%d",
                      baseline, after);
            rc = CASE_FAIL;
        }
        fflush(stdout);
        if (rc == CASE_SKIP)
            _exit(CASE_SKIP);
        _exit(rc == CASE_PASS ? 0 : 1);
    }
    (void)setpgid(pid, pid);

    wr = wait_with_timeout(pid, 25000, &status);
    if (wr == -2) {
        TEST_FAIL(tc->name, "case timed out (25s)");
        return 1;
    }
    if (wr != 0) {
        TEST_FAIL(tc->name, "waitpid failed: %s", strerror(errno));
        return 1;
    }

    if (WIFEXITED(status) && WEXITSTATUS(status) == CASE_SKIP) {
        printf("[SKIP] %s: primitive unsupported or special semantics\n",
               tc->name);
        fflush(stdout);
        return 0;
    }
    if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
        int fd_after = count_open_fds();
        if (fd_before >= 0 && fd_after > fd_before) {
            TEST_FAIL(tc->name, "runner fd leak across case: before=%d after=%d",
                      fd_before, fd_after);
            return 1;
        }
        printf("[PASS] %s\n", tc->name);
        fflush(stdout);
        return 0;
    }
    {
        char desc[64];
        describe_status(status, desc, sizeof(desc));
        TEST_FAIL(tc->name, "isolated case failed: %s", desc);
    }
    return 1;
}

/* ------------------------------------------------------------------------- */
/* Loading                                                                   */
/* ------------------------------------------------------------------------- */

static int resolve_stub(const char *name, const char *sig, void *out,
                        size_t out_size)
{
    void *p = weft_dlsym_with_signature(g_env.ctx, g_env.handle, name, sig);
    if (p == NULL) {
        const char *err = weft_dlerror(g_env.ctx);
        TEST_FAIL("fork.load", "dlsym_with_signature(%s, %s) failed: %s",
                  name, sig, err != NULL ? err : "(no error)");
        return -1;
    }
    memcpy(out, &p, out_size);
    return 0;
}

#define RESOLVE(field, name, sig)                                          \
    do {                                                                   \
        void *_p = NULL;                                                   \
        if (resolve_stub((name), (sig), &_p, sizeof(_p)) != 0)             \
            return -1;                                                     \
        memcpy(&g_env.field, &_p, sizeof(g_env.field));                    \
    } while (0)

static int load_guest(const char *guest_so)
{
    memset(&g_env, 0, sizeof(g_env));
    g_env.ctx = weft_load(NULL);
    if (g_env.ctx == NULL) {
        TEST_FAIL("fork.load", "weft_load(NULL) returned NULL");
        return -1;
    }
    g_env.handle = weft_dlopen(g_env.ctx, guest_so, RTLD_NOW);
    if (g_env.handle == NULL) {
        const char *err = weft_dlerror(g_env.ctx);
        TEST_FAIL("fork.load", "weft_dlopen(%s) failed: %s", guest_so,
                  err != NULL ? err : "(no error)");
        weft_unload(g_env.ctx);
        return -1;
    }
    RESOLVE(add, "guest_add", "iFii");
    RESOLVE(mul, "guest_mul", "iFii");
    RESOLVE(fork_child_call, "guest_fork_child_call", "iFv");
    RESOLVE(fork_exit45, "guest_fork_exit45", "iFv");
    RESOLVE(exit45_direct, "guest_exit45_direct", "iFv");
    RESOLVE(atfork_pthread, "guest_atfork_pthread", "iFv");
    RESOLVE(atfork_register, "guest_atfork_register", "iFv");
    RESOLVE(atfork_register_burst, "guest_atfork_register_burst", "iFLi");
    RESOLVE(atfork_concurrent, "guest_atfork_concurrent", "iFiiiiii");
    RESOLVE(atfork_owner_marker_register, "guest_atfork_owner_marker_register",
            "iFL");
    RESOLVE(atfork_owner_marker_reset, "guest_atfork_owner_marker_reset",
            "iFv");
    RESOLVE(atfork_owner_marker_verify_removed,
            "guest_atfork_owner_marker_verify_removed", "iFv");
    RESOLVE(vfork_child_call, "guest_vfork_child_call", "iFv");
    RESOLVE(clone_child_call, "guest_clone_child_call", "iFv");
    return 0;
}

int main(int argc, char **argv)
{
    const char *guest_so = NULL;
    int no_fork = 0;
    int failed = 0;
    size_t i;
    size_t n_cases = sizeof(k_cases) / sizeof(k_cases[0]);

    for (int a = 1; a < argc; a++) {
        if (strcmp(argv[a], "--no-fork") == 0) {
            no_fork = 1;
        } else if (strcmp(argv[a], "--guest") == 0 && a + 1 < argc) {
            guest_so = argv[++a];
        } else if (strcmp(argv[a], "--dummy") == 0 && a + 1 < argc) {
            g_dummy_so = argv[++a];
        } else {
            fprintf(stderr, "usage: %s --guest <guest.so> "
                    "[--dummy <dummy.so>] [--no-fork]\n",
                    argv[0]);
            return 2;
        }
    }
    if (guest_so == NULL) {
        fprintf(stderr, "fork_runner: --guest is required\n");
        return 2;
    }
    {
        const char *env = getenv("WEFT_NO_FORK");
        if (env != NULL && env[0] != '\0' && strcmp(env, "0") != 0)
            no_fork = 1;
    }

    if (load_guest(guest_so) != 0) {
        if (g_env.ctx != NULL)
            weft_unload(g_env.ctx);
        return 1;
    }

    for (i = 0; i < n_cases; i++) {
        int rc = no_fork ? run_case_direct(&k_cases[i])
                         : run_case_isolated(&k_cases[i]);
        if (rc != 0)
            failed++;
    }

    /* Final parent-side health check after all forked cases. */
    reset_case_failures();
    if (g_env.add(7, 8) != 15 || g_env.mul(6, 7) != 42) {
        TEST_FAIL("fork.parent_after_cases",
                  "parent guest calls failed after forked cases");
        failed++;
    } else {
        TEST_PASS("fork.parent_after_cases");
    }

    if (weft_unload(g_env.ctx) != WEFT_OK) {
        TEST_FAIL("fork.unload", "weft_unload failed");
        failed++;
    } else {
        TEST_PASS("fork.unload");
    }

    return failed != 0 ? 1 : 0;
}
