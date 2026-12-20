/* Unit + real-engine integration tests for runtime fork/zygote safety
 * (task 6.5b, TDD).
 *
 * Pure tests cover src/runtime/fork.c: creator/child state, worker counters,
 * generation/lock reset, registration ordering (prepare reverse, parent/child
 * forward), unregister/lifecycle, repeated forks, concurrency and zygote query.
 *
 * Integration tests dlopen build/libweft.so with a zig-compiled x86_64 guest
 * fixture and verify guest fork + child/parent guest calls, guest pthread_atfork
 * and __register_atfork ordering, guest TLS inheritance, host fork after engine
 * load (child guest call + unload + parent continues), host fork while guest
 * worker threads are active, and guest exit(45) child leaving parent alive.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "runtime/fork.h"
#include "weft.h"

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

static int test_engine_available(char *reason, size_t cap)
{
    const char *envp;
    const char *cands[5];
    int n = 0;

    if (test_force_no_engine()) {
        snprintf(reason, cap,
                 "WEFT_FORCE_NO_ENGINE is set; engine integration not run");
        return 0;
    }
    envp = getenv("WEFT_ENGINE_PATH");
    if (envp != NULL && envp[0] != '\0')
        cands[n++] = envp;
    cands[n++] = "./libweft-engine.so";
    cands[n++] = "build/libweft-engine.so";
    cands[n++] = "libweft-engine.so";
    cands[n] = NULL;
    for (int i = 0; cands[i] != NULL; ++i) {
        void *lib = dlopen(cands[i], RTLD_NOW | RTLD_LOCAL);
        if (lib != NULL) {
            dlclose(lib);
            return 1;
        }
    }
    snprintf(reason, cap, "libweft-engine.so not available (%s)", dlerror());
    return 0;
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

/* ---------------- pure fork state / atfork tests ---------------- */

static int read_markers(int fd, char *buf, size_t cap)
{
    size_t n = 0;
    while (n < cap - 1) {
        ssize_t r = read(fd, buf + n, cap - 1 - n);
        if (r > 0) {
            n += (size_t)r;
            continue;
        }
        if (r < 0 && errno == EINTR)
            continue;
        break;
    }
    buf[n] = '\0';
    return (int)n;
}

/* Task 2.9 helpers: isolate fork/deadlock probes in a process group with a
 * bounded parent timeout so a hung child callback cannot hang the runner. */
static int wait_probe_timeout(pid_t pid, int timeout_ms, int *status)
{
    struct timespec start, now;

    *status = 0;
    clock_gettime(CLOCK_MONOTONIC, &start);
    for (;;) {
        pid_t r = waitpid(pid, status, WNOHANG);
        if (r == pid)
            return 0;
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
            return -1;
        }
        {
            struct timespec ts = { 0, 2 * 1000 * 1000 };
            nanosleep(&ts, NULL);
        }
    }
}

static long test_current_tid(void)
{
    return (long)syscall(SYS_gettid);
}

/* Deterministic synchronization for fork/cleanup probes: wait until a known
 * thread is actually sleeping (blocked in a pipe/futex syscall) rather than
 * guessing with fixed sleeps. Returns 0 when state is S/D, -1 on timeout. */
static int wait_thread_blocked(long tid, int timeout_ms)
{
    struct timespec start, now;

    if (tid <= 0)
        return -1;
    clock_gettime(CLOCK_MONOTONIC, &start);
    for (;;) {
        char path[64], buf[512];
        FILE *f;

        snprintf(path, sizeof(path), "/proc/self/task/%ld/stat", tid);
        f = fopen(path, "r");
        if (f != NULL) {
            if (fgets(buf, sizeof(buf), f) != NULL) {
                char *rp = strrchr(buf, ')');
                if (rp != NULL && rp[1] == ' ' &&
                    (rp[2] == 'S' || rp[2] == 'D')) {
                    fclose(f);
                    return 0;
                }
            }
            fclose(f);
        }
        clock_gettime(CLOCK_MONOTONIC, &now);
        if ((long long)(now.tv_sec - start.tv_sec) * 1000LL +
                (long long)(now.tv_nsec - start.tv_nsec) / 1000000LL >=
            timeout_ms)
            return -1;
        sched_yield();
    }
}

static int run_probe_with_timeout(int (*fn)(void *), void *arg,
                                  int timeout_ms)
{
    pid_t pid;
    int status = 0;
    int rc;

    fflush(NULL);
    pid = fork();
    if (pid < 0)
        return -2;
    if (pid == 0) {
        (void)setpgid(0, 0);
        rc = fn(arg);
        _exit(rc == 0 ? 0 : 1);
    }
    (void)setpgid(pid, pid);
    if (wait_probe_timeout(pid, timeout_ms, &status) != 0)
        return -2;
    if (WIFSIGNALED(status))
        return 128 + WTERMSIG(status);
    if (WIFEXITED(status))
        return WEXITSTATUS(status);
    return -1;
}

struct callback_log {
    int prep_fd;
    int par_fd;
    int ch_fd;
    weft_fork_state *state;
    int check_child_reset;
    int child_reset_ok;
};

static struct callback_log g_log;

static void cb_prep_a(void *u) { (void)u; write(g_log.prep_fd, "A", 1); }
static void cb_prep_b(void *u) { (void)u; write(g_log.prep_fd, "B", 1); }
static void cb_parent_a(void *u) { (void)u; write(g_log.par_fd, "A", 1); }
static void cb_parent_b(void *u) { (void)u; write(g_log.par_fd, "B", 1); }
static void cb_child_a(void *u)
{
    (void)u;
    write(g_log.ch_fd, "A", 1);
}
static void cb_child_b(void *u)
{
    (void)u;
    if (g_log.check_child_reset && g_log.state) {
        if (g_log.state->is_child == 1 &&
            g_log.state->current_pid == getpid() &&
            g_log.state->worker_count == 0 &&
            g_log.state->child_reset_count >= 1)
            g_log.child_reset_ok = 1;
    }
    write(g_log.ch_fd, "B", 1);
}

static void test_state_basics(void)
{
    weft_fork_state st;

    memset(&st, 0, sizeof(st));
    CHECK_RC(weft_fork_state_init(&st), WEFT_OK);
    CHECK(st.creator_pid == getpid());
    CHECK(st.current_pid == getpid());
    CHECK(st.generation == 1);
    CHECK(st.lock_reset_generation == 0);
    CHECK(st.worker_count == 0);
    CHECK(st.fork_count == 0);
    CHECK(st.child_reset_count == 0);
    CHECK(st.is_child == 0);
    CHECK(weft_fork_state_is_creator(&st) == 1);
    CHECK(weft_fork_state_is_child(&st) == 0);
    CHECK(weft_fork_state_is_zygote_safe(&st) == 1);

    CHECK_RC(weft_fork_state_set_worker_count(&st, 3), WEFT_OK);
    CHECK(st.worker_count == 3);
    CHECK(weft_fork_state_is_zygote_safe(&st) == 0);
    CHECK_RC(weft_fork_state_note_worker_enter(&st), WEFT_OK);
    CHECK(st.worker_count == 4);
    CHECK_RC(weft_fork_state_note_worker_leave(&st), WEFT_OK);
    CHECK(st.worker_count == 3);
    CHECK_RC(weft_fork_state_set_worker_count(&st, 0), WEFT_OK);
    {
        unsigned int wc = 99;
        CHECK_RC(weft_fork_state_get_worker_count(&st, &wc), WEFT_OK);
        CHECK(wc == 0);
        unsigned long long gen = weft_fork_state_generation(&st);
        CHECK(gen == 1);
    }

    /* explicit phases */
    CHECK_RC(weft_fork_state_prepare(&st), WEFT_OK);
    CHECK(st.fork_count == 1);
    CHECK_RC(weft_fork_state_parent(&st), WEFT_OK);
    CHECK(st.creator_pid == getpid() && st.is_child == 0);
    CHECK_RC(weft_fork_state_set_worker_count(&st, 5), WEFT_OK);
    CHECK_RC(weft_fork_state_child(&st), WEFT_OK);
    CHECK(st.is_child == 1);
    CHECK(st.current_pid == getpid());
    CHECK(st.worker_count == 0);
    CHECK(st.generation == 2);
    CHECK(st.lock_reset_generation == 1);
    CHECK(st.child_reset_count == 1);
    CHECK(weft_fork_state_is_creator(&st) == 0);
    CHECK(weft_fork_state_is_child(&st) == 1);
    CHECK(weft_fork_state_is_zygote_safe(&st) == 0);

    /* reset returns to creator identity and preserves lifecycle */
    CHECK_RC(weft_fork_state_reset(&st), WEFT_OK);
    CHECK(st.is_child == 0);
    CHECK(st.creator_pid == getpid() && st.current_pid == getpid());
    CHECK(st.worker_count == 0);
    CHECK(st.generation == 3);
    CHECK(st.lock_reset_generation == 2);
    CHECK(weft_fork_state_is_creator(&st) == 1);
    CHECK(weft_fork_state_is_zygote_safe(&st) == 1);

    /* invalid args */
    CHECK_RC(weft_fork_state_init(NULL), WEFT_ERR_INVALID);
    CHECK_RC(weft_fork_state_reset(NULL), WEFT_ERR_INVALID);
    CHECK_RC(weft_fork_state_prepare(NULL), WEFT_ERR_INVALID);
    CHECK_RC(weft_fork_state_parent(NULL), WEFT_ERR_INVALID);
    CHECK_RC(weft_fork_state_child(NULL), WEFT_ERR_INVALID);
    CHECK_RC(weft_fork_state_set_worker_count(NULL, 1), WEFT_ERR_INVALID);
    CHECK_RC(weft_fork_state_note_worker_leave(&st), WEFT_ERR_INVALID);
    CHECK(weft_fork_state_is_creator(NULL) == 0);
    CHECK(weft_fork_state_is_child(NULL) == 0);
    CHECK(weft_fork_state_is_zygote_safe(NULL) == 0);
    weft_fork_state_destroy(&st);
    weft_fork_state_destroy(&st); /* idempotent */
    CHECK_RC(weft_fork_state_reset(&st), WEFT_ERR_INVALID);
}

