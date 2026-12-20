/*
 * Host runner for the Weft exit semantics suite (task 2.6).
 *
 * Every case executes in a forked child with an independent weft_load() /
 * weft_dlopen() lifecycle and a parent-side timeout, so process-terminating
 * guest exit()/_exit()/_Exit() cannot take down the runner.
 *
 * Linked against libweft.so + libweft-engine.so in $WEFT_BUILD_DIR.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "weft.h"

static int g_failures = 0;
static const char *g_guest_so = NULL;
static const char *g_case_dir = NULL;

#define CASE_PASS(name)                                                       \
    do {                                                                      \
        printf("[PASS] %s\n", (name));                                        \
        fflush(stdout);                                                       \
    } while (0)

#define CASE_FAIL(name, ...)                                                  \
    do {                                                                      \
        printf("[FAIL] %s: ", (name));                                        \
        printf(__VA_ARGS__);                                                  \
        printf("\n");                                                         \
        fflush(stdout);                                                       \
        g_failures++;                                                         \
    } while (0)

struct case_ctx {
    const char *name;
    const char *marker;       /* output marker/armed file path */
    const char *log_path;     /* captured stdout/stderr file path */
    const char *aux_log_path; /* engine log path (for return_error) */
};

static int load_guest(const weft_config *cfg, weft_ctx **out_w, void **out_h)
{
    *out_w = NULL;
    *out_h = NULL;
    weft_ctx *w = weft_load(cfg);
    if (!w) {
        fprintf(stderr, "weft_load failed\n");
        return -1;
    }
    void *h = weft_dlopen(w, g_guest_so, RTLD_NOW);
    if (!h) {
        fprintf(stderr, "weft_dlopen failed: %s\n",
                weft_dlerror(w) ? weft_dlerror(w) : "(null)");
        weft_unload(w);
        return -1;
    }
    *out_w = w;
    *out_h = h;
    return 0;
}

static void *resolve_stub(weft_ctx *w, void *h, const char *name,
                          const char *sig)
{
    void *p = weft_dlsym_with_signature(w, h, name, sig);
    if (!p) {
        fprintf(stderr, "resolve %s (%s) failed: %s\n", name, sig,
                weft_dlerror(w) ? weft_dlerror(w) : "(null)");
    }
    return p;
}

static int write_file(const char *path, const char *data)
{
    if (!path)
        return -1;
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0)
        return -1;
    ssize_t n = write(fd, data, strlen(data));
    close(fd);
    return n == (ssize_t)strlen(data) ? 0 : -1;
}

static int read_file(const char *path, char *buf, size_t cap)
{
    if (!path || cap == 0)
        return -1;
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return -1;
    ssize_t n = read(fd, buf, cap - 1);
    close(fd);
    if (n < 0)
        return -1;
    buf[n] = '\0';
    return (int)n;
}

static int file_exists_nonempty(const char *path)
{
    struct stat st;
    return path && stat(path, &st) == 0 && st.st_size > 0;
}

/* ---- child-side case implementations ---- */

struct spin_arg {
    int (*spin)(int);
    pthread_barrier_t *barrier;
    int iterations;
};

static void *spin_worker(void *p)
{
    struct spin_arg *a = (struct spin_arg *)p;
    pthread_barrier_wait(a->barrier);
    for (;;) {
        (void)a->spin(a->iterations);
    }
    return NULL;
}

static int child_call_exit(const struct case_ctx *c)
{
    (void)c;
    weft_ctx *w = NULL;
    void *h = NULL;
    if (load_guest(NULL, &w, &h) != 0)
        return 90;
    void (*call_exit)(int) =
        (void (*)(int))resolve_stub(w, h, "call_exit", "vFi");
    if (!call_exit)
        return 91;
    call_exit(42);
    fprintf(stderr, "call_exit unexpectedly returned\n");
    return 92;
}

