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
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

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