static void test_atfork_order_and_unregister(void)
{
    weft_fork_state st;
    int prep[2], par[2], ch[2];
    int status = 0;
    pid_t pid;
    uint64_t id_a = 0, id_b = 0;
    char bp[16], bpar[16], bch[16];

    CHECK(pipe(prep) == 0 && pipe(par) == 0 && pipe(ch) == 0);
    memset(&st, 0, sizeof(st));
    CHECK_RC(weft_fork_state_init(&st), WEFT_OK);
    CHECK_RC(weft_fork_state_set_worker_count(&st, 7), WEFT_OK);
    g_log.prep_fd = prep[1];
    g_log.par_fd = par[1];
    g_log.ch_fd = ch[1];
    g_log.state = &st;
    g_log.check_child_reset = 1;
    g_log.child_reset_ok = 0;

    CHECK_RC(weft_fork_atfork_register(&st, cb_prep_a, cb_parent_a,
                                       cb_child_a, NULL, &id_a),
             WEFT_OK);
    CHECK(id_a != 0);
    CHECK_RC(weft_fork_atfork_register(&st, cb_prep_b, cb_parent_b,
                                       cb_child_b, NULL, &id_b),
             WEFT_OK);
    CHECK(id_b != 0 && id_b != id_a);
    CHECK(weft_fork_atfork_registered_count(&st) == 2);

    /* invalid registrations */
    CHECK_RC(weft_fork_atfork_register(&st, NULL, NULL, NULL, NULL, &id_b),
             WEFT_ERR_INVALID);
    CHECK_RC(weft_fork_atfork_register(NULL, cb_prep_a, NULL, NULL, NULL,
                                       &id_b),
             WEFT_ERR_INVALID);

    fflush(stdout);
    pid = fork();
    if (pid == 0) {
        alarm(10);
        /* child atfork callbacks already ran; state reset must be visible
         * inside cb_child_b. */
        _exit(g_log.child_reset_ok ? 0 : 1);
    }
    CHECK(pid > 0);
    close(prep[1]);
    close(par[1]);
    close(ch[1]);
    CHECK(waitpid(pid, &status, 0) == pid);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(read_markers(prep[0], bp, sizeof(bp)) == 2 && strcmp(bp, "BA") == 0);
    CHECK(read_markers(par[0], bpar, sizeof(bpar)) == 2 &&
          strcmp(bpar, "AB") == 0);
    CHECK(read_markers(ch[0], bch, sizeof(bch)) == 2 &&
          strcmp(bch, "AB") == 0);
    close(prep[0]);
    close(par[0]);
    close(ch[0]);

    /* parent state retains creator identity, worker count and did count fork */
    CHECK(st.is_child == 0);
    CHECK(st.creator_pid == getpid());
    CHECK(st.worker_count == 7);
    CHECK(st.fork_count == 1);

    /* unregister A: only B remains in all phases */
    CHECK_RC(weft_fork_atfork_unregister(&st, id_a), WEFT_OK);
    CHECK(weft_fork_atfork_registered_count(&st) == 1);
    CHECK_RC(weft_fork_atfork_unregister(&st, id_a), WEFT_ERR_NOT_FOUND);
    CHECK_RC(weft_fork_atfork_unregister(&st, 0), WEFT_ERR_INVALID);

    CHECK(pipe(prep) == 0 && pipe(par) == 0 && pipe(ch) == 0);
    g_log.prep_fd = prep[1];
    g_log.par_fd = par[1];
    g_log.ch_fd = ch[1];
    g_log.child_reset_ok = 0;
    fflush(stdout);
    pid = fork();
    if (pid == 0) {
        alarm(10);
        _exit(g_log.child_reset_ok ? 0 : 1);
    }
    CHECK(pid > 0);
    close(prep[1]);
    close(par[1]);
    close(ch[1]);
    status = 0;
    CHECK(waitpid(pid, &status, 0) == pid);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(read_markers(prep[0], bp, sizeof(bp)) == 1 && strcmp(bp, "B") == 0);
    CHECK(read_markers(par[0], bpar, sizeof(bpar)) == 1 &&
          strcmp(bpar, "B") == 0);
    CHECK(read_markers(ch[0], bch, sizeof(bch)) == 1 && strcmp(bch, "B") == 0);
    close(prep[0]);
    close(par[0]);
    close(ch[0]);
    CHECK(st.fork_count == 2);

    weft_fork_state_destroy(&st);
    CHECK(weft_fork_atfork_registered_count(&st) == 0);
}

static void test_repeated_fork_and_grandchild(void)
{
    weft_fork_state st;
    int i;

    memset(&st, 0, sizeof(st));
    CHECK_RC(weft_fork_state_init(&st), WEFT_OK);
    for (i = 0; i < 5; i++) {
        int status = 0;
        pid_t pid;
        fflush(stdout);
        pid = fork();
        if (pid == 0) {
            alarm(10);
            /* state automatically reset by fork proxy */
            int ok = st.is_child == 1 &&
                     st.creator_pid == getppid() &&
                     st.current_pid == getpid() &&
                     st.worker_count == 0 &&
                     st.child_reset_count == 1 &&
                     st.fork_count == (unsigned)(i + 1) &&
                     st.generation == 2;
            if (!ok)
                _exit(1);
            /* grandchild fork from child: state resets again and generation
             * advances again. */
            pid_t g = fork();
            if (g == 0) {
                alarm(10);
                int gok = st.is_child == 1 &&
                          st.current_pid == getpid() &&
                          st.child_reset_count == 2 &&
                          st.generation == 3 &&
                          st.fork_count == (unsigned)(i + 2);
                _exit(gok ? 0 : 2);
            }
            if (g < 0)
                _exit(3);
            int gs = 0;
            if (waitpid(g, &gs, 0) != g || !WIFEXITED(gs) ||
                WEXITSTATUS(gs) != 0)
                _exit(4);
            _exit(0);
        }
        CHECK(pid > 0);
        if (pid > 0) {
            CHECK(waitpid(pid, &status, 0) == pid);
            CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
        }
    }
    CHECK(st.is_child == 0);
    CHECK(st.worker_count == 0);
    CHECK(st.child_reset_count == 0);
    /* parent fork_count is incremented by prepare for each fork. */
    CHECK(st.fork_count == 5);
    weft_fork_state_destroy(&st);
}

struct conc_arg {
    weft_fork_state *st;
    int id;
    int ok;
};

static void *concurrent_reg_thread(void *arg)
{
    struct conc_arg *a = (struct conc_arg *)arg;
    int ok = 1;
    for (int i = 0; i < 300; i++) {
        uint64_t id = 0;
        if (weft_fork_atfork_register(a->st, cb_prep_a, cb_parent_a,
                                      cb_child_a, NULL, &id) != WEFT_OK) {
            ok = 0;
            break;
        }
        if (weft_fork_atfork_unregister(a->st, id) != WEFT_OK) {
            ok = 0;
            break;
        }
        if (weft_fork_state_note_worker_enter(a->st) != WEFT_OK) {
            ok = 0;
            break;
        }
        if (weft_fork_state_note_worker_leave(a->st) != WEFT_OK) {
            ok = 0;
            break;
        }
    }
    a->ok = ok;
    return NULL;
}

static void test_concurrency(void)
{
    weft_fork_state st;
    pthread_t th[8];
    struct conc_arg args[8];

    memset(&st, 0, sizeof(st));
    CHECK_RC(weft_fork_state_init(&st), WEFT_OK);
    for (int i = 0; i < 8; i++) {
        args[i].st = &st;
        args[i].id = i;
        args[i].ok = 0;
        CHECK(pthread_create(&th[i], NULL, concurrent_reg_thread,
                             &args[i]) == 0);
    }
    for (int i = 0; i < 8; i++) {
        pthread_join(th[i], NULL);
        CHECK(args[i].ok == 1);
    }
    CHECK(st.worker_count == 0);
    CHECK(weft_fork_atfork_registered_count(&st) == 0);
    weft_fork_state_destroy(&st);
}

/* Task 2.9 red contract: user atfork callbacks must not run with internal
 * fork locks held, and a child callback must re-enter fork APIs safely. */
static weft_fork_state g_f29_user_state;
static volatile int g_f29_prepare_reentered = 0;
static int g_f29_user_write_fd = -1;

static void cb_f29_prepare_reenter(void *user)
{
    unsigned int wc = 999;
    int rc;
    (void)user;
    rc = weft_fork_state_get_worker_count(&g_f29_user_state, &wc);
    if (rc == WEFT_OK && wc == 0)
        g_f29_prepare_reentered = 1;
}

static int probe_f29_prepare_reenter(void *unused)
{
    uint64_t id = 0;
    pid_t pid;
    int status = 0;
    int ok;
    (void)unused;

    memset(&g_f29_user_state, 0, sizeof(g_f29_user_state));
    if (weft_fork_state_init(&g_f29_user_state) != WEFT_OK)
        return 2;
    if (weft_fork_atfork_register(&g_f29_user_state, cb_f29_prepare_reenter,
                                  NULL, NULL, NULL, &id) != WEFT_OK)
        return 3;
    g_f29_prepare_reentered = 0;
    pid = fork();
    if (pid < 0)
        return 4;
    if (pid == 0)
        _exit(0);
    if (waitpid(pid, &status, 0) != pid)
        return 5;
    ok = WIFEXITED(status) && WEXITSTATUS(status) == 0 &&
         g_f29_prepare_reentered == 1;
    weft_fork_state_destroy(&g_f29_user_state);
    return ok ? 0 : 6;
}