static int child_multithread_exit(const struct case_ctx *c)
{
    (void)c;
    weft_ctx *w = NULL;
    void *h = NULL;
    if (load_guest(NULL, &w, &h) != 0)
        return 90;
    int (*spin)(int) = (int (*)(int))resolve_stub(w, h, "spin_work", "iFi");
    void (*call_exit)(int) =
        (void (*)(int))resolve_stub(w, h, "call_exit", "vFi");
    if (!spin || !call_exit)
        return 91;

    enum { NW = 4 };
    pthread_barrier_t barrier;
    pthread_barrier_init(&barrier, NULL, NW + 1);
    struct spin_arg args[NW];
    pthread_t tids[NW];
    for (int i = 0; i < NW; ++i) {
        args[i].spin = spin;
        args[i].barrier = &barrier;
        args[i].iterations = 2000 + i * 100;
        pthread_create(&tids[i], NULL, spin_worker, &args[i]);
    }
    pthread_barrier_wait(&barrier);
    usleep(50000);
    printf("[OBS] %d host worker threads active, guest exit(42)\n", NW);
    fflush(stdout);
    call_exit(42);
    fprintf(stderr, "call_exit unexpectedly returned\n");
    return 92;
}

struct exit_caller_arg {
    void (*call_exit)(int);
    pthread_barrier_t *barrier;
};

static void *exit_caller_thread(void *p)
{
    struct exit_caller_arg *a = (struct exit_caller_arg *)p;
    pthread_barrier_wait(a->barrier);
    usleep(80000);
    printf("[OBS] host thread calling guest exit(42) while other host threads run guest code\n");
    fflush(stdout);
    a->call_exit(42);
    fprintf(stderr, "call_exit unexpectedly returned in exit thread\n");
    _exit(93);
    return NULL;
}

static int child_host_concurrent(const struct case_ctx *c)
{
    (void)c;
    weft_ctx *w = NULL;
    void *h = NULL;
    if (load_guest(NULL, &w, &h) != 0)
        return 90;
    int (*spin)(int) = (int (*)(int))resolve_stub(w, h, "spin_work", "iFi");
    void (*call_exit)(int) =
        (void (*)(int))resolve_stub(w, h, "call_exit", "vFi");
    if (!spin || !call_exit)
        return 91;

    enum { NSPIN = 3 };
    pthread_barrier_t barrier;
    pthread_barrier_init(&barrier, NULL, NSPIN + 2);
    struct spin_arg sargs[NSPIN];
    pthread_t stids[NSPIN];
    for (int i = 0; i < NSPIN; ++i) {
        sargs[i].spin = spin;
        sargs[i].barrier = &barrier;
        sargs[i].iterations = 2000 + i * 77;
        pthread_create(&stids[i], NULL, spin_worker, &sargs[i]);
    }
    struct exit_caller_arg earg = {call_exit, &barrier};
    pthread_t etid;
    pthread_create(&etid, NULL, exit_caller_thread, &earg);
    pthread_barrier_wait(&barrier);
    for (;;) {
        (void)spin(2000);
    }
    return 92;
}

static int child_atexit_plain(const struct case_ctx *c)
{
    weft_ctx *w = NULL;
    void *h = NULL;
    if (load_guest(NULL, &w, &h) != 0)
        return 90;
    void (*fn)(int, const char *) =
        (void (*)(int, const char *))resolve_stub(w, h, "exit_atexit", "vFip");
    if (!fn)
        return 91;
    fn(42, c->marker);
    fprintf(stderr, "exit_atexit unexpectedly returned\n");
    return 92;
}

static int child_atexit_cxa(const struct case_ctx *c)
{
    weft_ctx *w = NULL;
    void *h = NULL;
    if (load_guest(NULL, &w, &h) != 0)
        return 90;
    void (*fn)(int, const char *) =
        (void (*)(int, const char *))resolve_stub(
            w, h, "exit_cxa_atexit", "vFip");
    if (!fn)
        return 91;
    fn(42, c->marker);
    fprintf(stderr, "exit_cxa_atexit unexpectedly returned\n");
    return 92;
}

static int child_underscore(const struct case_ctx *c)
{
    weft_ctx *w = NULL;
    void *h = NULL;
    if (load_guest(NULL, &w, &h) != 0)
        return 90;
    void (*fn)(int, const char *) =
        (void (*)(int, const char *))resolve_stub(
            w, h, "exit_underscore", "vFip");
    if (!fn)
        return 91;
    fn(43, c->marker);
    fprintf(stderr, "exit_underscore unexpectedly returned\n");
    return 92;
}

