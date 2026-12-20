/*
 * x86_64 guest fixture for the Weft fork/zygote test suite.
 *
 * The guest library exports small deterministic functions that exercise:
 *   - guest fork() followed by guest calls in both child and parent
 *   - guest pthread_atfork()/__register_atfork() ordering
 *   - guest exit(45) in a forked child
 *   - vfork()/clone() basic semantics (reported as unsupported via return 100
 *     when the underlying call fails, so the host runner can emit [SKIP])
 *
 * Forked children only perform simple guest calls plus async-signal-safe
 * operations (write/_exit) and never touch stdio.
 */
#define _GNU_SOURCE

#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

extern int __register_atfork(void (*)(void), void (*)(void),
                             void (*)(void), void *);

/* ------------------------------------------------------------------------- */
/* Basic guest functions used to prove guest code keeps working after fork.  */
/* ------------------------------------------------------------------------- */

int guest_add(int a, int b)
{
    return a + b;
}

int guest_mul(int a, int b)
{
    return a * b;
}

static int wait_child(pid_t pid, int *status_out)
{
    int status = 0;
    for (;;) {
        pid_t r = waitpid(pid, &status, 0);
        if (r == pid) {
            if (status_out != NULL)
                *status_out = status;
            return 0;
        }
        if (r < 0 && errno == EINTR)
            continue;
        return -1;
    }
}

/* ------------------------------------------------------------------------- */
/* Guest fork: child calls guest and exits with its result; parent waits,    */
/* then continues calling guest.                                             */
/* ------------------------------------------------------------------------- */

int guest_fork_child_call(void)
{
    pid_t pid = fork();
    int status = 0;

    if (pid < 0)
        return 110;
    if (pid == 0) {
        int v = guest_add(20, 3);
        _exit(v == 23 ? 23 : 99);
    }
    if (wait_child(pid, &status) != 0)
        return 101;
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 23)
        return 102;
    if (guest_add(100, 23) != 123)
        return 103;
    if (guest_mul(6, 7) != 42)
        return 104;
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Guest fork: child calls guest exit(45); parent stays alive and calls      */
/* guest afterwards.                                                         */
/* ------------------------------------------------------------------------- */

int guest_fork_exit45(void)
{
    pid_t pid = fork();
    int status = 0;

    if (pid < 0)
        return 110;
    if (pid == 0) {
        int v = guest_add(1, 2);
        (void)v;
        exit(45);
    }
    if (wait_child(pid, &status) != 0)
        return 101;
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 45)
        return 102;
    if (guest_add(10, 5) != 15)
        return 103;
    return 0;
}

/* Direct guest exit(45); used by the host runner in an isolated grandchild. */
int guest_exit45_direct(void)
{
    int v = guest_add(3, 4);
    (void)v;
    exit(45);
    return 99;
}

/* ------------------------------------------------------------------------- */
/* atfork ordering: prepare runs in reverse registration order, parent and   */
/* child handlers run in registration order.  Markers are written to         */
/* dedicated pipes with write() (async-signal-safe).                         */
/* ------------------------------------------------------------------------- */

static int write_marker(int *fd, char c)
{
    int f = *fd;
    if (f >= 0) {
        ssize_t r = write(f, &c, 1);
        (void)r;
    }
    return 0;
}

static int read_all(int fd, char *buf, int cap)
{
    int n = 0;
    for (;;) {
        ssize_t r = read(fd, buf + n, (size_t)(cap - 1 - n));
        if (r > 0) {
            n += (int)r;
            if (n >= cap - 1)
                break;
            continue;
        }
        if (r < 0 && errno == EINTR)
            continue;
        break;
    }
    buf[n] = '\0';
    return n;
}