static void cb_f29_child_reenter(void *user)
{
    unsigned int wc = 999;
    int rc;
    char c;
    (void)user;
    rc = weft_fork_state_get_worker_count(&g_f29_user_state, &wc);
    c = (rc == WEFT_OK && wc == 0) ? 'K' : 'F';
    if (g_f29_user_write_fd >= 0)
        (void)write(g_f29_user_write_fd, &c, 1);
    c = 'D';
    if (g_f29_user_write_fd >= 0)
        (void)write(g_f29_user_write_fd, &c, 1);
}

static int probe_f29_child_reenter(void *unused)
{
    int fds[2];
    uint64_t id = 0;
    pid_t pid;
    int status = 0;
    char buf[16];
    int n;
    int ok;
    (void)unused;

    if (pipe(fds) != 0)
        return 2;
    memset(&g_f29_user_state, 0, sizeof(g_f29_user_state));
    if (weft_fork_state_init(&g_f29_user_state) != WEFT_OK)
        return 3;
    if (weft_fork_atfork_register(&g_f29_user_state, NULL, NULL,
                                  cb_f29_child_reenter, NULL, &id) != WEFT_OK)
        return 4;
    g_f29_user_write_fd = fds[1];
    pid = fork();
    if (pid < 0)
        return 5;
    if (pid == 0) {
        close(fds[0]);
        _exit(0);
    }
    close(fds[1]);
    g_f29_user_write_fd = -1;
    if (waitpid(pid, &status, 0) != pid)
        return 6;
    n = read_markers(fds[0], buf, sizeof(buf));
    close(fds[0]);
    ok = WIFEXITED(status) && WEXITSTATUS(status) == 0 && n == 2 &&
         strcmp(buf, "KD") == 0;
    weft_fork_state_destroy(&g_f29_user_state);
    return ok ? 0 : 7;
}

static void test_user_atfork_callback_reentry_red(void)
{
    int rc;

    rc = run_probe_with_timeout(probe_f29_prepare_reenter, NULL, 1500);
    if (rc != 0) {
        fprintf(stderr,
                "runtime_fork 2.9 RED: user prepare callback re-entering "
                "fork API failed/hung (rc=%d; internal fork lock held)\n",
                rc);
    }
    CHECK(rc == 0);

    rc = run_probe_with_timeout(probe_f29_child_reenter, NULL, 1500);
    if (rc != 0) {
        fprintf(stderr,
                "runtime_fork 2.9 RED: user child callback re-entering "
                "fork API failed/hung (rc=%d; internal fork lock held)\n",
                rc);
    }
    CHECK(rc == 0);
}

/* ---------------- real engine integration ---------------- */

typedef struct weft_api {
    void *lib;
    weft_ctx *(*load)(const weft_config *);
    int (*unload)(weft_ctx *);
    void *(*dlopen_fn)(weft_ctx *, const char *, int);
    int (*dlclose_fn)(weft_ctx *, void *);
    void *(*dlsym_sig_fn)(weft_ctx *, void *, const char *, const char *);
    const char *(*dlerror_fn)(weft_ctx *);
} weft_api;

static weft_api g_api;

static void *find_lib(const char *name)
{
    char b1[512], b2[512];
    const char *cands[4];
    snprintf(b1, sizeof(b1), "./%s", name);
    snprintf(b2, sizeof(b2), "build/%s", name);
    cands[0] = b1;
    cands[1] = b2;
    cands[2] = name;
    cands[3] = NULL;
    for (int i = 0; cands[i]; i++) {
        void *h = dlopen(cands[i], RTLD_NOW | RTLD_LOCAL);
        if (h)
            return h;
    }
    return NULL;
}

static int load_api(void)
{
    memset(&g_api, 0, sizeof(g_api));
    g_api.lib = find_lib("libweft.so");
    if (!g_api.lib)
        return 0;
    g_api.load = (weft_ctx *(*)(const weft_config *))dlsym(g_api.lib, "weft_load");
    g_api.unload = (int (*)(weft_ctx *))dlsym(g_api.lib, "weft_unload");
    g_api.dlopen_fn = (void *(*)(weft_ctx *, const char *, int))dlsym(g_api.lib, "weft_dlopen");
    g_api.dlclose_fn = (int (*)(weft_ctx *, void *))dlsym(g_api.lib, "weft_dlclose");
    g_api.dlsym_sig_fn = (void *(*)(weft_ctx *, void *, const char *, const char *))dlsym(g_api.lib, "weft_dlsym_with_signature");
    g_api.dlerror_fn = (const char *(*)(weft_ctx *))dlsym(g_api.lib, "weft_dlerror");
    return g_api.load && g_api.unload && g_api.dlopen_fn && g_api.dlclose_fn &&
           g_api.dlsym_sig_fn && g_api.dlerror_fn;
}

static void default_cfg(weft_config *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->dynarec = -1;
    cfg->trace = 0;
    cfg->exit_policy = WEFT_EXIT_LINUX;
    cfg->struct_size = sizeof(*cfg);
    cfg->abi_version = WEFT_ABI_VERSION;
}

#define CHILD_REQUIRE(cond, msg)                                           \
    do {                                                                   \
        if (!(cond)) {                                                     \
            fprintf(stderr, "child FAIL %s:%d: %s\n", __FILE__, __LINE__,  \
                    msg);                                                  \
            _exit(1);                                                      \
        }                                                                  \
    } while (0)

struct integ_args {
    const char *guest;
    const char *log_path;
};

static int open_guest(weft_config *cfg, struct integ_args *a, weft_ctx **w,
                      void **h)
{
    default_cfg(cfg);
    cfg->log_path = a->log_path;
    *w = g_api.load(cfg);
    if (!*w)
        return -1;
    *h = g_api.dlopen_fn(*w, a->guest, RTLD_NOW);
    if (!*h) {
        g_api.unload(*w);
        *w = NULL;
        return -1;
    }
    return 0;
}

static int child_guest_fork_semantics(void *arg)
{
    struct integ_args *a = (struct integ_args *)arg;
    weft_config cfg;
    weft_ctx *w = NULL;
    void *h = NULL;
    void *stub;
    int (*fn)(void);

    CHILD_REQUIRE(open_guest(&cfg, a, &w, &h) == 0, "open guest");
    stub = g_api.dlsym_sig_fn(w, h, "guest_fork_child_call", "iFv");
    CHILD_REQUIRE(stub != NULL, "dlsym guest_fork_child_call");
    memcpy(&fn, &stub, sizeof(fn));
    CHILD_REQUIRE(fn() == 0, "guest_fork_child_call failed");

    stub = g_api.dlsym_sig_fn(w, h, "guest_fork_tls", "iFv");
    CHILD_REQUIRE(stub != NULL, "dlsym guest_fork_tls");
    memcpy(&fn, &stub, sizeof(fn));
    CHILD_REQUIRE(fn() == 0, "guest_fork_tls failed");

    stub = g_api.dlsym_sig_fn(w, h, "guest_atfork_pthread", "iFv");
    CHILD_REQUIRE(stub != NULL, "dlsym guest_atfork_pthread");
    memcpy(&fn, &stub, sizeof(fn));
    CHILD_REQUIRE(fn() == 0, "guest_atfork_pthread failed");

    stub = g_api.dlsym_sig_fn(w, h, "guest_atfork_register", "iFv");
    CHILD_REQUIRE(stub != NULL, "dlsym guest_atfork_register");
    memcpy(&fn, &stub, sizeof(fn));
    CHILD_REQUIRE(fn() == 0, "guest_atfork_register failed");

    g_api.dlclose_fn(w, h);
    CHILD_REQUIRE(g_api.unload(w) == WEFT_OK, "unload");
    return 0;
}

static int child_host_fork_unload(void *arg)
{
    struct integ_args *a = (struct integ_args *)arg;
    weft_config cfg;
    weft_ctx *w = NULL;
    void *h = NULL;
    void *stub;
    int (*add_fn)(int, int);
    pid_t pid;
    int status = 0;

    CHILD_REQUIRE(open_guest(&cfg, a, &w, &h) == 0, "open guest");
    stub = g_api.dlsym_sig_fn(w, h, "guest_add", "iFii");
    CHILD_REQUIRE(stub != NULL, "dlsym add");
    memcpy(&add_fn, &stub, sizeof(add_fn));
    CHILD_REQUIRE(add_fn(2, 3) == 5, "setup guest call");

    fflush(stdout);
    pid = fork();
    CHILD_REQUIRE(pid >= 0, "host fork");
    if (pid == 0) {
        alarm(10);
        if (add_fn(20, 22) != 42)
            _exit(71);
        if (g_api.unload(w) != WEFT_OK)
            _exit(72);
        _exit(73);
    }
    status = 0;
    CHILD_REQUIRE(waitpid(pid, &status, 0) == pid, "wait host child");
    CHILD_REQUIRE(WIFEXITED(status) && WEXITSTATUS(status) == 73,
                  "host fork child guest/unload exit code");
    CHILD_REQUIRE(add_fn(40, 2) == 42, "parent guest call after child unload");
    g_api.dlclose_fn(w, h);
    CHILD_REQUIRE(g_api.unload(w) == WEFT_OK, "parent unload");
    return 0;
}