static int child_upper(const struct case_ctx *c)
{
    weft_ctx *w = NULL;
    void *h = NULL;
    if (load_guest(NULL, &w, &h) != 0)
        return 90;
    void (*fn)(int, const char *) =
        (void (*)(int, const char *))resolve_stub(w, h, "exit_upper", "vFip");
    if (!fn)
        return 91;
    fn(44, c->marker);
    fprintf(stderr, "exit_upper unexpectedly returned\n");
    return 92;
}

static int child_reentrant(const struct case_ctx *c)
{
    weft_ctx *w = NULL;
    void *h = NULL;
    if (load_guest(NULL, &w, &h) != 0)
        return 90;
    void (*fn)(int, int, const char *) =
        (void (*)(int, int, const char *))resolve_stub(
            w, h, "exit_reentrant", "vFiip");
    if (!fn)
        return 91;
    fn(42, 7, c->marker);
    fprintf(stderr, "exit_reentrant unexpectedly returned\n");
    return 92;
}

static int child_park(const struct case_ctx *c)
{
    weft_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.struct_size = sizeof(cfg);
    cfg.abi_version = WEFT_ABI_VERSION;
    cfg.dynarec = -1;
    cfg.exit_policy = WEFT_EXIT_PARK;

    weft_ctx *w = NULL;
    void *h = NULL;
    if (load_guest(&cfg, &w, &h) != 0)
        return 90;
    void (*call_exit)(int) =
        (void (*)(int))resolve_stub(w, h, "call_exit", "vFi");
    if (!call_exit)
        return 91;
    if (write_file(c->marker, "A") != 0)
        return 93;
    call_exit(42);
    fprintf(stderr, "call_exit unexpectedly returned under PARK\n");
    return 92;
}

static int child_return_error(const struct case_ctx *c)
{
    weft_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.struct_size = sizeof(cfg);
    cfg.abi_version = WEFT_ABI_VERSION;
    cfg.dynarec = -1;
    cfg.exit_policy = WEFT_EXIT_RETURN_ERROR;
    cfg.log_path = c->aux_log_path;

    weft_ctx *w = NULL;
    void *h = NULL;
    if (load_guest(&cfg, &w, &h) != 0)
        return 90;
    void (*fn)(int, const char *) =
        (void (*)(int, const char *))resolve_stub(
            w, h, "exit_then_mark", "vFip");
    if (!fn)
        return 91;
    fn(42, c->marker);

    char logbuf[4096];
    logbuf[0] = '\0';
    if (read_file(c->aux_log_path, logbuf, sizeof(logbuf)) < 0 ||
        strstr(logbuf, "WEFT_EXIT_RETURN_ERROR") == NULL ||
        strstr(logbuf, "42") == NULL) {
        fprintf(stderr, "RETURN_ERROR diagnostic missing in engine log: %s\n",
                logbuf);
        return 94;
    }
    printf("[OBS] RETURN_ERROR guest exit(42) returned to caller\n");
    fflush(stdout);
    return 0;
}

static int load_guest_policy(weft_exit_policy policy, weft_ctx **out_w,
                             void **out_h)
{
    weft_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.struct_size = sizeof(cfg);
    cfg.abi_version = WEFT_ABI_VERSION;
    cfg.dynarec = -1;
    cfg.exit_policy = policy;
    return load_guest(&cfg, out_w, out_h);
}

/* Task 6.8: a TLS destructor registered by the guest DSO must execute before
 * engine cleanup unmaps that DSO. */
static int child_tls_dtor_before_dso_close(const struct case_ctx *c)
{
    weft_ctx *w = NULL;
    void *h = NULL;

    if (load_guest(NULL, &w, &h) != 0)
        return 90;
    void (*fn)(const char *) =
        (void (*)(const char *))resolve_stub(w, h, "tls_register_dtor", "vFp");
    if (!fn)
        return 91;
    fn(c->marker);
    if (weft_unload(w) != WEFT_OK) {
        fprintf(stderr, "weft_unload failed after TLS dtor registration\n");
        return 94;
    }
    return 0;
}

