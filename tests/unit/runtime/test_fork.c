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

#include "runtime/fork.h"
#include "weft.h"

static int g_pass = 0;
static int g_fail = 0;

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

int main(void)
{
    test_state_basics();
    test_atfork_order_and_unregister();
    test_repeated_fork_and_grandchild();
    test_concurrency();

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

        if (!tmpdir) {
            fprintf(stderr, "FAIL: mkdtemp: %s\n", strerror(errno));
            return 1;
        }
        snprintf(guest_src, sizeof(guest_src), "%s/guest_fork.c", tmpdir);
        snprintf(guest_so, sizeof(guest_so), "%s/guest_fork.so", tmpdir);
        snprintf(log_path, sizeof(log_path), "%s/fork.log", tmpdir);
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
                  "}\n", f);
            fclose(f);
        }
        snprintf(cmd, sizeof(cmd),
                 "zig cc -target x86_64-linux-gnu -shared -fPIC -O2 -pthread -o '%s' '%s' 2>/dev/null",
                 guest_so, guest_src);
        if (system(cmd) != 0) {
            fprintf(stderr, "SKIP: zig cc unavailable for fork integration tests\n");
            executable = 0;
        }
        if (executable) {
            args.guest = guest_so;
            args.log_path = log_path;
            CHECK(run_child(child_guest_fork_semantics, &args) == 1);
            CHECK(run_child(child_host_fork_unload, &args) == 1);
            CHECK(run_child(child_host_fork_with_workers, &args) == 1);
            CHECK(run_child(child_guest_exit45, &args) == 1);
        }
        {
            char rm_cmd[1024];
            snprintf(rm_cmd, sizeof(rm_cmd), "rm -rf '%s'", tmpdir);
            (void)system(rm_cmd);
        }
    }

    printf("runtime fork tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