static int child_host_fork_with_workers(void *arg)
{
    struct integ_args *a = (struct integ_args *)arg;
    weft_config cfg;
    weft_ctx *w = NULL;
    void *h = NULL;
    void *stub;
    int (*spawn_fn)(int, int);
    int (*join_fn)(void);
    int (*add_fn)(int, int);
    int pfd[2];
    pid_t pid;
    int status = 0;

    CHILD_REQUIRE(open_guest(&cfg, a, &w, &h) == 0, "open guest");
    stub = g_api.dlsym_sig_fn(w, h, "guest_spawn_waiters", "iFii");
    CHILD_REQUIRE(stub != NULL, "dlsym spawn");
    memcpy(&spawn_fn, &stub, sizeof(spawn_fn));
    stub = g_api.dlsym_sig_fn(w, h, "guest_join_waiters", "iFv");
    CHILD_REQUIRE(stub != NULL, "dlsym join");
    memcpy(&join_fn, &stub, sizeof(join_fn));
    stub = g_api.dlsym_sig_fn(w, h, "guest_add", "iFii");
    CHILD_REQUIRE(stub != NULL, "dlsym add");
    memcpy(&add_fn, &stub, sizeof(add_fn));

    CHILD_REQUIRE(pipe(pfd) == 0, "pipe");
    CHILD_REQUIRE(spawn_fn(2, pfd[0]) == 0, "spawn guest waiters");

    fflush(stdout);
    pid = fork();
    CHILD_REQUIRE(pid >= 0, "host fork while guest workers active");
    if (pid == 0) {
        alarm(10);
        if (add_fn(11, 12) != 23)
            _exit(81);
        if (g_api.unload(w) != WEFT_OK)
            _exit(82);
        _exit(83);
    }
    status = 0;
    CHILD_REQUIRE(waitpid(pid, &status, 0) == pid, "wait worker fork child");
    CHILD_REQUIRE(WIFEXITED(status) && WEXITSTATUS(status) == 83,
                  "worker fork child failed");
    {
        char bytes[2] = { 'x', 'x' };
        CHILD_REQUIRE(write(pfd[1], bytes, 2) == 2, "release waiters");
    }
    CHILD_REQUIRE(join_fn() == 0, "join guest waiters");
    close(pfd[0]);
    close(pfd[1]);
    CHILD_REQUIRE(add_fn(50, 7) == 57, "parent guest call after workers");
    g_api.dlclose_fn(w, h);
    CHILD_REQUIRE(g_api.unload(w) == WEFT_OK, "parent unload");
    return 0;
}

static int child_guest_exit45(void *arg)
{
    struct integ_args *a = (struct integ_args *)arg;
    weft_config cfg;
    weft_ctx *w = NULL;
    void *h = NULL;
    void *stub;
    int (*exit_fn)(void);
    pid_t pid;
    int status = 0;

    CHILD_REQUIRE(open_guest(&cfg, a, &w, &h) == 0, "open guest");
    stub = g_api.dlsym_sig_fn(w, h, "guest_exit45_direct", "iFv");
    CHILD_REQUIRE(stub != NULL, "dlsym exit45");
    memcpy(&exit_fn, &stub, sizeof(exit_fn));
    fflush(stdout);
    pid = fork();
    CHILD_REQUIRE(pid >= 0, "fork grandchild");
    if (pid == 0) {
        alarm(10);
        exit_fn();
        _exit(99);
    }
    status = 0;
    CHILD_REQUIRE(waitpid(pid, &status, 0) == pid, "wait exit45 child");
    CHILD_REQUIRE(WIFEXITED(status) && WEXITSTATUS(status) == 45,
                  "guest exit(45) child status");
    g_api.dlclose_fn(w, h);
    CHILD_REQUIRE(g_api.unload(w) == WEFT_OK, "parent unload");
    return 0;
}

static int wait_limited(pid_t pid, int *status)
{
    struct timespec start, now;
    struct timespec pause_ts = {0, 10 * 1000 * 1000};
    clock_gettime(CLOCK_MONOTONIC, &start);
    for (;;) {
        pid_t r = waitpid(pid, status, WNOHANG);
        if (r == pid)
            return 0;
        if (r < 0)
            return -1;
        clock_gettime(CLOCK_MONOTONIC, &now);
        if ((now.tv_sec - start.tv_sec) >= 20) {
            kill(pid, SIGKILL);
            waitpid(pid, status, 0);
            return 1;
        }
        nanosleep(&pause_ts, NULL);
    }
}