/* Task 6.9: fini/destructor registers a TLS destructor for the same DSO; it
 * must run after fini and before the ELF is unmapped, exactly once. */
static int child_tls_dtor_registered_in_fini(const struct case_ctx *c)
{
    weft_ctx *w = NULL;
    void *h = NULL;

    if (load_guest(NULL, &w, &h) != 0)
        return 90;
    void (*fn)(const char *) = (void (*)(const char *))resolve_stub(
        w, h, "tls_register_dtor_in_fini", "vFp");
    if (!fn)
        return 91;
    fn(c->marker);
    if (weft_unload(w) != WEFT_OK) {
        fprintf(stderr, "weft_unload failed after fini TLS dtor registration\n");
        return 94;
    }
    return 0;
}

static int child_exit_two_threads_race(const struct case_ctx *c)
{
    weft_ctx *w = NULL;
    void *h = NULL;

    if (load_guest(NULL, &w, &h) != 0)
        return 90;
    void (*fn)(int, const char *) = (void (*)(int, const char *))resolve_stub(
        w, h, "exit_two_threads_race", "vFip");
    if (!fn)
        return 91;
    fn(500, c->marker);
    fprintf(stderr, "exit_two_threads_race unexpectedly returned\n");
    return 92;
}

static int child_exit_register_threads(const struct case_ctx *c)
{
    weft_ctx *w = NULL;
    void *h = NULL;

    if (load_guest(NULL, &w, &h) != 0)
        return 90;
    void (*fn)(int, int, const char *) =
        (void (*)(int, int, const char *))resolve_stub(
            w, h, "exit_register_threads", "vFiip");
    if (!fn)
        return 91;
    fn(8, 16, c->marker);
    fprintf(stderr, "exit_register_threads unexpectedly returned\n");
    return 92;
}

static int child_cxa_finalize_threads(const struct case_ctx *c)
{
    weft_ctx *w = NULL;
    void *h = NULL;

    if (load_guest(NULL, &w, &h) != 0)
        return 90;
    void (*fn)(int, int, const char *) =
        (void (*)(int, int, const char *))resolve_stub(
            w, h, "cxa_finalize_threads", "vFiip");
    if (!fn)
        return 91;
    fn(8, 16, c->marker);
    return 0;
}

static int child_cxa_finalize_while_register(const struct case_ctx *c)
{
    weft_ctx *w = NULL;
    void *h = NULL;

    if (load_guest(NULL, &w, &h) != 0)
        return 90;
    void (*fn)(int, int, const char *) =
        (void (*)(int, int, const char *))resolve_stub(
            w, h, "cxa_finalize_while_register", "vFiip");
    if (!fn)
        return 91;
    fn(8, 16, c->marker);
    return 0;
}

static int child_underscore_park(const struct case_ctx *c)
{
    weft_ctx *w = NULL;
    void *h = NULL;

    if (load_guest_policy(WEFT_EXIT_PARK, &w, &h) != 0)
        return 90;
    void (*fn)(int, const char *) =
        (void (*)(int, const char *))resolve_stub(
            w, h, "exit_underscore", "vFip");
    if (!fn)
        return 91;
    fn(43, c->marker);
    fprintf(stderr, "_exit unexpectedly returned under PARK\n");
    return 92;
}

static int child_upper_park(const struct case_ctx *c)
{
    weft_ctx *w = NULL;
    void *h = NULL;

    if (load_guest_policy(WEFT_EXIT_PARK, &w, &h) != 0)
        return 90;
    void (*fn)(int, const char *) = (void (*)(int, const char *))resolve_stub(
        w, h, "exit_upper", "vFip");
    if (!fn)
        return 91;
    fn(44, c->marker);
    fprintf(stderr, "_Exit unexpectedly returned under PARK\n");
    return 92;
}

