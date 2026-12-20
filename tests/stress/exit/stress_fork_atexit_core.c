/*
 * Task 7.2 stress fixture: pure-Weft fork/atfork/atexit lifecycle.
 *
 * Links the sanitized Weft core + strong mock signal engine so fork/atfork
 * state resets, concurrent worker-count queries, and child atexit teardown
 * (weft_unload in an atexit callback) can run under ASan+UBSan and TSan
 * without the unsanitized box64 engine. Real guest exit/atexit coverage
 * remains in tests/stress/exit/stress_cleanup.c (ASan+UBSan/plain).
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "weft.h"
#include "runtime/fork.h"
#include "../signal/signal_mock_engine.h"

static atomic_int g_prepare_calls;
static atomic_int g_parent_calls;
static atomic_int g_child_calls;
static atomic_int g_worker_errors;
static atomic_int g_worker_stop;

static weft_fork_state *g_fork_state;
static weft_ctx *g_parent_ctx;
static weft_ctx *g_child_ctx;
static uint64_t g_child_expected_gen;
static int g_child_pipe_fd = -1;

struct child_report {
    int is_child;
    int child_calls;
    int worker_count;
    int gen_ok;
    int unload_rc;
};

static void cb_prepare(void *user)
{
    (void)user;
    atomic_fetch_add_explicit(&g_prepare_calls, 1, memory_order_relaxed);
}

static void cb_parent(void *user)
{
    (void)user;
    atomic_fetch_add_explicit(&g_parent_calls, 1, memory_order_relaxed);
}

static void cb_child(void *user)
{
    (void)user;
    atomic_fetch_add_explicit(&g_child_calls, 1, memory_order_relaxed);
}

static void *fork_worker(void *opaque)
{
    weft_fork_state *st = (weft_fork_state *)opaque;
    while (!atomic_load_explicit(&g_worker_stop, memory_order_acquire)) {
        if (weft_fork_state_note_worker_enter(st) != WEFT_OK)
            atomic_fetch_add_explicit(&g_worker_errors, 1,
                                      memory_order_relaxed);
        sched_yield();
        if (weft_fork_state_note_worker_leave(st) != WEFT_OK)
            atomic_fetch_add_explicit(&g_worker_errors, 1,
                                      memory_order_relaxed);
        sched_yield();
    }
    return NULL;
}

static void child_atexit_handler(void)
{
    struct child_report rep;
    unsigned int workers = 999;

    memset(&rep, 0, sizeof(rep));
    rep.is_child = weft_fork_state_is_child(g_fork_state);
    rep.child_calls = atomic_load_explicit(&g_child_calls,
                                           memory_order_relaxed);
    (void)weft_fork_state_get_worker_count(g_fork_state, &workers);
    rep.worker_count = (int)workers;
    rep.gen_ok = weft_fork_state_generation(g_fork_state) ==
                 g_child_expected_gen + 1;
    rep.unload_rc = weft_unload(g_child_ctx);
    if (g_child_pipe_fd >= 0) {
        ssize_t off = 0;
        while (off < (ssize_t)sizeof(rep)) {
            ssize_t n = write(g_child_pipe_fd,
                              (const char *)&rep + off,
                              sizeof(rep) - (size_t)off);
            if (n <= 0)
                break;
            off += n;
        }
        close(g_child_pipe_fd);
        g_child_pipe_fd = -1;
    }
}

static int wait_child_status(pid_t pid, int timeout_ms)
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
        if ((now.tv_sec - start.tv_sec) * 1000L +
                (now.tv_nsec - start.tv_nsec) / 1000000L >= timeout_ms) {
            kill(-pid, SIGKILL);
            kill(pid, SIGKILL);
            while (waitpid(pid, &status, 0) < 0)
                ;
            return -2;
        }
        {
            struct timespec ts = {0, 2 * 1000 * 1000};
            nanosleep(&ts, NULL);
        }
    }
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
    return 10;
}

int main(void)
{
    weft_fork_state st;
    pthread_t threads[2];
    long rounds = stress_rounds();
    long completed = 0;
    uint64_t atfork_id = 0;

    alarm(60);
    memset(&st, 0, sizeof(st));
    if (weft_fork_state_init(&st) != WEFT_OK) {
        fprintf(stderr, "[FAIL] stress.exit.fork_atexit: state init\n");
        return 1;
    }
    g_fork_state = &st;
    if (weft_fork_atfork_register(&st, cb_prepare, cb_parent, cb_child, &st,
                                  &atfork_id) != WEFT_OK) {
        fprintf(stderr, "[FAIL] stress.exit.fork_atexit: atfork register\n");
        return 1;
    }
    g_parent_ctx = weft_load(NULL);
    if (g_parent_ctx == NULL) {
        fprintf(stderr, "[FAIL] stress.exit.fork_atexit: weft_load: %s\n",
                weft_dlerror(NULL) ? weft_dlerror(NULL) : "(null)");
        return 1;
    }
    atomic_store(&g_worker_stop, 0);
    atomic_store(&g_worker_errors, 0);
    for (int i = 0; i < 2; i++) {
        if (pthread_create(&threads[i], NULL, fork_worker, &st) != 0) {
            fprintf(stderr, "[FAIL] stress.exit.fork_atexit: pthread_create\n");
            return 1;
        }
    }
    /* Phase 1: concurrent worker-count/state queries while the pool updates
     * the fork state many times (TSan/ASan race coverage). Join before
     * forking so the child is single-threaded and sanitizer leak checks in
     * child atexit remain deterministic. */
    for (long spin = 0; spin < rounds * 2000; spin++) {
        unsigned int wc = 0;
        (void)weft_fork_state_get_worker_count(&st, &wc);
        (void)weft_fork_state_generation(&st);
        sched_yield();
    }
    atomic_store_explicit(&g_worker_stop, 1, memory_order_release);
    for (int i = 0; i < 2; i++)
        pthread_join(threads[i], NULL);
    if (atomic_load(&g_worker_errors) != 0) {
        fprintf(stderr, "[FAIL] stress.exit.fork_atexit: worker errors=%d\n",
                atomic_load(&g_worker_errors));
        return 1;
    }

    for (long r = 0; r < rounds; r++) {
        int pipefd[2];
        struct child_report rep;
        ssize_t got = 0;
        int status;
        pid_t pid;

        if (pipe(pipefd) != 0) {
            fprintf(stderr, "[FAIL] stress.exit.fork_atexit: pipe\n");
            break;
        }
        g_child_expected_gen = weft_fork_state_generation(&st);
        g_child_pipe_fd = pipefd[1];
        fflush(NULL);
        pid = fork();
        if (pid < 0) {
            fprintf(stderr, "[FAIL] stress.exit.fork_atexit: fork\n");
            close(pipefd[0]);
            close(pipefd[1]);
            break;
        }
        if (pid == 0) {
            (void)setpgid(0, 0);
            close(pipefd[0]);
            g_child_ctx = g_parent_ctx;
            if (atexit(child_atexit_handler) != 0)
                _exit(20);
            exit(0);
        }
        (void)setpgid(pid, pid);
        close(pipefd[1]);
        status = wait_child_status(pid, 10000);
        while ((got < (ssize_t)sizeof(rep))) {
            ssize_t n = read(pipefd[0], (char *)&rep + got,
                             sizeof(rep) - (size_t)got);
            if (n <= 0)
                break;
            got += n;
        }
        close(pipefd[0]);
        if (status == -2) {
            fprintf(stderr,
                    "[FAIL] stress.exit.fork_atexit: round %ld child timeout\n",
                    r);
            break;
        }
        if (status < 0 || !WIFEXITED(status) || WEXITSTATUS(status) != 0 ||
            got != (ssize_t)sizeof(rep) || !rep.is_child ||
            rep.child_calls != 1 || rep.worker_count != 0 || !rep.gen_ok ||
            rep.unload_rc != WEFT_OK) {
            fprintf(stderr,
                    "[FAIL] stress.exit.fork_atexit: round %ld status=0x%x "
                    "got=%zd is_child=%d child_calls=%d workers=%d gen_ok=%d "
                    "unload=%d\n",
                    r, status, got, rep.is_child, rep.child_calls,
                    rep.worker_count, rep.gen_ok, rep.unload_rc);
            break;
        }
        completed++;
    }

    if (weft_fork_atfork_unregister(&st, atfork_id) != WEFT_OK) {
        fprintf(stderr, "[FAIL] stress.exit.fork_atexit: atfork unregister\n");
        completed = -1;
    }
    if (weft_unload(g_parent_ctx) != WEFT_OK) {
        fprintf(stderr, "[FAIL] stress.exit.fork_atexit: parent unload\n");
        completed = -1;
    }
    weft_fork_state_destroy(&st);
    if (completed != rounds ||
        atomic_load(&g_prepare_calls) != rounds ||
        atomic_load(&g_parent_calls) != rounds) {
        fprintf(stderr,
                "[FAIL] stress.exit.fork_atexit: completed=%ld/%ld "
                "prepare=%d parent=%d\n",
                completed, rounds, atomic_load(&g_prepare_calls),
                atomic_load(&g_parent_calls));
        return 1;
    }
    printf("[PASS] stress.exit.fork_atexit_core: rounds=%ld atfork callbacks "
           "and child atexit unload verified\n",
           completed);
    fflush(stdout);
    return 0;
}