static int run_child(int (*fn)(void *), void *arg)
{
    pid_t pid;
    int status = 0;
    fflush(stdout);
    pid = fork();
    if (pid < 0)
        return 0;
    if (pid == 0) {
        int rc = fn(arg);
        _exit(rc == 0 ? 0 : 1);
    }
    if (wait_limited(pid, &status) != 0)
        return 0;
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

/* Task 2.9 integration red contract: a user child callback registered through
 * the fork proxy must run after all internal context/module locks are reset,
 * and non-quiescent forks must not hand the child a dangling active count. */
static int g_f29_int_pipe_w = -1;
static weft_fork_state g_f29_int_state;

static void cb_f29_int_child_api(void *user)
{
    char c = 'C';
    weft_ctx *nw;
    (void)user;
    if (g_f29_int_pipe_w >= 0)
        (void)write(g_f29_int_pipe_w, &c, 1);
    nw = g_api.load(NULL);
    c = nw != NULL ? 'N' : 'F';
    if (g_f29_int_pipe_w >= 0)
        (void)write(g_f29_int_pipe_w, &c, 1);
    if (nw != NULL)
        (void)g_api.unload(nw);
}

static int probe_f29_user_child_active_ctx(void *arg)
{
    int fds[2];
    weft_ctx *w;
    uint64_t id = 0;
    pid_t pid;
    int status = 0;
    char buf[16];
    int n;
    int ok;
    (void)arg;

    if (pipe(fds) != 0)
        return 2;
    /* Register the static fork proxy before the shared libweft context exists
     * so its child callback runs while context_atfork_child has not run. */
    memset(&g_f29_int_state, 0, sizeof(g_f29_int_state));
    if (weft_fork_state_init(&g_f29_int_state) != WEFT_OK)
        return 3;
    w = g_api.load(NULL);
    if (w == NULL)
        return 4;
    {
        extern void weft_fork_register_late_atfork(void);
        weft_fork_register_late_atfork();
    }
    if (weft_fork_atfork_register(&g_f29_int_state, NULL, NULL,
                                  cb_f29_int_child_api, NULL,
                                  &id) != WEFT_OK)
        return 5;
    g_f29_int_pipe_w = fds[1];
    fflush(NULL);
    pid = fork();
    if (pid < 0)
        return 6;
    if (pid == 0) {
        close(fds[0]);
        _exit(0);
    }
    close(fds[1]);
    g_f29_int_pipe_w = -1;
    if (waitpid(pid, &status, 0) != pid)
        return 7;
    n = read_markers(fds[0], buf, sizeof(buf));
    close(fds[0]);
    ok = WIFEXITED(status) && WEXITSTATUS(status) == 0 && n == 2 &&
         strcmp(buf, "CN") == 0;
    weft_fork_state_destroy(&g_f29_int_state);
    (void)g_api.unload(w);
    return ok ? 0 : 8;
}

struct f29_block_arg {
    int (*fn)(int, int);
    int notify_w;
    int block_r;
    int ret;
};

static void *f29_block_worker(void *p)
{
    struct f29_block_arg *a = (struct f29_block_arg *)p;
    a->ret = a->fn(a->notify_w, a->block_r);
    return NULL;
}

struct f29_release_arg {
    int fd;
    int delay_us;
};

static void *f29_release_worker(void *p)
{
    struct f29_release_arg *a = (struct f29_release_arg *)p;
    char c = 'X';
    usleep((useconds_t)a->delay_us);
    (void)write(a->fd, &c, 1);
    return NULL;
}

static int probe_f29_nonquiet_active_fork(void *arg)
{
    struct integ_args *a = (struct integ_args *)arg;
    weft_config cfg;
    weft_ctx *w = NULL;
    void *h = NULL;
    void *stub;
    int (*block_fn)(int, int);
    int notify_p[2], block_p[2];
    struct f29_block_arg ba;
    struct f29_release_arg ra;
    pthread_t worker, releaser;
    pid_t pid;
    int status = 0;
    char c;
    int ok;

    if (open_guest(&cfg, a, &w, &h) != 0)
        return 2;
    stub = g_api.dlsym_sig_fn(w, h, "guest_block_pipe", "iFii");
    if (stub == NULL)
        return 3;
    memcpy(&block_fn, &stub, sizeof(block_fn));
    if (pipe(notify_p) != 0 || pipe(block_p) != 0)
        return 4;
    ba.fn = block_fn;
    ba.notify_w = notify_p[1];
    ba.block_r = block_p[0];
    ba.ret = -999;
    if (pthread_create(&worker, NULL, f29_block_worker, &ba) != 0)
        return 5;
    if (read(notify_p[0], &c, 1) != 1)
        return 6;
    ra.fd = block_p[1];
    ra.delay_us = 120000;
    if (pthread_create(&releaser, NULL, f29_release_worker, &ra) != 0)
        return 7;

    fflush(NULL);
    pid = fork();
    if (pid < 0)
        return 8;
    if (pid == 0) {
        int rc;
        alarm(5);
        rc = g_api.unload(w);
        _exit(rc == WEFT_OK ? 0 : 42);
    }
    if (wait_probe_timeout(pid, 6000, &status) != 0)
        return 9;
    pthread_join(releaser, NULL);
    pthread_join(worker, NULL);
    close(notify_p[0]);
    close(notify_p[1]);
    close(block_p[1]);
    ok = WIFEXITED(status) && WEXITSTATUS(status) == 0 && ba.ret == 42;
    if (!ok) {
        fprintf(stderr,
                "runtime_fork 2.9 probe: active fork child status=%s%d "
                "worker_ret=%d\n",
                WIFSIGNALED(status) ? "signal=" : "exit=",
                WIFSIGNALED(status) ? WTERMSIG(status)
                                    : (WIFEXITED(status) ? WEXITSTATUS(status)
                                                         : -1),
                ba.ret);
    }
    g_api.dlclose_fn(w, h);
    (void)g_api.unload(w);
    close(block_p[0]);
    return ok ? 0 : 10;
}

/* Task 2.10 review regression: fork during new load init must not ABBA
 * deadlock g_fork_lock <-> g_load_lock. */
struct f210_load_arg {
    const char *fifo;
    weft_ctx *w;
    int start_fd;
    long tid;
};

static void *f210_load_thread(void *p)
{
    struct f210_load_arg *a = (struct f210_load_arg *)p;
    weft_config cfg;
    char c = 'S';
    __atomic_store_n(&a->tid, test_current_tid(), __ATOMIC_RELEASE);
    default_cfg(&cfg);
    cfg.log_path = a->fifo;
    if (a->start_fd >= 0)
        (void)write(a->start_fd, &c, 1);
    a->w = g_api.load(&cfg);
    return NULL;
}

struct f210_fork_arg {
    int start_fd;
    int ok;
    int child_exit;
};

static void *f210_fork_thread(void *p)
{
    struct f210_fork_arg *a = (struct f210_fork_arg *)p;
    pid_t pid;
    int status = 0;
    char c = 'G';
    if (a->start_fd >= 0)
        (void)write(a->start_fd, &c, 1);
    fflush(NULL);
    pid = fork();
    if (pid < 0) {
        a->ok = 0;
        return NULL;
    }
    if (pid == 0) {
        alarm(3);
        _exit(0);
    }
    if (waitpid(pid, &status, 0) != pid) {
        a->ok = 0;
        return NULL;
    }
    a->child_exit = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    a->ok = WIFEXITED(status) && WEXITSTATUS(status) == 0;
    return NULL;
}

static long g_f210_fork_tid = 0;

struct f210_sync_fork_arg {
    int start_fd;
    int ok;
    int child_exit;
};

static void *f210_sync_fork_thread(void *p)
{
    struct f210_sync_fork_arg *a = (struct f210_sync_fork_arg *)p;
    pid_t pid;
    int status = 0;
    char c = 'G';

    __atomic_store_n(&g_f210_fork_tid, test_current_tid(),
                     __ATOMIC_RELEASE);
    if (write(a->start_fd, &c, 1) != 1) {
        a->ok = 0;
        return NULL;
    }
    fflush(NULL);
    pid = fork();
    if (pid < 0) {
        a->ok = 0;
        return NULL;
    }
    if (pid == 0) {
        alarm(3);
        _exit(0);
    }
    if (waitpid(pid, &status, 0) != pid) {
        a->ok = 0;
        return NULL;
    }
    a->child_exit = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    a->ok = WIFEXITED(status) && WEXITSTATUS(status) == 0;
    return NULL;
}

static int probe_f210_load_fork_abba(void *arg)
{
    struct integ_args *a = (struct integ_args *)arg;
    char fifo_path[1024];
    int start_p[2];
    int fifo_fd;
    char c;
    pthread_t load_th, fork_th;
    struct f210_load_arg la;
    struct f210_fork_arg fa;
    int ok = 1;

    snprintf(fifo_path, sizeof(fifo_path), "%s.load_fifo", a->log_path);
    (void)unlink(fifo_path);
    if (mkfifo(fifo_path, 0600) != 0)
        return 2;
    if (pipe(start_p) != 0) {
        unlink(fifo_path);
        return 3;
    }
    memset(&la, 0, sizeof(la));
    la.fifo = fifo_path;
    la.start_fd = start_p[1];
    if (pthread_create(&load_th, NULL, f210_load_thread, &la) != 0)
        return 4;
    if (read(start_p[0], &c, 1) != 1 || c != 'S')
        ok = 0;
    /* Wait until thread A is blocked opening the FIFO while holding
     * g_load_lock during load initialization. */
    if (wait_thread_blocked(__atomic_load_n(&la.tid, __ATOMIC_ACQUIRE),
                            4000) != 0)
        ok = 0;
    memset(&fa, 0, sizeof(fa));
    fa.start_fd = start_p[1];
    if (pthread_create(&fork_th, NULL, f210_fork_thread, &fa) != 0)
        ok = 0;
    /* Wait for the fork thread to signal that it is about to call fork(). */
    if (read(start_p[0], &c, 1) != 1 || c != 'G')
        ok = 0;
    /* Provide the FIFO reader so A can continue through load/runtime setup. */
    fifo_fd = open(fifo_path, O_RDWR | O_NONBLOCK);
    if (fifo_fd < 0)
        ok = 0;
    pthread_join(load_th, NULL);
    pthread_join(fork_th, NULL);
    if (la.w == NULL || !fa.ok || fa.child_exit != 0)
        ok = 0;
    if (la.w != NULL) {
        if (g_api.unload(la.w) != WEFT_OK)
            ok = 0;
    }
    if (fifo_fd >= 0)
        close(fifo_fd);
    close(start_p[0]);
    close(start_p[1]);
    unlink(fifo_path);
    return ok ? 0 : 5;
}

/* Task 2.10 review regression: fork while another thread is in final unload
 * cleanup (guest fini blocked) must wait for cleanup to finish; child must not
 * inherit a LIVE half-torn context or double-clean the torn engine. */
static volatile int g_f210_unload_rc = -999;

struct f210_unload_arg {
    weft_ctx *w;
};

static void *f210_unload_thread(void *p)
{
    struct f210_unload_arg *a = (struct f210_unload_arg *)p;
    g_f210_unload_rc = g_api.unload(a->w);
    return NULL;
}

struct f210_release_arg {
    int fd;
    long wait_tid;
};

static void *f210_release_thread(void *p)
{
    struct f210_release_arg *a = (struct f210_release_arg *)p;
    char c = 'X';
    (void)wait_thread_blocked(a->wait_tid, 4000);
    (void)write(a->fd, &c, 1);
    return NULL;
}

static int probe_f210_unload_cleanup_fork(void *arg)
{
    struct integ_args *a = (struct integ_args *)arg;
    weft_config cfg;
    weft_ctx *w = NULL;
    void *h = NULL;
    void *stub;
    int (*set_fini_fd)(int, int);
    int notify_p[2];
    int block_p[2];
    pthread_t unload_th, release_th;
    struct f210_unload_arg ua;
    struct f210_release_arg ra;
    pid_t pid;
    int status = 0;
    char c;
    int ok = 1;

    if (open_guest(&cfg, a, &w, &h) != 0)
        return 2;
    stub = g_api.dlsym_sig_fn(w, h, "guest_set_fini_fd", "iFii");
    if (stub == NULL)
        return 3;
    memcpy(&set_fini_fd, &stub, sizeof(set_fini_fd));
    if (pipe(notify_p) != 0 || pipe(block_p) != 0)
        return 4;
    /* Guest destructor notifies main via notify_p[1] and blocks on
     * block_p[0] until the releaser writes block_p[1]. */
    if (set_fini_fd(block_p[0], notify_p[1]) != 42)
        return 11;
    g_f210_unload_rc = -999;
    ua.w = w;
    if (pthread_create(&unload_th, NULL, f210_unload_thread, &ua) != 0)
        return 5;
    if (read(notify_p[0], &c, 1) != 1 || c != 'F')
        return 6;
    /* Guest fini is now blocked inside unload cleanup. The releaser waits
     * deterministically until the forking thread blocks in prepare's unload
     * wait, then unblocks cleanup. */
    ra.fd = block_p[1];
    ra.wait_tid = test_current_tid();
    if (pthread_create(&release_th, NULL, f210_release_thread, &ra) != 0)
        return 7;
    fflush(NULL);
    pid = fork();
    if (pid < 0)
        return 8;
    if (pid == 0) {
        int rc;
        weft_ctx *nw;
        alarm(4);
        rc = g_api.unload(w);
        if (rc != WEFT_ERR_NOT_FOUND)
            _exit(60);
        nw = g_api.load(NULL);
        if (nw == NULL)
            _exit(61);
        if (g_api.unload(nw) != WEFT_OK)
            _exit(62);
        _exit(0);
    }
    pthread_join(release_th, NULL);
    pthread_join(unload_th, NULL);
    if (wait_probe_timeout(pid, 6000, &status) != 0)
        return 9;
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0 ||
        g_f210_unload_rc != WEFT_OK)
        ok = 0;
    close(notify_p[0]);
    close(notify_p[1]);
    close(block_p[0]);
    close(block_p[1]);
    return ok ? 0 : 10;
}

/* Task 2.10 review regressions:
 * 1) unload cleanup re-enters weft_load while another thread forks
 *    (must not deadlock on g_load_lock / unload condvar);
 * 2) fork during first-load initialization (early child-only atfork reset
 *    must let the child fail safely without hanging on inherited locks);
 * 3) fork from inside this thread's own unload cleanup (torn child must not
 *    reuse half-torn context or clean the partially torn engine). */

/* Run weft_load re-entry on the unload-cleanup thread via a host signal
 * handler (host callback dispatchers reject calls once the context is
 * closing). The handler runs while the context is closing inside cleanup. */
static volatile sig_atomic_t g_f210_sig_done = 0;
static volatile sig_atomic_t g_f210_sig_err_ok = 0;
static weft_ctx *volatile g_f210_sig_nw = NULL;

static void f210_reenter_signal_handler(int sig)
{
    weft_ctx *nw;
    (void)sig;
    nw = g_api.load(NULL);
    g_f210_sig_nw = nw;
    if (nw == NULL) {
        const char *err = g_api.dlerror_fn(NULL);
        g_f210_sig_err_ok = err != NULL && err[0] != '\0';
    } else {
        (void)g_api.unload(nw);
    }
    g_f210_sig_done = 1;
}