static int child_underscore_return_error(const struct case_ctx *c)
{
    weft_ctx *w = NULL;
    void *h = NULL;

    if (load_guest_policy(WEFT_EXIT_RETURN_ERROR, &w, &h) != 0)
        return 90;
    void (*fn)(int, const char *) =
        (void (*)(int, const char *))resolve_stub(
            w, h, "exit_underscore", "vFip");
    if (!fn)
        return 91;
    fn(45, c->marker);
    fprintf(stderr, "_exit unexpectedly returned under RETURN_ERROR\n");
    return 92;
}

static int child_upper_return_error(const struct case_ctx *c)
{
    weft_ctx *w = NULL;
    void *h = NULL;

    if (load_guest_policy(WEFT_EXIT_RETURN_ERROR, &w, &h) != 0)
        return 90;
    void (*fn)(int, const char *) = (void (*)(int, const char *))resolve_stub(
        w, h, "exit_upper", "vFip");
    if (!fn)
        return 91;
    fn(46, c->marker);
    fprintf(stderr, "_Exit unexpectedly returned under RETURN_ERROR\n");
    return 92;
}

static int child_return_error_no_cleanup(const struct case_ctx *c)
{
    weft_ctx *w = NULL;
    void *h = NULL;

    if (load_guest_policy(WEFT_EXIT_RETURN_ERROR, &w, &h) != 0)
        return 90;
    void (*fn)(int, const char *) = (void (*)(int, const char *))resolve_stub(
        w, h, "exit_atexit_then_mark", "vFip");
    if (!fn)
        return 91;
    fn(42, c->marker);
    return 0;
}

/* ---- parent-side case runner ---- */

typedef int (*child_fn)(const struct case_ctx *);

struct wait_result {
    int timed_out;
    int exited;
    int exit_code;
    int signaled;
    int term_sig;
};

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

static struct wait_result wait_child(pid_t pid, int timeout_ms)
{
    struct wait_result r;
    memset(&r, 0, sizeof(r));
    int status = 0;
    int waited = 0;
    int env_ms = env_case_timeout_ms();
    if (env_ms > 0)
        timeout_ms = env_ms;
    for (;;) {
        pid_t got = waitpid(pid, &status, WNOHANG);
        if (got == pid) {
            if (WIFSIGNALED(status))
                (void)kill(-pid, SIGKILL);
            if (WIFEXITED(status)) {
                r.exited = 1;
                r.exit_code = WEXITSTATUS(status);
            } else if (WIFSIGNALED(status)) {
                r.signaled = 1;
                r.term_sig = WTERMSIG(status);
            }
            return r;
        }
        if (got < 0) {
            if (errno == EINTR)
                continue;
            return r;
        }
        if (waited >= timeout_ms) {
            (void)kill(-pid, SIGKILL);
            (void)kill(pid, SIGKILL);
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
                ;
            (void)kill(-pid, SIGKILL);
            r.timed_out = 1;
            if (WIFSIGNALED(status)) {
                r.signaled = 1;
                r.term_sig = WTERMSIG(status);
            }
            return r;
        }
        usleep(10000);
        waited += 10;
    }
}

static int log_has_crash_marker(const char *log_path)
{
    char buf[65536];
    int n = read_file(log_path, buf, sizeof(buf));
    if (n <= 0)
        return 0;
    return strstr(buf, "Sigfault/Segbus") != NULL ||
           strstr(buf, "Segmentation fault") != NULL ||
           strstr(buf, "SIGSEGV") != NULL ||
           strstr(buf, "SIGABRT") != NULL ||
           strstr(buf, "Aborted") != NULL;
}

static int make_path(char *out, size_t cap, const char *name, const char *suffix)
{
    int n = snprintf(out, cap, "%s/%s%s", g_case_dir, name, suffix);
    return n > 0 && (size_t)n < cap;
}