#define DEFINE_ATFORK_TEST(prefix)                                            \
    static int prefix##_prep_fd = -1;                                         \
    static int prefix##_parent_fd = -1;                                       \
    static int prefix##_child_fd = -1;                                        \
                                                                              \
    static void prefix##_prep_a(void) { write_marker(&prefix##_prep_fd, 'A'); } \
    static void prefix##_prep_b(void) { write_marker(&prefix##_prep_fd, 'B'); } \
    static void prefix##_parent_a(void) { write_marker(&prefix##_parent_fd, 'A'); } \
    static void prefix##_parent_b(void) { write_marker(&prefix##_parent_fd, 'B'); } \
    static void prefix##_child_a(void) { write_marker(&prefix##_child_fd, 'A'); } \
    static void prefix##_child_b(void) { write_marker(&prefix##_child_fd, 'B'); } \
                                                                              \
    static int prefix##_atfork_order(int use_register_atfork)                 \
    {                                                                         \
        int prep[2], par[2], ch[2];                                           \
        pid_t pid;                                                            \
        int status = 0;                                                       \
        char b_prep[8], b_par[8], b_ch[8];                                    \
        int n_prep, n_par, n_ch;                                              \
        int rc = 0;                                                           \
                                                                              \
        prep[0] = prep[1] = par[0] = par[1] = ch[0] = ch[1] = -1;            \
        if (pipe(prep) != 0 || pipe(par) != 0 || pipe(ch) != 0) {             \
            if (prep[0] >= 0) { close(prep[0]); close(prep[1]); }             \
            if (par[0] >= 0) { close(par[0]); close(par[1]); }                \
            if (ch[0] >= 0) { close(ch[0]); close(ch[1]); }                   \
            return 2;                                                         \
        }                                                                     \
        prefix##_prep_fd = prep[1];                                           \
        prefix##_parent_fd = par[1];                                          \
        prefix##_child_fd = ch[1];                                            \
                                                                              \
        if (use_register_atfork) {                                            \
            extern int __register_atfork(void (*)(void), void (*)(void),      \
                                         void (*)(void), void *);             \
            extern void *__dso_handle __attribute__((weak));                  \
            void *dso = (&__dso_handle != NULL) ? (void *)&__dso_handle : NULL; \
            __register_atfork(prefix##_prep_a, prefix##_parent_a,             \
                              prefix##_child_a, dso);                         \
            __register_atfork(prefix##_prep_b, prefix##_parent_b,             \
                              prefix##_child_b, dso);                         \
        } else {                                                              \
            pthread_atfork(prefix##_prep_a, prefix##_parent_a,                \
                           prefix##_child_a);                                 \
            pthread_atfork(prefix##_prep_b, prefix##_parent_b,                \
                           prefix##_child_b);                                 \
        }                                                                     \
                                                                              \
        pid = fork();                                                         \
        if (pid < 0) {                                                        \
            close(prep[0]); close(prep[1]); close(par[0]); close(par[1]);     \
            close(ch[0]); close(ch[1]);                                       \
            prefix##_prep_fd = -1;                                            \
            prefix##_parent_fd = -1;                                          \
            prefix##_child_fd = -1;                                           \
            return 3;                                                         \
        }                                                                     \
        if (pid == 0) {                                                       \
            /* Child atfork handlers already wrote their markers. */          \
            close(prep[0]); close(prep[1]);                                   \
            close(par[0]); close(par[1]);                                     \
            close(ch[0]); close(ch[1]);                                       \
            _exit(0);                                                         \
        }                                                                     \
                                                                              \
        close(prep[1]); close(par[1]); close(ch[1]);                          \
        prefix##_prep_fd = -1;                                                \
        prefix##_parent_fd = -1;                                              \
        prefix##_child_fd = -1;                                               \
                                                                              \
        if (wait_child(pid, &status) != 0 || !WIFEXITED(status) ||            \
            WEXITSTATUS(status) != 0) {                                       \
            rc = 4;                                                           \
        }                                                                     \
        n_prep = read_all(prep[0], b_prep, sizeof(b_prep));                   \
        n_par = read_all(par[0], b_par, sizeof(b_par));                       \
        n_ch = read_all(ch[0], b_ch, sizeof(b_ch));                           \
        close(prep[0]); close(par[0]); close(ch[0]);                          \
                                                                              \
        if (rc != 0)                                                          \
            return rc;                                                        \
        if (n_prep != 2 || memcmp(b_prep, "BA", 2) != 0)                      \
            return 5;                                                         \
        if (n_par != 2 || memcmp(b_par, "AB", 2) != 0)                        \
            return 6;                                                         \
        if (n_ch != 2 || memcmp(b_ch, "AB", 2) != 0)                          \
            return 7;                                                         \
        return 0;                                                             \
    }

DEFINE_ATFORK_TEST(pth)
DEFINE_ATFORK_TEST(reg)

int guest_atfork_pthread(void)
{
    return pth_atfork_order(0);
}

int guest_atfork_register(void)
{
    return reg_atfork_order(1);
}

/* ------------------------------------------------------------------------- */
/* Concurrent atfork registration/fork stress and lib-unload removal.        */
/* ------------------------------------------------------------------------- */

static void stress_noop(void) {}
static volatile int stress_stop;
static volatile int stress_fork_ready;
static int stress_callbacks_registered;

static void stress_prepare_reregister(void)
{
    __register_atfork(NULL, NULL, stress_noop, NULL);
}
static void stress_parent_reregister(void)
{
    __register_atfork(NULL, NULL, stress_noop, NULL);
}
/* Runs in the forked child. Re-registering exercises the atfork table lock
 * after fork; a stale inherited lock would deadlock this child. */
static void stress_child_reregister(void)
{
    __register_atfork(NULL, NULL, stress_noop, NULL);
}

static int write_sync_byte(int fd, char c)
{
    ssize_t r;
    do {
        r = write(fd, &c, 1);
    } while (r < 0 && errno == EINTR);
    return r == 1 ? 0 : -1;
}

static void wait_sync_byte(int fd)
{
    char c;
    ssize_t r;
    do {
        r = read(fd, &c, 1);
    } while (r < 0 && errno == EINTR);
}

/* Register a large batch of callbacks owned by an external library handle
 * (raw guest address supplied by the host). All callbacks are NULL so fork
 * traversal/removal stress does not require executing foreign library code. */
int guest_atfork_register_burst(uint64_t handle, int count)
{
    int i;
    for (i = 0; i < count; i++) {
        int rc = __register_atfork(NULL, NULL, NULL, (void *)(uintptr_t)handle);
        if (rc != 0)
            return rc;
    }
    return 0;
}

/* Observable callbacks owned by an external dummy library handle. */
static int owner_pipe[2] = { -1, -1 };
static volatile int owner_prep_seen;
static volatile int owner_parent_seen;

static void owner_prep_cb(void)
{
    owner_prep_seen = 1;
    if (owner_pipe[1] >= 0)
        (void)write_sync_byte(owner_pipe[1], 'p');
}
static void owner_parent_cb(void)
{
    owner_parent_seen = 1;
    if (owner_pipe[1] >= 0)
        (void)write_sync_byte(owner_pipe[1], 'P');
}
static void owner_child_cb(void)
{
    if (owner_pipe[1] >= 0)
        (void)write_sync_byte(owner_pipe[1], 'c');
}

int guest_atfork_owner_marker_register(uint64_t handle)
{
    int rc;
    if (owner_pipe[0] >= 0) {
        close(owner_pipe[0]);
        close(owner_pipe[1]);
    }
    owner_pipe[0] = owner_pipe[1] = -1;
    owner_prep_seen = 0;
    owner_parent_seen = 0;
    if (pipe(owner_pipe) != 0)
        return -1;
    rc = __register_atfork(owner_prep_cb, owner_parent_cb, owner_child_cb,
                           (void *)(uintptr_t)handle);
    if (rc != 0) {
        close(owner_pipe[0]);
        close(owner_pipe[1]);
        owner_pipe[0] = owner_pipe[1] = -1;
        return rc;
    }
    return 0;
}

int guest_atfork_owner_marker_reset(void)
{
    if (owner_pipe[0] >= 0) {
        close(owner_pipe[0]);
        close(owner_pipe[1]);
    }
    owner_pipe[0] = owner_pipe[1] = -1;
    owner_prep_seen = 0;
    owner_parent_seen = 0;
    if (pipe(owner_pipe) != 0)
        return -1;
    return 0;
}

int guest_atfork_owner_marker_verify_removed(void)
{
    int rd, wr;
    pid_t pid;
    int status = 0;
    char buf[16];
    ssize_t n;

    if (owner_pipe[0] < 0 || owner_pipe[1] < 0)
        return -1;
    rd = owner_pipe[0];
    wr = owner_pipe[1];
    pid = fork();
    if (pid < 0) {
        close(rd);
        close(wr);
        owner_pipe[0] = owner_pipe[1] = -1;
        return -2;
    }
    if (pid == 0)
        _exit(0);
    close(wr);
    owner_pipe[0] = owner_pipe[1] = -1;
    if (wait_child(pid, &status) != 0 ||
        !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        close(rd);
        return -3;
    }
    n = read(rd, buf, sizeof(buf));
    close(rd);
    if (owner_prep_seen || owner_parent_seen || n > 0)
        return 1;
    return 0;
}

typedef struct {
    int iterations;
    int use_register;
    int failed;
} reg_worker_arg;

static void *reg_worker(void *p)
{
    reg_worker_arg *a = (reg_worker_arg *)p;
    int i;

    for (i = 0; i < a->iterations; i++) {
        int rc;
        if (__atomic_load_n(&stress_stop, __ATOMIC_ACQUIRE))
            break;
        if (a->use_register)
            rc = __register_atfork(NULL, NULL, NULL, NULL);
        else
            rc = pthread_atfork(NULL, NULL, NULL);
        if (rc != 0) {
            __atomic_store_n(&a->failed, 1, __ATOMIC_RELEASE);
            break;
        }
    }
    return NULL;
}

typedef struct {
    int iterations;
    int failed;
} fork_worker_arg;

static void *fork_worker(void *p)
{
    fork_worker_arg *a = (fork_worker_arg *)p;
    int i;
    int ready_sent = 0;

    for (i = 0; i < a->iterations; i++) {
        pid_t pid;
        int status = 0;
        int wait_failed;
        if (__atomic_load_n(&stress_stop, __ATOMIC_ACQUIRE))
            break;
        pid = fork();
        if (pid < 0) {
            __atomic_store_n(&a->failed, 1, __ATOMIC_RELEASE);
            break;
        }
        if (pid == 0)
            _exit(0);
        wait_failed = wait_child(pid, &status) != 0 ||
                      !WIFEXITED(status) || WEXITSTATUS(status) != 0;
        if (!ready_sent) {
            ready_sent = 1;
            __atomic_add_fetch(&stress_fork_ready, 1, __ATOMIC_RELEASE);
        }
        if (wait_failed) {
            __atomic_store_n(&a->failed, 1, __ATOMIC_RELEASE);
            break;
        }
    }
    if (!ready_sent)
        __atomic_add_fetch(&stress_fork_ready, 1, __ATOMIC_RELEASE);
    return NULL;
}

int guest_atfork_concurrent(int reg_threads, int reg_iters,
                            int fork_threads, int fork_iters,
                            int ready_fd, int release_fd)
{
    pthread_t reg_th[8];
    pthread_t fork_th[4];
    reg_worker_arg reg_args[8];
    fork_worker_arg fork_args[4];
    int reg_created = 0;
    int fork_created = 0;
    int i;
    int failed = 0;
    int create_err = 0;

    if (reg_threads < 0 || reg_threads > 8 ||
        fork_threads < 0 || fork_threads > 4)
        return -1;
    if (!stress_callbacks_registered) {
        stress_callbacks_registered = 1;
        __register_atfork(stress_prepare_reregister,
                          stress_parent_reregister,
                          stress_child_reregister, NULL);
    }
    __atomic_store_n(&stress_stop, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&stress_fork_ready, 0, __ATOMIC_RELEASE);
    for (i = 0; i < reg_threads; i++) {
        reg_args[i].iterations = reg_iters;
        reg_args[i].use_register = i & 1;
        reg_args[i].failed = 0;
        if (pthread_create(&reg_th[i], NULL, reg_worker, &reg_args[i]) != 0) {
            create_err = -2;
            break;
        }
        reg_created++;
    }
    if (!create_err) {
        for (i = 0; i < fork_threads; i++) {
            fork_args[i].iterations = fork_iters;
            fork_args[i].failed = 0;
            if (pthread_create(&fork_th[i], NULL, fork_worker,
                               &fork_args[i]) != 0) {
                create_err = -3;
                break;
            }
            fork_created++;
        }
    }
    if (create_err) {
        __atomic_store_n(&stress_stop, 1, __ATOMIC_RELEASE);
        for (i = 0; i < reg_created; i++)
            pthread_join(reg_th[i], NULL);
        for (i = 0; i < fork_created; i++)
            pthread_join(fork_th[i], NULL);
        (void)write_sync_byte(ready_fd, 'E');
        return create_err;
    }
    /* Wait until every fork worker completed its first fork and entered the
     * loop before telling the host it may perform concurrent weft_dlclose. */
    while (__atomic_load_n(&stress_fork_ready, __ATOMIC_ACQUIRE) <
           fork_created)
        sched_yield();
    if (write_sync_byte(ready_fd, 'R') != 0) {
        __atomic_store_n(&stress_stop, 1, __ATOMIC_RELEASE);
        for (i = 0; i < reg_created; i++)
            pthread_join(reg_th[i], NULL);
        for (i = 0; i < fork_created; i++)
            pthread_join(fork_th[i], NULL);
        return -5;
    }
    wait_sync_byte(release_fd);
    __atomic_store_n(&stress_stop, 1, __ATOMIC_RELEASE);
    for (i = 0; i < reg_created; i++) {
        pthread_join(reg_th[i], NULL);
        if (__atomic_load_n(&reg_args[i].failed, __ATOMIC_ACQUIRE))
            failed = 1;
    }
    for (i = 0; i < fork_created; i++) {
        pthread_join(fork_th[i], NULL);
        if (__atomic_load_n(&fork_args[i].failed, __ATOMIC_ACQUIRE))
            failed = 1;
    }
    if (failed)
        return -4;
    return 0;
}

/* ------------------------------------------------------------------------- */
/* vfork/clone basic semantics.  Return 100 when the primitive fails so the  */
/* host runner can record [SKIP] rather than a false failure.                */
/* ------------------------------------------------------------------------- */

int guest_vfork_child_call(void)
{
    pid_t pid = vfork();
    int status = 0;

    if (pid < 0)
        return 100;
    if (pid == 0) {
        int v = guest_add(20, 3);
        _exit(v == 23 ? 23 : 99);
    }
    if (wait_child(pid, &status) != 0)
        return 101;
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 23)
        return 102;
    if (guest_add(40, 2) != 42)
        return 103;
    return 0;
}

int guest_clone_child_call(void)
{
    long pid = syscall(SYS_clone, (unsigned long)SIGCHLD, 0UL, 0UL, 0UL, 0UL);
    int status = 0;

    if (pid < 0)
        return 100;
    if (pid == 0) {
        int v = guest_add(20, 3);
        _exit(v == 23 ? 23 : 99);
    }
    if (wait_child((pid_t)pid, &status) != 0)
        return 101;
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 23)
        return 102;
    if (guest_add(40, 2) != 42)
        return 103;
    return 0;
}