static int probe_f210_cleanup_reentry_load_fork(void *arg)
{
    struct integ_args *a = (struct integ_args *)arg;
    weft_config cfg;
    weft_ctx *w = NULL;
    void *h = NULL;
    void *stub;
    int (*set_fini_mode)(int, int, int);
    int notify_p[2], block_p[2], start_p[2];
    pthread_t unload_th, fork_th;
    struct f210_unload_arg ua;
    struct f210_sync_fork_arg fa;
    struct sigaction sa, old_sa;
    struct timespec start, now;
    int sig_done = 0;
    char c;
    int ok = 1;

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = f210_reenter_signal_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    if (sigaction(SIGUSR1, &sa, &old_sa) != 0)
        return 13;
    g_f210_sig_done = 0;
    g_f210_sig_err_ok = 0;
    g_f210_sig_nw = NULL;
    default_cfg(&cfg);
    cfg.log_path = a->log_path;
    w = g_api.load(&cfg);
    if (w == NULL) {
        (void)sigaction(SIGUSR1, &old_sa, NULL);
        return 2;
    }
    h = g_api.dlopen_fn(w, a->guest, RTLD_NOW);
    if (h == NULL) {
        (void)g_api.unload(w);
        (void)sigaction(SIGUSR1, &old_sa, NULL);
        return 2;
    }
    stub = g_api.dlsym_sig_fn(w, h, "guest_set_fini_mode", "iFiii");
    if (stub == NULL) {
        (void)sigaction(SIGUSR1, &old_sa, NULL);
        return 3;
    }
    memcpy(&set_fini_mode, &stub, sizeof(set_fini_mode));
    if (pipe(notify_p) != 0 || pipe(block_p) != 0 || pipe(start_p) != 0)
        return 4;
    if (set_fini_mode(1, block_p[0], notify_p[1]) != 42)
        return 5;
    g_f210_unload_rc = -999;
    ua.w = w;
    if (pthread_create(&unload_th, NULL, f210_unload_thread, &ua) != 0)
        return 6;
    if (read(notify_p[0], &c, 1) != 1 || c != 'F')
        return 7;
    memset(&fa, 0, sizeof(fa));
    fa.start_fd = start_p[1];
    if (pthread_create(&fork_th, NULL, f210_sync_fork_thread, &fa) != 0)
        return 8;
    if (read(start_p[0], &c, 1) != 1 || c != 'G')
        return 9;
    if (wait_thread_blocked(__atomic_load_n(&g_f210_fork_tid,
                                            __ATOMIC_ACQUIRE),
                            4000) != 0)
        ok = 0;
    /* The fork thread is blocked in prepare waiting for unload completion.
     * Deliver SIGUSR1 to the unload-cleanup thread so the handler re-enters
     * weft_load on that thread; the old implementation holds g_load_lock in
     * prepare and deadlocks here, the fixed one releases it while waiting. */
    (void)pthread_kill(unload_th, SIGUSR1);
    clock_gettime(CLOCK_MONOTONIC, &start);
    for (;;) {
        if (__atomic_load_n(&g_f210_sig_done, __ATOMIC_ACQUIRE)) {
            sig_done = 1;
            break;
        }
        clock_gettime(CLOCK_MONOTONIC, &now);
        if ((long long)(now.tv_sec - start.tv_sec) * 1000LL +
                (long long)(now.tv_nsec - start.tv_nsec) / 1000000LL >=
            4000)
            break;
        sched_yield();
    }
    c = 'X';
    (void)write(block_p[1], &c, 1);
    pthread_join(fork_th, NULL);
    pthread_join(unload_th, NULL);
    if (!sig_done || g_f210_sig_nw != NULL ||
        !__atomic_load_n(&g_f210_sig_err_ok, __ATOMIC_ACQUIRE))
        ok = 0;
    if (g_f210_unload_rc != WEFT_OK || !fa.ok || fa.child_exit != 0)
        ok = 0;
    close(notify_p[0]);
    close(notify_p[1]);
    close(block_p[0]);
    close(block_p[1]);
    close(start_p[0]);
    close(start_p[1]);
    (void)sigaction(SIGUSR1, &old_sa, NULL);
    return ok ? 0 : 10;
}

struct f210_first_load_arg {
    const char *fifo;
    int start_fd;
    long tid;
    weft_ctx *w;
};

static void *f210_first_load_thread(void *p)
{
    struct f210_first_load_arg *a = (struct f210_first_load_arg *)p;
    weft_config cfg;
    char c = 'S';
    __atomic_store_n(&a->tid, test_current_tid(), __ATOMIC_RELEASE);
    default_cfg(&cfg);
    cfg.log_path = a->fifo;
    if (write(a->start_fd, &c, 1) != 1)
        return NULL;
    a->w = g_api.load(&cfg);
    return NULL;
}

static int probe_f210_first_load_fork(void *arg)
{
    struct integ_args *a = (struct integ_args *)arg;
    char fifo_path[1024];
    int start_p[2];
    int fifo_fd = -1;
    char c;
    pthread_t load_th;
    struct f210_first_load_arg la;
    pid_t pid;
    int status = 0;
    int ok = 1;

    snprintf(fifo_path, sizeof(fifo_path), "%s.first_load_fifo",
             a->log_path);
    (void)unlink(fifo_path);
    if (mkfifo(fifo_path, 0600) != 0)
        return 2;
    if (pipe(start_p) != 0) {
        unlink(fifo_path);
        return 3;
    }
    memset(&la, 0, sizeof(la));
    la.fifo = fifo_path;
    la.start_fd = start_p[1];
    if (pthread_create(&load_th, NULL, f210_first_load_thread, &la) != 0)
        return 4;
    if (read(start_p[0], &c, 1) != 1)
        ok = 0;
    /* The load thread blocks opening the FIFO while holding g_load_lock
     * during first-load initialization. */
    if (wait_thread_blocked(__atomic_load_n(&la.tid, __ATOMIC_ACQUIRE),
                            4000) != 0)
        ok = 0;
    fflush(NULL);
    pid = fork();
    if (pid < 0)
        return 5;
    if (pid == 0) {
        weft_ctx *nw;
        const char *err;
        alarm(3);
        nw = g_api.load(NULL);
        if (nw != NULL)
            _exit(60);
        err = g_api.dlerror_fn(NULL);
        if (err == NULL || err[0] == '\0')
            _exit(61);
        if (g_api.unload(NULL) != WEFT_ERR_INVALID)
            _exit(62);
        _exit(0);
    }
    if (wait_probe_timeout(pid, 4000, &status) != 0 ||
        !WIFEXITED(status) || WEXITSTATUS(status) != 0)
        ok = 0;
    fifo_fd = open(fifo_path, O_RDWR | O_NONBLOCK);
    if (fifo_fd < 0)
        ok = 0;
    pthread_join(load_th, NULL);
    if (la.w == NULL || g_api.unload(la.w) != WEFT_OK)
        ok = 0;
    if (fifo_fd >= 0)
        close(fifo_fd);
    close(start_p[0]);
    close(start_p[1]);
    unlink(fifo_path);
    return ok ? 0 : 6;
}

static int probe_f210_torn_self_fork(void *arg)
{
    struct integ_args *a = (struct integ_args *)arg;
    weft_config cfg;
    weft_ctx *w = NULL;
    void *h = NULL;
    void *stub;
    int (*set_fini_mode)(int, int, int);
    int notify_p[2];
    pid_t parent_pid;
    int rc;

    if (open_guest(&cfg, a, &w, &h) != 0)
        return 2;
    stub = g_api.dlsym_sig_fn(w, h, "guest_set_fini_mode", "iFiii");
    if (stub == NULL)
        return 3;
    memcpy(&set_fini_mode, &stub, sizeof(set_fini_mode));
    if (pipe(notify_p) != 0)
        return 4;
    if (set_fini_mode(2, -1, notify_p[1]) != 42)
        return 5;
    parent_pid = getpid();
    rc = g_api.unload(w);
    if (getpid() != parent_pid) {
        /* Torn child: unwind of the inherited unload returns an error and
         * the context must not be reused or touch the half-torn engine. */
        weft_ctx *nw;
        const char *err;
        alarm(4);
        if (rc != WEFT_ERR_BUSY)
            _exit(70);
        nw = g_api.load(NULL);
        if (nw != NULL) {
            (void)g_api.unload(nw);
            _exit(71);
        }
        err = g_api.dlerror_fn(NULL);
        if (err == NULL || err[0] == '\0')
            _exit(72);
        if (g_api.unload(w) != WEFT_ERR_BUSY)
            _exit(73);
        _exit(0);
    }
    {
        pid_t child_pid = 0;
        int status = 0;
        int ok = rc == WEFT_OK;
        if (read(notify_p[0], &child_pid, sizeof(child_pid)) !=
                (ssize_t)sizeof(child_pid) ||
            child_pid <= 0)
            ok = 0;
        if (child_pid > 0 &&
            (wait_probe_timeout(child_pid, 6000, &status) != 0 ||
             !WIFEXITED(status) || WEXITSTATUS(status) != 0))
            ok = 0;
        close(notify_p[0]);
        close(notify_p[1]);
        return ok ? 0 : 7;
    }
}

static volatile int g_f29_atexit_stop = 0;

struct f29_churn_arg {
    int (*fn)(int);
    int iterations;
};

static void *f29_churn_worker(void *p)
{
    struct f29_churn_arg *a = (struct f29_churn_arg *)p;
    while (!__atomic_load_n(&g_f29_atexit_stop, __ATOMIC_ACQUIRE))
        (void)a->fn(a->iterations);
    return NULL;
}