static void run_exit_case(const char *name, child_fn fn, int expected_code,
                          const char *marker_expect, int forbid_crash,
                          int timeout_ms)
{
    struct case_ctx ctx;
    memset(&ctx, 0, sizeof(ctx));
    char marker[1024], log_path[1024], aux_log[1024];
    if (!make_path(marker, sizeof(marker), name, ".marker") ||
        !make_path(log_path, sizeof(log_path), name, ".log") ||
        !make_path(aux_log, sizeof(aux_log), name, ".engine.log")) {
        CASE_FAIL(name, "path too long");
        return;
    }
    unlink(marker);
    unlink(log_path);
    unlink(aux_log);
    ctx.name = name;
    ctx.marker = marker;
    ctx.log_path = log_path;
    ctx.aux_log_path = aux_log;

    pid_t pid = fork();
    if (pid < 0) {
        CASE_FAIL(name, "fork failed: %s", strerror(errno));
        return;
    }
    if (pid == 0) {
        (void)setpgid(0, 0);
        int fd = open(log_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) {
            dup2(fd, STDOUT_FILENO);
            dup2(fd, STDERR_FILENO);
            if (fd > STDERR_FILENO)
                close(fd);
        }
        int rc = fn(&ctx);
        if (rc != 0) {
            printf("[FAIL] %s child setup/check failed rc=%d\n", name, rc);
            fflush(stdout);
        }
        _exit(rc & 0xff);
    }
    (void)setpgid(pid, pid);

    struct wait_result wr = wait_child(pid, timeout_ms);
    if (wr.timed_out) {
        CASE_FAIL(name, "timeout after %dms", timeout_ms);
        return;
    }
    if (wr.signaled) {
        CASE_FAIL(name, "child terminated by signal %d", wr.term_sig);
        return;
    }
    if (!wr.exited || wr.exit_code != expected_code) {
        CASE_FAIL(name, "expected exit code %d, got %d (exited=%d signaled=%d)",
                  expected_code, wr.exit_code, wr.exited, wr.signaled);
        return;
    }
    if (marker_expect != NULL) {
        char got[4096];
        int n = read_file(marker, got, sizeof(got));
        if (marker_expect[0] == '\0') {
            if (n > 0) {
                CASE_FAIL(name, "unexpected cleanup marker content '%s'", got);
                return;
            }
        } else {
            if (n < 0 || strcmp(got, marker_expect) != 0) {
                CASE_FAIL(name, "cleanup marker expected '%s', got '%s'",
                          marker_expect, n >= 0 ? got : "(missing)");
                return;
            }
        }
    }
    if (forbid_crash && log_has_crash_marker(log_path)) {
        CASE_FAIL(name, "crash marker found in case log");
        return;
    }
    CASE_PASS(name);
}

static void run_park_case(const char *name)
{
    struct case_ctx ctx;
    memset(&ctx, 0, sizeof(ctx));
    char marker[1024], log_path[1024];
    if (!make_path(marker, sizeof(marker), name, ".armed") ||
        !make_path(log_path, sizeof(log_path), name, ".log")) {
        CASE_FAIL(name, "path too long");
        return;
    }
    unlink(marker);
    unlink(log_path);
    ctx.name = name;
    ctx.marker = marker;
    ctx.log_path = log_path;

    pid_t pid = fork();
    if (pid < 0) {
        CASE_FAIL(name, "fork failed: %s", strerror(errno));
        return;
    }
    if (pid == 0) {
        (void)setpgid(0, 0);
        int fd = open(log_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) {
            dup2(fd, STDOUT_FILENO);
            dup2(fd, STDERR_FILENO);
            if (fd > STDERR_FILENO)
                close(fd);
        }
        int rc = child_park(&ctx);
        _exit(rc & 0xff);
    }
    (void)setpgid(pid, pid);

    int armed = 0;
    for (int i = 0; i < 200; ++i) {
        if (file_exists_nonempty(marker)) {
            armed = 1;
            break;
        }
        int status = 0;
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid) {
            (void)kill(-pid, SIGKILL);
            CASE_FAIL(name, "child exited before park hang (status=0x%x)", status);
            return;
        }
        usleep(10000);
    }
    if (!armed) {
        (void)kill(-pid, SIGKILL);
        (void)kill(pid, SIGKILL);
        while (waitpid(pid, NULL, 0) < 0 && errno == EINTR)
            ;
        CASE_FAIL(name, "child did not reach PARK hang within 2s");
        return;
    }
    usleep(300000);
    int status = 0;
    pid_t r = waitpid(pid, &status, WNOHANG);
    if (r == pid) {
        (void)kill(-pid, SIGKILL);
        if (WIFSIGNALED(status))
            CASE_FAIL(name, "child died by signal %d instead of hanging",
                      WTERMSIG(status));
        else
            CASE_FAIL(name, "child exited with %d instead of hanging",
                      WEXITSTATUS(status));
        return;
    }
    (void)kill(-pid, SIGKILL);
    (void)kill(pid, SIGKILL);
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
        ;
    CASE_PASS(name);
}

