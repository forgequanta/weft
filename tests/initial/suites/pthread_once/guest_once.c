#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <setjmp.h>
#include <stdatomic.h>
#include <time.h>
#include <unistd.h>

static pthread_once_t g_slow_once = PTHREAD_ONCE_INIT;
static atomic_int g_slow_calls;
static atomic_int g_slow_done;

static void slow_cb(void)
{
    atomic_fetch_add(&g_slow_calls, 1);
    struct timespec ts = {0, 80 * 1000 * 1000};
    nanosleep(&ts, NULL);
    atomic_store(&g_slow_done, 1);
}

int once_slow(void)
{
    pthread_once(&g_slow_once, slow_cb);
    return atomic_load(&g_slow_calls) * 10 + atomic_load(&g_slow_done);
}

static atomic_int g_state_calls;
static void state_cb(void) { atomic_fetch_add(&g_state_calls, 1); }
int once_state_value(void)
{
    pthread_once_t ctl = PTHREAD_ONCE_INIT;
    pthread_once(&ctl, state_cb);
    return *(int *)&ctl;
}

static pthread_once_t g_outer_once = PTHREAD_ONCE_INIT;
static pthread_once_t g_inner_once = PTHREAD_ONCE_INIT;
static atomic_int g_outer_calls;
static atomic_int g_inner_calls;
static void inner_cb(void) { atomic_fetch_add(&g_inner_calls, 1); }
static void outer_cb(void)
{
    atomic_fetch_add(&g_outer_calls, 1);
    pthread_once(&g_inner_once, inner_cb);
}
int once_nested(void)
{
    pthread_once(&g_outer_once, outer_cb);
    return atomic_load(&g_outer_calls) * 10 + atomic_load(&g_inner_calls);
}

static pthread_once_t g_exit_once = PTHREAD_ONCE_INIT;
static atomic_int g_exit_calls;
static void exit_cb(void)
{
    int n = atomic_fetch_add(&g_exit_calls, 1);
    if (n == 0)
        pthread_exit(NULL);
}
int once_exit_caller(void)
{
    pthread_once(&g_exit_once, exit_cb);
    return atomic_load(&g_exit_calls);
}
int once_exit_total(void) { return atomic_load(&g_exit_calls); }

static pthread_once_t g_cancel_once = PTHREAD_ONCE_INIT;
static atomic_int g_cancel_calls;
static void cancel_cb(void)
{
    int n = atomic_fetch_add(&g_cancel_calls, 1);
    if (n == 0) {
        pthread_cancel(pthread_self());
        pthread_testcancel();
    }
}
int once_cancel_caller(void)
{
    pthread_once(&g_cancel_once, cancel_cb);
    return atomic_load(&g_cancel_calls);
}
int once_cancel_total(void) { return atomic_load(&g_cancel_calls); }

static jmp_buf g_lj;
static pthread_once_t g_lj_once = PTHREAD_ONCE_INIT;
static atomic_int g_lj_calls;
static atomic_int g_lj_returns;
static void lj_throw(void) { longjmp(g_lj, 1); }
static void lj_cb(void)
{
    int n = atomic_fetch_add(&g_lj_calls, 1);
    if (n == 0 && setjmp(g_lj) == 0)
        lj_throw();
    atomic_fetch_add(&g_lj_returns, 1);
}
int once_longjmp_test(void)
{
    pthread_once(&g_lj_once, lj_cb);
    int r = pthread_once(&g_lj_once, lj_cb);
    return (r == 0 && atomic_load(&g_lj_calls) == 2 &&
            *(int *)&g_lj_once == 2 &&
            atomic_load(&g_lj_returns) == 2) ? 1 : 0;
}

static pthread_once_t g_fork_once = PTHREAD_ONCE_INIT;
static atomic_int g_fork_calls;
static atomic_int g_fork_entered;
static atomic_int g_fork_release;
static void fork_cb(void)
{
    int n = atomic_fetch_add(&g_fork_calls, 1);
    if (n == 0) {
        atomic_store(&g_fork_entered, 1);
        while (!atomic_load(&g_fork_release))
            usleep(1000);
    }
}
int once_fork_start(void)
{
    pthread_once(&g_fork_once, fork_cb);
    return 0;
}
int once_fork_entered(void) { return atomic_load(&g_fork_entered); }
int once_fork_release(void) { atomic_store(&g_fork_release, 1); return 0; }
int once_fork_child(void)
{
    int r = pthread_once(&g_fork_once, fork_cb);
    return (r == 0 && atomic_load(&g_fork_calls) >= 2) ? 1 : 0;
}

int once_errno_test(int sentinel)
{
    pthread_once_t ctl = PTHREAD_ONCE_INIT;
    errno = sentinel;
    pthread_once(&ctl, state_cb);
    return (errno == sentinel && *(int *)&ctl == 2) ? 1 : 0;
}

static pthread_once_t g_cont_once = PTHREAD_ONCE_INIT;
static atomic_int g_cont_calls;
static void cont_cb(void)
{
    atomic_fetch_add(&g_cont_calls, 1);
    struct timespec ts = {0, 30 * 1000 * 1000};
    nanosleep(&ts, NULL);
}
int once_contention_errno(int sentinel)
{
    errno = sentinel;
    pthread_once(&g_cont_once, cont_cb);
    return (errno == sentinel && *(int *)&g_cont_once == 2) ? 1 : 0;
}
int once_contention_total(void) { return atomic_load(&g_cont_calls); }

static pthread_once_t g_done_fork_once = PTHREAD_ONCE_INIT;
static atomic_int g_done_fork_calls;
static void done_fork_cb(void) { atomic_fetch_add(&g_done_fork_calls, 1); }
int once_done_fork_prepare(void)
{
    pthread_once(&g_done_fork_once, done_fork_cb);
    return atomic_load(&g_done_fork_calls);
}
int once_done_fork_child(void)
{
    pthread_once(&g_done_fork_once, done_fork_cb);
    return atomic_load(&g_done_fork_calls);
}