static int probe_f29_atexit_fork_stress(void *arg)
{
    struct integ_args *a = (struct integ_args *)arg;
    weft_config cfg;
    weft_ctx *w = NULL;
    void *h = NULL;
    void *stub;
    int (*churn_fn)(int);
    int (*finalize_fn)(void);
    struct f29_churn_arg ca;
    pthread_t workers[4];
    int nworkers = 0;
    int i, attempt;
    int failed = 0;

    if (open_guest(&cfg, a, &w, &h) != 0)
        return 2;
    stub = g_api.dlsym_sig_fn(w, h, "guest_atexit_churn", "iFi");
    if (stub == NULL)
        return 3;
    memcpy(&churn_fn, &stub, sizeof(churn_fn));
    stub = g_api.dlsym_sig_fn(w, h, "guest_cxa_finalize_now", "iFv");
    if (stub == NULL)
        return 4;
    memcpy(&finalize_fn, &stub, sizeof(finalize_fn));
    ca.fn = churn_fn;
    ca.iterations = 2000;
    __atomic_store_n(&g_f29_atexit_stop, 0, __ATOMIC_RELEASE);
    for (i = 0; i < 4; i++) {
        if (pthread_create(&workers[i], NULL, f29_churn_worker, &ca) != 0)
            break;
        nworkers++;
    }
    for (attempt = 0; attempt < 80 && !failed; attempt++) {
        pid_t pid;
        int status = 0;
        fflush(NULL);
        pid = fork();
        if (pid < 0) {
            failed = 1;
            break;
        }
        if (pid == 0) {
            alarm(1);
            (void)finalize_fn();
            _exit(0);
        }
        if (waitpid(pid, &status, 0) != pid) {
            failed = 1;
            break;
        }
        if (WIFSIGNALED(status) &&
            (WTERMSIG(status) == SIGALRM || WTERMSIG(status) == SIGKILL)) {
            fprintf(stderr,
                    "runtime_fork 2.9 RED: forked child deadlocked in "
                    "cleanup after fork during concurrent atexit "
                    "registration (signal %d)\n",
                    WTERMSIG(status));
            failed = 1;
        } else if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            failed = 1;
        }
    }
    __atomic_store_n(&g_f29_atexit_stop, 1, __ATOMIC_RELEASE);
    for (i = 0; i < nworkers; i++)
        pthread_join(workers[i], NULL);
    g_api.dlclose_fn(w, h);
    (void)g_api.unload(w);
    return failed ? 5 : 0;
}