int main(int argc, char **argv)
{
    const char *env_dir = getenv("WEFT_EXIT_CASE_DIR");
    int no_fork = 0;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--no-fork") == 0) {
            no_fork = 1;
        } else if (strcmp(argv[i], "--guest") == 0 && i + 1 < argc) {
            g_guest_so = argv[++i];
        } else if (strcmp(argv[i], "--case-dir") == 0 && i + 1 < argc) {
            g_case_dir = argv[++i];
        } else if (argv[i][0] != '-') {
            g_guest_so = argv[i];
        } else {
            fprintf(stderr, "[FAIL] exit: unknown argument: %s\n", argv[i]);
            return 2;
        }
    }
    if (!g_case_dir)
        g_case_dir = env_dir ? env_dir : "/tmp";
    if (!g_guest_so) {
        fprintf(stderr, "[FAIL] exit: missing guest shared library path\n");
        return 2;
    }
    (void)no_fork; /* exit cases always need process isolation */

    char reg_expected[129];
    char finalize_expected[33];
    memset(reg_expected, 'R', 128);
    reg_expected[128] = '\0';
    memset(finalize_expected, 'R', 32);
    finalize_expected[32] = '\0';

    run_exit_case("exit.default_linux", child_call_exit, 42, NULL, 1, 8000);
    run_exit_case("exit.multithread", child_multithread_exit, 42, NULL, 1,
                  8000);
    run_exit_case("exit.atexit", child_atexit_plain, 42, "X", 1, 8000);
    run_exit_case("exit.cxa_atexit", child_atexit_cxa, 42, "C", 1, 8000);
    run_exit_case("exit._exit", child_underscore, 43, "", 1, 8000);
    run_exit_case("exit._Exit", child_upper, 44, "", 1, 8000);
    run_exit_case("exit.reentrant", child_reentrant, 7, "H", 1, 8000);
    run_exit_case("exit.host_concurrent", child_host_concurrent, 42, NULL, 1,
                  8000);
    run_park_case("exit.park");
    run_exit_case("exit.return_error", child_return_error, 0, "R", 0, 8000);

    /* Task 6.8 red contracts / regression guards. */
    run_exit_case("exit.tls_dtor_before_dso_close",
                  child_tls_dtor_before_dso_close, 0, "T", 1, 8000);
    run_exit_case("exit.tls_dtor_registered_in_fini",
                  child_tls_dtor_registered_in_fini, 0, "T", 1, 8000);
    run_exit_case("exit.multithread_cleanup_race",
                  child_exit_two_threads_race, 42, "SE", 1, 8000);
    run_exit_case("exit.multithread_atexit_register",
                  child_exit_register_threads, 42, reg_expected, 1, 8000);
    run_exit_case("exit.cxa_finalize_multithread",
                  child_cxa_finalize_threads, 0, finalize_expected, 1, 8000);
    run_exit_case("exit.cxa_finalize_while_register",
                  child_cxa_finalize_while_register, 0, reg_expected, 1, 8000);
    run_exit_case("exit._exit_park", child_underscore_park, 43, "", 1, 8000);
    run_exit_case("exit._Exit_park", child_upper_park, 44, "", 1, 8000);
    run_exit_case("exit._exit_return_error", child_underscore_return_error, 45,
                  "", 1, 8000);
    run_exit_case("exit._Exit_return_error", child_upper_return_error, 46, "",
                  1, 8000);
    run_exit_case("exit.return_error_no_cleanup",
                  child_return_error_no_cleanup, 0, "R", 1, 8000);

    printf("exit summary: %d failure(s)\n", g_failures);
    return g_failures == 0 ? 0 : 1;
}