int main(void)
{
    test_state_basics();
    test_atfork_order_and_unregister();
    test_repeated_fork_and_grandchild();
    test_concurrency();
    test_user_atfork_callback_reentry_red();

    if (!load_api()) {
        fprintf(stderr, "FAIL: cannot load libweft.so API from build dir\n");
        return 1;
    }

    {
        char tmp_template[] = "/tmp/weft-fork-unit.XXXXXX";
        char *tmpdir = mkdtemp(tmp_template);
        char guest_src[512], guest_so[512], log_path[512];
        char cmd[2048];
        struct integ_args args;
        int executable = 1;
        char skip_reason[512];

        if (!tmpdir) {
            fprintf(stderr, "FAIL: mkdtemp: %s\n", strerror(errno));
            return 1;
        }
        if (!test_engine_available(skip_reason, sizeof(skip_reason))) {
            printf("[SKIP] runtime.fork: %s\n", skip_reason);
            g_skipped++;
            executable = 0;
        } else if (!test_zig_available()) {
            printf("[SKIP] runtime.fork: zig not available (set "
                   "WEFT_FORCE_NO_ZIG to force)\n");
            g_skipped++;
            executable = 0;
        }
        snprintf(guest_src, sizeof(guest_src), "%s/guest_fork.c", tmpdir);
        snprintf(guest_so, sizeof(guest_so), "%s/guest_fork.so", tmpdir);
        snprintf(log_path, sizeof(log_path), "%s/fork.log", tmpdir);
        if (executable) {
        {
            FILE *f = fopen(guest_src, "w");
            if (!f) {
                fprintf(stderr, "FAIL: cannot create guest source\n");
                return 1;
            }
            fputs("#define _GNU_SOURCE\n"
                  "#include <errno.h>\n"
                  "#include <pthread.h>\n"
                  "#include <stdint.h>\n"
                  "#include <stdlib.h>\n"
                  "#include <string.h>\n"
                  "#include <sys/wait.h>\n"
                  "#include <unistd.h>\n"
                  "#define EXPORT __attribute__((visibility(\"default\")))\n"
                  "EXPORT int guest_add(int a, int b) { return a + b; }\n"
                  "static int wait_child(pid_t p, int *st) {\n"
                  "    for (;;) { pid_t r = waitpid(p, st, 0); if (r == p) return 0;\n"
                  "        if (r < 0 && errno == EINTR) continue; return -1; }\n"
                  "}\n"
                  "EXPORT int guest_fork_child_call(void) {\n"
                  "    pid_t p = fork(); int st = 0;\n"
                  "    if (p < 0) return 110;\n"
                  "    if (p == 0) { _exit(guest_add(20, 3) == 23 ? 23 : 99); }\n"
                  "    if (wait_child(p, &st) != 0) return 101;\n"
                  "    if (!WIFEXITED(st) || WEXITSTATUS(st) != 23) return 102;\n"
                  "    return guest_add(100, 23) == 123 ? 0 : 103;\n"
                  "}\n"
                  "EXPORT int guest_exit45_direct(void) { exit(45); return 99; }\n"
                  "static int g_aft_prep = -1, g_aft_par = -1, g_aft_ch = -1;\n"
                  "static int g_aft2_prep = -1, g_aft2_par = -1, g_aft2_ch = -1;\n"
                  "static void mw(int *fd, char c) { if (*fd >= 0) { ssize_t r = write(*fd, &c, 1); (void)r; } }\n"
                  "static void prep_a(void) { mw(&g_aft_prep, 'A'); }\n"
                  "static void prep_b(void) { mw(&g_aft_prep, 'B'); }\n"
                  "static void par_a(void) { mw(&g_aft_par, 'A'); }\n"
                  "static void par_b(void) { mw(&g_aft_par, 'B'); }\n"
                  "static void ch_a(void) { mw(&g_aft_ch, 'A'); }\n"
                  "static void ch_b(void) { mw(&g_aft_ch, 'B'); }\n"
                  "static void prep2_a(void) { mw(&g_aft2_prep, 'A'); }\n"
                  "static void prep2_b(void) { mw(&g_aft2_prep, 'B'); }\n"
                  "static void par2_a(void) { mw(&g_aft2_par, 'A'); }\n"
                  "static void par2_b(void) { mw(&g_aft2_par, 'B'); }\n"
                  "static void ch2_a(void) { mw(&g_aft2_ch, 'A'); }\n"
                  "static void ch2_b(void) { mw(&g_aft2_ch, 'B'); }\n"
                  "static int run_atfork(int use_reg) {\n"
                  "    int prep[2], par[2], ch[2]; pid_t p; int st = 0;\n"
                  "    char bp[8], bpar[8], bch[8]; ssize_t n; int got = 0;\n"
                  "    if (pipe(prep) || pipe(par) || pipe(ch)) return 2;\n"
                  "    if (use_reg) {\n"
                  "        g_aft2_prep = prep[1]; g_aft2_par = par[1]; g_aft2_ch = ch[1];\n"
                  "        extern int __register_atfork(void(*)(void),void(*)(void),void(*)(void),void*);\n"
                  "        extern void *__dso_handle __attribute__((weak));\n"
                  "        void *dso = (&__dso_handle != 0) ? (void*)&__dso_handle : 0;\n"
                  "        __register_atfork(prep2_a, par2_a, ch2_a, dso);\n"
                  "        __register_atfork(prep2_b, par2_b, ch2_b, dso);\n"
                  "    } else {\n"
                  "        g_aft_prep = prep[1]; g_aft_par = par[1]; g_aft_ch = ch[1];\n"
                  "        pthread_atfork(prep_a, par_a, ch_a);\n"
                  "        pthread_atfork(prep_b, par_b, ch_b);\n"
                  "    }\n"
                  "    p = fork();\n"
                  "    if (p < 0) return 3;\n"
                  "    if (p == 0) { close(prep[0]); close(prep[1]); close(par[0]); close(par[1]); close(ch[0]); close(ch[1]); _exit(0); }\n"
                  "    close(prep[1]); close(par[1]); close(ch[1]);\n"
                  "    if (use_reg) { g_aft2_prep = g_aft2_par = g_aft2_ch = -1; }\n"
                  "    else { g_aft_prep = g_aft_par = g_aft_ch = -1; }\n"
                  "    if (wait_child(p, &st) != 0 || !WIFEXITED(st) || WEXITSTATUS(st) != 0) return 4;\n"
                  "    memset(bp,0,sizeof(bp)); memset(bpar,0,sizeof(bpar)); memset(bch,0,sizeof(bch));\n"
                  "    while ((n = read(prep[0], bp+got, sizeof(bp)-1-got)) > 0) got += (int)n;\n"
                  "    got = 0; while ((n = read(par[0], bpar+got, sizeof(bpar)-1-got)) > 0) got += (int)n;\n"
                  "    got = 0; while ((n = read(ch[0], bch+got, sizeof(bch)-1-got)) > 0) got += (int)n;\n"
                  "    if (strcmp(bp, \"BA\") || strcmp(bpar, \"AB\") || strcmp(bch, \"AB\")) return 5;\n"
                  "    return 0;\n"
                  "}\n"
                  "EXPORT int guest_atfork_pthread(void) { return run_atfork(0); }\n"
                  "EXPORT int guest_atfork_register(void) { return run_atfork(1); }\n"
                  "static __thread int g_tls = 0;\n"
                  "EXPORT int guest_fork_tls(void) {\n"
                  "    pid_t p; int st = 0;\n"
                  "    g_tls = 7;\n"
                  "    p = fork();\n"
                  "    if (p < 0) return 110;\n"
                  "    if (p == 0) { _exit(g_tls == 7 ? 33 : 99); }\n"
                  "    if (wait_child(p, &st) != 0) return 101;\n"
                  "    if (!WIFEXITED(st) || WEXITSTATUS(st) != 33) return 102;\n"
                  "    return g_tls == 7 ? 0 : 103;\n"
                  "}\n"
                  "static pthread_t g_waiters[8]; static int g_nwaiters = 0;\n"
                  "static void *waiter_fn(void *arg) {\n"
                  "    int fd = (int)(intptr_t)arg; char c;\n"
                  "    while (read(fd, &c, 1) < 0 && errno == EINTR) {}\n"
                  "    return (void *)(intptr_t)(guest_add(1, 2) == 3 ? 1 : 0);\n"
                  "}\n"
                  "EXPORT int guest_spawn_waiters(int n, int read_fd) {\n"
                  "    if (n < 1 || n > 8) return -1;\n"
                  "    for (int i = 0; i < n; i++)\n"
                  "        if (pthread_create(&g_waiters[i], 0, waiter_fn, (void*)(intptr_t)read_fd) != 0) return -2;\n"
                  "    g_nwaiters = n; return 0;\n"
                  "}\n"
                  "EXPORT int guest_join_waiters(void) {\n"
                  "    int ok = 0; int total = g_nwaiters;\n"
                  "    for (int i = 0; i < total; i++) {\n"
                  "        void *rv = 0;\n"
                  "        if (pthread_join(g_waiters[i], &rv) == 0 && (intptr_t)rv == 1) ok++;\n"
                  "    }\n"
                  "    g_nwaiters = 0; return ok == total ? 0 : -1;\n"
                  "}\n"
                  "EXPORT int guest_block_pipe(int notify_fd, int block_fd) {\n"
                  "    char c = 'R';\n"
                  "    if (write(notify_fd, &c, 1) != 1) return -1;\n"
                  "    if (read(block_fd, &c, 1) != 1) return -2;\n"
                  "    return guest_add(20, 22);\n"
                  "}\n"
                  "static void guest_cxa_cb(void *p) { (void)p; }\n"
                  "extern int __cxa_atexit(void (*)(void*), void*, void*);\n"
                  "extern void __cxa_finalize(void*);\n"
                  "EXPORT int guest_atexit_churn(int iters) {\n"
                  "    for (int i = 0; i < iters; i++) {\n"
                  "        __cxa_atexit(guest_cxa_cb, 0, 0);\n"
                  "        __cxa_finalize(0);\n"
                  "    }\n"
                  "    return 0;\n"
                  "}\n"
                  "EXPORT int guest_cxa_finalize_now(void) {\n"
                  "    __cxa_finalize(0);\n"
                  "    return 0;\n"
                  "}\n"
                  "static int g_fini_rfd = -1;\n"
                  "static int g_fini_wfd = -1;\n"
                  "static int g_fini_mode = 0;\n"
                  "EXPORT int guest_set_fini_fd(int rfd, int wfd) {\n"
                  "    g_fini_mode = 0;\n"
                  "    g_fini_rfd = rfd; g_fini_wfd = wfd;\n"
                  "    return (g_fini_rfd == rfd && g_fini_wfd == wfd) ? 42 : 1;\n"
                  "}\n"
                  "EXPORT int guest_set_fini_mode(int mode, int rfd, int wfd) {\n"
                  "    g_fini_mode = mode;\n"
                  "    g_fini_rfd = rfd; g_fini_wfd = wfd;\n"
                  "    return (g_fini_rfd == rfd && g_fini_wfd == wfd) ? 42 : 1;\n"
                  "}\n"
                  "__attribute__((destructor)) static void guest_fini_block(void) {\n"
                  "    if (g_fini_mode == 2) {\n"
                  "        pid_t p = fork();\n"
                  "        if (p > 0 && g_fini_wfd >= 0) {\n"
                  "            char buf[sizeof(pid_t)];\n"
                  "            memcpy(buf, &p, sizeof(p));\n"
                  "            (void)write(g_fini_wfd, buf, sizeof(p));\n"
                  "        }\n"
                  "        return;\n"
                  "    }\n"
                  "    if (g_fini_mode == 1) {\n"
                  "        if (g_fini_wfd >= 0) {\n"
                  "            char c = 'F';\n"
                  "            if (write(g_fini_wfd, &c, 1) == 1 && g_fini_rfd >= 0)\n"
                  "                (void)read(g_fini_rfd, &c, 1);\n"
                  "        }\n"
                  "        return;\n"
                  "    }\n"
                  "    if (g_fini_wfd >= 0) {\n"
                  "        char c = 'F';\n"
                  "        if (write(g_fini_wfd, &c, 1) == 1 && g_fini_rfd >= 0)\n"
                  "            (void)read(g_fini_rfd, &c, 1);\n"
                  "    }\n"
                  "}\n", f);
            fclose(f);
        }
        snprintf(cmd, sizeof(cmd),
                 "zig cc -target x86_64-linux-gnu -shared -fPIC -O2 -pthread -o '%s' '%s' 2>/dev/null",
                 guest_so, guest_src);
        if (system(cmd) != 0) {
            fprintf(stderr, "FAIL runtime.fork: zig cc failed for fork integration fixture\n");
            g_fail++;
            executable = 0;
        }
        }
        if (executable) {
            args.guest = guest_so;
            args.log_path = log_path;
            CHECK(run_child(child_guest_fork_semantics, &args) == 1);
            CHECK(run_child(child_host_fork_unload, &args) == 1);
            CHECK(run_child(child_host_fork_with_workers, &args) == 1);
            CHECK(run_child(child_guest_exit45, &args) == 1);
            {
                int rc29 = run_probe_with_timeout(
                    probe_f29_user_child_active_ctx, NULL, 2000);
                if (rc29 != 0) {
                    fprintf(stderr,
                            "runtime_fork 2.9 RED: user child callback ran "
                            "before context internal locks were reset "
                            "(rc=%d; active-ctx reentry hung/failed)\n",
                            rc29);
                }
                CHECK(rc29 == 0);
            }
            {
                int rc29 = run_probe_with_timeout(
                    probe_f29_nonquiet_active_fork, &args, 8000);
                if (rc29 != 0) {
                    fprintf(stderr,
                            "runtime_fork 2.9 RED: non-quiescent fork with "
                            "active guest call failed in child unload "
                            "(rc=%d; active count snapshot/permission)\n",
                            rc29);
                }
                CHECK(rc29 == 0);
            }
            {
                int rc29 = run_probe_with_timeout(
                    probe_f29_atexit_fork_stress, &args, 15000);
                if (rc29 != 0) {
                    fprintf(stderr,
                            "runtime_fork 2.9 RED: concurrent atexit "
                            "registration + fork child cleanup failed/hung "
                            "(rc=%d)\n",
                            rc29);
                }
                CHECK(rc29 == 0);
            }
            {
                int rc210 = run_probe_with_timeout(
                    probe_f210_load_fork_abba, &args, 4000);
                if (rc210 != 0) {
                    fprintf(stderr,
                            "runtime_fork 2.10 RED: concurrent new load + "
                            "fork deadlocked/failed (rc=%d; "
                            "g_fork_lock<->g_load_lock order)\n",
                            rc210);
                }
                CHECK(rc210 == 0);
            }
            {
                int rc210 = run_probe_with_timeout(
                    probe_f210_unload_cleanup_fork, &args, 6000);
                if (rc210 != 0) {
                    fprintf(stderr,
                            "runtime_fork 2.10 RED: fork during unload "
                            "cleanup failed/hung (rc=%d; torn context/engine "
                            "inherited)\n",
                            rc210);
                }
                CHECK(rc210 == 0);
            }
            {
                int rc210 = run_probe_with_timeout(
                    probe_f210_cleanup_reentry_load_fork, &args, 8000);
                if (rc210 != 0) {
                    fprintf(stderr,
                            "runtime_fork 2.10 RED: unload cleanup re-entry "
                            "weft_load + concurrent fork deadlocked/failed "
                            "(rc=%d; prepare held g_load_lock while waiting "
                            "for unload)\n",
                            rc210);
                }
                CHECK(rc210 == 0);
            }
            {
                int rc210 = run_probe_with_timeout(
                    probe_f210_first_load_fork, &args, 8000);
                if (rc210 != 0) {
                    fprintf(stderr,
                            "runtime_fork 2.10 RED: concurrent fork during "
                            "first-load initialization failed/hung (rc=%d; "
                            "child inherited g_load_lock without early reset "
                            "or touched half-initialized state)\n",
                            rc210);
                }
                CHECK(rc210 == 0);
            }
            {
                int rc210 = run_probe_with_timeout(
                    probe_f210_torn_self_fork, &args, 8000);
                if (rc210 != 0) {
                    fprintf(stderr,
                            "runtime_fork 2.10 RED: fork inside unload "
                            "cleanup (torn self-fork) failed/hung (rc=%d; "
                            "child reused torn context or cleaned partial "
                            "engine)\n",
                            rc210);
                }
                CHECK(rc210 == 0);
            }
        }
        {
            char rm_cmd[1024];
            snprintf(rm_cmd, sizeof(rm_cmd), "rm -rf '%s'", tmpdir);
            (void)system(rm_cmd);
        }
    }

    printf("runtime fork tests: %d passed, %d failed, %d skipped\n", g_pass,
           g_fail, g_skipped);
    if (g_fail != 0)
        return 1;
    return g_skipped > 0 ? WEFT_TEST_SKIP_RETURN_CODE : 0;
}
