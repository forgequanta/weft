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
#include "../../common.h"

typedef struct opts {
    const char *guest;
    const char *helper;
    const char *helper_dep;
    const char *helper_missing_dep;
    const char *helper_bad_dep;
    const char *helper_missing_deep;
    const char *proc_self_exe;
    const char *linger_helper;
    const char *native;
    const char *work_dir;
    const char *fake_lib_dir;
    const char *path1;
    const char *path2;
    const char *setuid_path;
    const char *script_x86;
    const char *script_host;
    const char *script_multi;
    const char *script_inner;
    const char *script_loop;
    const char *script_missing;
    const char *path_all_eacces;
    const char *libpaths;
    const char *only_case;
} opts_t;

static opts_t g_opt;
static weft_ctx *g_w;
static void *g_lib;
static const char *g_case = "guest_exec";

typedef int (*fn_pp)(const char *, const char *);
typedef int (*fn_pppp)(const char *, const char *, const char *, const char *);
typedef int (*fn_ppp)(const char *, const char *, const char *);
typedef int (*fn_ppppp)(const char *, const char *, const char *, const char *, int *);
typedef int (*fn_v)(void);

static void *resolve_sym(const char *name, const char *sig)
{
    void *p = weft_dlsym_with_signature(g_w, g_lib, name, sig);
    if (!p)
        TEST_FAIL(g_case, "dlsym(%s, %s) failed: %s", name, sig,
                  weft_dlerror(g_w) ? weft_dlerror(g_w) : "(null)");
    return p;
}

static int setup(void)
{
    if (g_opt.libpaths) {
        weft_config cfg;
        memset(&cfg, 0, sizeof(cfg));
        cfg.struct_size = sizeof(cfg);
        cfg.abi_version = WEFT_ABI_VERSION;
        cfg.dynarec = -1;
        cfg.exit_policy = WEFT_EXIT_LINUX;
        cfg.library_paths = g_opt.libpaths;
        g_w = weft_load(&cfg);
    } else {
        g_w = weft_load(NULL);
    }
    if (!g_w) {
        TEST_FAIL(g_case, "weft_load failed");
        return -1;
    }
    g_lib = weft_dlopen(g_w, g_opt.guest, RTLD_NOW);
    if (!g_lib) {
        TEST_FAIL(g_case, "weft_dlopen(%s) failed: %s", g_opt.guest,
                  weft_dlerror(g_w) ? weft_dlerror(g_w) : "(null)");
        return -1;
    }
    return 0;
}

static void teardown(void)
{
    if (g_w)
        weft_unload(g_w);
}

static int read_fd_all(int fd, char *buf, size_t cap)
{
    size_t len = 0;
    while (len + 1 < cap) {
        ssize_t n = read(fd, buf + len, cap - len - 1);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;
        len += (size_t)n;
    }
    buf[len] = '\0';
    return (int)len;
}

static int count_substr(const char *hay, const char *needle)
{
    int n = 0;
    if (!needle || !*needle)
        return 0;
    for (const char *p = hay; (p = strstr(p, needle)) != NULL; p += strlen(needle))
        ++n;
    return n;
}

static int run_case_rc_ex(const char *name, int expected_exit,
                          const char *must, const char *must_not,
                          const char *must_once, int (*fn)(void))
{
    if (g_opt.only_case && strcmp(g_opt.only_case, "default") != 0 &&
        strcmp(g_opt.only_case, name) != 0)
        return 0;
    int pfd[2];
    if (pipe(pfd) != 0) {
        TEST_FAIL(name, "pipe failed");
        return 1;
    }
    pid_t pid = fork();
    if (pid == 0) {
        close(pfd[0]);
        dup2(pfd[1], STDOUT_FILENO);
        dup2(pfd[1], STDERR_FILENO);
        close(pfd[1]);
        int rc = fn();
        fflush(stdout);
        fflush(stderr);
        _exit(rc);
    }
    close(pfd[1]);
    char out[16384];
    read_fd_all(pfd[0], out, sizeof(out));
    close(pfd[0]);
    int st = 0;
    waitpid(pid, &st, 0);
    int ok = 1;
    if (WIFSIGNALED(st)) {
        TEST_FAIL(name, "child killed by signal %d", WTERMSIG(st));
        return 1;
    }
    int code = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
    if (expected_exit >= 0 && code != expected_exit) {
        TEST_FAIL(name, "exit=%d expected=%d out=%.*s", code, expected_exit,
                  (int)sizeof(out), out);
        ok = 0;
    }
    if (must && !strstr(out, must)) {
        TEST_FAIL(name, "missing '%s' in output: %.*s", must, (int)sizeof(out),
                  out);
        ok = 0;
    }
    if (must_not && strstr(out, must_not)) {
        TEST_FAIL(name, "unexpected '%s' in output: %.*s", must_not,
                  (int)sizeof(out), out);
        ok = 0;
    }
    if (must_once && count_substr(out, must_once) != 1) {
        TEST_FAIL(name, "expected exactly one '%s' in output: %.*s", must_once,
                  (int)sizeof(out), out);
        ok = 0;
    }
    if (ok)
        TEST_PASS(name);
    return ok ? 0 : 1;
}

static int run_case_rc(const char *name, int expected_exit,
                       const char *must, const char *must_not,
                       int (*fn)(void))
{
    return run_case_rc_ex(name, expected_exit, must, must_not, NULL, fn);
}

static int run_envp_exact(const char *name, int (*fn)(void))
{
    if (g_opt.only_case && strcmp(g_opt.only_case, "default") != 0 &&
        strcmp(g_opt.only_case, name) != 0)
        return 0;
    int pfd[2];
    if (pipe(pfd) != 0)
        return 1;
    pid_t pid = fork();
    if (pid == 0) {
        close(pfd[0]);
        dup2(pfd[1], STDOUT_FILENO);
        dup2(pfd[1], STDERR_FILENO);
        close(pfd[1]);
        int rc = fn();
        fflush(stdout);
        fflush(stderr);
        _exit(rc);
    }
    close(pfd[1]);
    char out[16384];
    read_fd_all(pfd[0], out, sizeof(out));
    close(pfd[0]);
    int st = 0;
    waitpid(pid, &st, 0);
    int env_lines = 0;
    int exact = 0;
    char *save = NULL;
    for (char *line = strtok_r(out, "\n", &save); line;
         line = strtok_r(NULL, "\n", &save)) {
        if (strncmp(line, "env=", 4) == 0) {
            ++env_lines;
            if (strcmp(line, "env=FOO=bar") == 0)
                exact = 1;
        }
    }
    if (!WIFEXITED(st) || WEXITSTATUS(st) != 7 || env_lines != 1 || !exact) {
        TEST_FAIL(name, "exact envp mismatch status=%d env_lines=%d exact=%d out=%.*s",
                  st, env_lines, exact, (int)sizeof(out), out);
        return 1;
    }
    TEST_PASS(name);
    return 0;
}

static int child_preflight(void)
{
    if (setup() != 0)
        return 2;
    fn_pp fail = (fn_pp)resolve_sym("gexec_exec_fail", "iFpp");
    if (!fail)
        return 2;
    if (fail("/nonexistent/weft-gexec-missing", "x") != ENOENT)
        return 3;
    char p[512];
    snprintf(p, sizeof(p), "%s/nonexec", g_opt.work_dir);
    int fd = open(p, O_CREAT | O_WRONLY | O_TRUNC, 0644);
    if (fd >= 0)
        close(fd);
    if (fail(p, "x") != EACCES)
        return 4;
    snprintf(p, sizeof(p), "%s", g_opt.work_dir);
    if (fail(p, "x") != EACCES)
        return 5;
    snprintf(p, sizeof(p), "%s/badelf", g_opt.work_dir);
    fd = open(p, O_CREAT | O_WRONLY | O_TRUNC, 0755);
    if (fd >= 0) {
        write(fd, "not-an-elf", 10);
        close(fd);
    }
    if (fail(p, "x") != ENOEXEC)
        return 6;
    teardown();
    return 0;
}

static int child_setuid(void)
{
    if (setup() != 0)
        return 2;
    fn_pp fail = (fn_pp)resolve_sym("gexec_exec_fail", "iFpp");
    if (!fail)
        return 2;
    int rc = fail(g_opt.setuid_path, "suid");
    teardown();
    return rc == EPERM ? 0 : 3;
}

static int child_missing_dep(void)
{
    if (setup() != 0)
        return 2;
    fn_pp fail = (fn_pp)resolve_sym("gexec_exec_fail", "iFpp");
    if (!fail)
        return 2;
    int rc = fail(g_opt.helper_missing_dep, "md");
    teardown();
    return rc == ENOENT ? 0 : 3;
}

static int child_spawn_missing_dep(void)
{
    if (setup() != 0)
        return 2;
    fn_ppppp sp = (fn_ppppp)resolve_sym("gexec_spawn", "iFppppp");
    if (!sp)
        return 2;
    int pid = -1;
    int rc = sp(g_opt.helper_missing_dep, "md", "exit=0", "FOO=bar", &pid);
    teardown();
    return (rc == ENOENT && pid == 0) ? 0 : 3;
}

static int child_envp_exact(void)
{
    if (setup() != 0)
        return 2;
    fn_pppp exec_env = (fn_pppp)resolve_sym("gexec_exec_env", "iFpppp");
    if (!exec_env)
        return 2;
    int rc = exec_env(g_opt.helper, "custom0", "exit=7", "FOO=bar");
    (void)rc;
    teardown();
    return 98;
}

static int child_exit_42(void)
{
    if (setup() != 0)
        return 2;
    fn_pppp exec_env = (fn_pppp)resolve_sym("gexec_exec_env", "iFpppp");
    if (!exec_env)
        return 2;
    exec_env(g_opt.helper, "exit42", "exit=42", "FOO=bar");
    return 97;
}

static int child_underscore_exit(void)
{
    if (setup() != 0)
        return 2;
    fn_pppp exec_env = (fn_pppp)resolve_sym("gexec_exec_env", "iFpppp");
    if (!exec_env)
        return 2;
    exec_env(g_opt.helper, "uexit0", "uexit", "FOO=bar");
    return 97;
}

static int child_load_fail_bad_dep(void)
{
    if (setup() != 0)
        return 2;
    fn_pppp exec_env = (fn_pppp)resolve_sym("gexec_exec_env", "iFpppp");
    if (!exec_env)
        return 2;
    exec_env(g_opt.helper_bad_dep, "baddep", "exit=0", "FOO=bar");
    return 97;
}

static int child_load_fail_deep_missing(void)
{
    if (setup() != 0)
        return 2;
    fn_pppp exec_env = (fn_pppp)resolve_sym("gexec_exec_env", "iFpppp");
    if (!exec_env)
        return 2;
    exec_env(g_opt.helper_missing_deep, "missingdeep", "exit=0", "FOO=bar");
    return 97;
}

static int child_proc_self_helper(void)
{
    if (setup() != 0)
        return 2;
    fn_pppp exec_env = (fn_pppp)resolve_sym("gexec_exec_env", "iFpppp");
    if (!exec_env)
        return 2;
    exec_env(g_opt.proc_self_exe, "pse0", "arg1", "FOO=bar");
    return 97;
}

static int child_fd_cloexec(void)
{
    if (setup() != 0)
        return 2;
    int (*fn)(const char *) = (int (*)(const char *))resolve_sym(
        "gexec_fd_cloexec_test", "iFp");
    if (!fn)
        return 2;
    int rc = fn(g_opt.helper);
    teardown();
    return rc;
}

static int child_ebig(void)
{
    if (setup() != 0)
        return 2;
    int (*fn)(const char *) = (int (*)(const char *))resolve_sym(
        "gexec_exec_ebig", "iFp");
    if (!fn)
        return 2;
    int rc = fn(g_opt.helper);
    teardown();
    return rc == E2BIG ? 0 : 3;
}

static int child_all_eacces(void)
{
    if (setup() != 0)
        return 2;
    fn_ppp exec_path = (fn_ppp)resolve_sym("gexec_exec_path", "iFppp");
    if (!exec_path)
        return 2;
    int rc = exec_path("myprog", g_opt.path_all_eacces, "myprog");
    teardown();
    return rc == EACCES ? 0 : 3;
}

static int child_shebang_loop(void)
{
    if (setup() != 0)
        return 2;
    fn_pp fail = (fn_pp)resolve_sym("gexec_exec_fail", "iFpp");
    if (!fail)
        return 2;
    int rc = fail(g_opt.script_loop, "x");
    teardown();
    return rc == ELOOP ? 0 : 3;
}

static int child_shebang_missing(void)
{
    if (setup() != 0)
        return 2;
    fn_pp fail = (fn_pp)resolve_sym("gexec_exec_fail", "iFpp");
    if (!fail)
        return 2;
    int rc = fail(g_opt.script_missing, "x");
    teardown();
    return rc == ENOENT ? 0 : 3;
}

static int child_shebang_multi(void)
{
    if (setup() != 0)
        return 2;
    fn_pppp exec_env = (fn_pppp)resolve_sym("gexec_exec_env", "iFpppp");
    if (!exec_env)
        return 2;
    exec_env(g_opt.script_multi, "multi0", "origarg", "FOO=bar");
    return 97;
}

static int child_spawn_bad_dep(void)
{
    if (setup() != 0)
        return 2;
    fn_ppppp sp = (fn_ppppp)resolve_sym("gexec_spawn", "iFppppp");
    if (!sp)
        return 2;
    int pid = -1;
    int rc = sp(g_opt.helper_bad_dep, "baddep", "exit=0", "FOO=bar", &pid);
    teardown();
    return (rc == ENOEXEC && pid == 0) ? 0 : 3;
}

static int child_env_poison_ld(void)
{
    if (setup() != 0)
        return 2;
    fn_pppp exec_env = (fn_pppp)resolve_sym("gexec_exec_env", "iFpppp");
    if (!exec_env)
        return 2;
    char env[1024];
    snprintf(env, sizeof(env), "LD_LIBRARY_PATH=%s", g_opt.fake_lib_dir);
    exec_env(g_opt.helper, "ldpoison", "exit=0", env);
    return 97;
}

static int child_env_poison_box64(void)
{
    if (setup() != 0)
        return 2;
    fn_pppp exec_env = (fn_pppp)resolve_sym("gexec_exec_env", "iFpppp");
    if (!exec_env)
        return 2;
    exec_env(g_opt.helper, "b64poison", "exit=0", "BOX64_VERSION=1");
    return 97;
}

static int child_shebang_x86(void)
{
    if (setup() != 0)
        return 2;
    fn_pppp exec_env = (fn_pppp)resolve_sym("gexec_exec_env", "iFpppp");
    if (!exec_env)
        return 2;
    exec_env(g_opt.script_x86, g_opt.script_x86, "arg1", "FOO=bar");
    return 97;
}

static int child_shebang_host(void)
{
    if (setup() != 0)
        return 2;
    fn_pppp exec_env = (fn_pppp)resolve_sym("gexec_exec_env", "iFpppp");
    if (!exec_env)
        return 2;
    exec_env(g_opt.script_host, g_opt.script_host, "arg1", "FOO=bar");
    return 97;
}

static int child_native(void)
{
    if (setup() != 0)
        return 2;
    fn_pppp exec_env = (fn_pppp)resolve_sym("gexec_exec_env", "iFpppp");
    if (!exec_env)
        return 2;
    exec_env(g_opt.native, "native", "arg1", "FOO=bar");
    return 97;
}

static int child_proc_self(void)
{
    if (setup() != 0)
        return 2;
    fn_v self = (fn_v)resolve_sym("gexec_proc_self", "iFv");
    if (!self)
        return 2;
    int rc = self();
    teardown();
    return rc == ENOEXEC ? 0 : 3;
}

static int child_path_search(void)
{
    if (setup() != 0)
        return 2;
    fn_ppp exec_path = (fn_ppp)resolve_sym("gexec_exec_path", "iFppp");
    if (!exec_path)
        return 2;
    char pathbuf[1024];
    snprintf(pathbuf, sizeof(pathbuf), "%s:%s", g_opt.path1, g_opt.path2);
    exec_path("myprog", pathbuf, "myprog");
    return 97;
}

static int child_leading_dash(void)
{
    if (setup() != 0)
        return 2;
    if (chdir(g_opt.work_dir) != 0)
        return 2;
    fn_pppp exec_env = (fn_pppp)resolve_sym("gexec_exec_env", "iFpppp");
    if (!exec_env)
        return 2;
    exec_env("-weird", "argv0-custom", "exit=3", "FOO=bar");
    return 97;
}

static int child_dep_explicit(void)
{
    if (setup() != 0)
        return 2;
    fn_pppp exec_env = (fn_pppp)resolve_sym("gexec_exec_env", "iFpppp");
    if (!exec_env)
        return 2;
    exec_env(g_opt.helper_dep, "dep0", "exit=0", "FOO=bar");
    return 97;
}

static int child_helper_missing(void)
{
    if (setup() != 0)
        return 2;
    fn_pppp exec_env = (fn_pppp)resolve_sym("gexec_exec_env", "iFpppp");
    if (!exec_env)
        return 2;
    int rc = exec_env(g_opt.helper, "missing0", "exit=0", "FOO=bar");
    teardown();
    return rc == ENOENT ? 0 : 3;
}

static int child_spawn_success(void)
{
    if (setup() != 0)
        return 2;
    fn_ppppp sp = (fn_ppppp)resolve_sym("gexec_spawn", "iFppppp");
    if (!sp)
        return 2;
    int pid = -1;
    int rc = sp(g_opt.helper, "spawn0", "exit=9", "FOO=bar", &pid);
    if (rc != 0 || pid <= 0)
        return 3;
    int st = 0;
    if (waitpid(pid, &st, 0) != pid)
        return 4;
    if (!WIFEXITED(st) || WEXITSTATUS(st) != 9)
        return 5;
    teardown();
    return 0;
}

static int run_named(const char *name, int (*fn)(void), int expected_exit,
                     const char *must, const char *must_not)
{
    if (g_opt.only_case) {
        if (!strcmp(g_opt.only_case, "default")) {
            if (!strcmp(name, "guest_exec.dep_explicit") ||
                !strcmp(name, "guest_exec.helper_missing"))
                return 0;
        } else if (strcmp(g_opt.only_case, name) != 0) {
            return 0;
        }
    }
    return run_case_rc(name, expected_exit, must, must_not, fn);
}

static int proc_is_live(pid_t pid)
{
    char path[64];
    char buf[512];
    snprintf(path, sizeof(path), "/proc/%ld/stat", (long)pid);
    FILE *f = fopen(path, "r");
    if (!f)
        return 0;
    if (!fgets(buf, sizeof(buf), f)) {
        fclose(f);
        return 0;
    }
    fclose(f);
    char *rp = strrchr(buf, ')');
    if (!rp || rp[1] != ' ')
        return 0;
    char state = rp[2];
    return state != 'Z' && state != 'X';
}

struct spawn_thread_arg {
    fn_ppppp sp;
    const char *helper;
    int pid;
    int rc;
};

static void *spawn_helper_thread(void *opaque)
{
    struct spawn_thread_arg *a = (struct spawn_thread_arg *)opaque;
    int pid = -1;
    a->rc = a->sp(a->helper, "linger0", "ignore-term", "FOO=bar", &pid);
    a->pid = pid;
    return NULL;
}

static int test_helper_parent_death(void)
{
    const char *name = "guest_exec.helper_parent_death";
    if (g_opt.only_case && strcmp(g_opt.only_case, "default") != 0 &&
        strcmp(g_opt.only_case, name) != 0)
        return 0;
    if (!g_opt.linger_helper) {
        TEST_FAIL(name, "missing --linger-helper");
        return 1;
    }
    int ready[2], ctrl[2];
    if (pipe(ready) != 0 || pipe(ctrl) != 0) {
        TEST_FAIL(name, "pipe failed");
        return 1;
    }
    pid_t child = fork();
    if (child == 0) {
        close(ready[0]);
        close(ctrl[1]);
        if (setup() != 0)
            _exit(10);
        fn_ppppp sp = (fn_ppppp)resolve_sym("gexec_spawn", "iFppppp");
        if (!sp)
            _exit(11);
        struct spawn_thread_arg a = {sp, g_opt.linger_helper, -1, -1};
        pthread_t th;
        if (pthread_create(&th, NULL, spawn_helper_thread, &a) != 0)
            _exit(12);
        pthread_join(th, NULL);
        if (a.rc != 0 || a.pid <= 0)
            _exit(13);
        pid_t hp = (pid_t)a.pid;
        ssize_t w = write(ready[1], &hp, sizeof(hp));
        close(ready[1]);
        if (w != (ssize_t)sizeof(hp))
            _exit(14);
        char c;
        while (read(ctrl[0], &c, 1) < 0 && errno == EINTR) {
        }
        close(ctrl[0]);
        _exit(0);
    }
    close(ready[1]);
    close(ctrl[0]);
    pid_t helper = -1;
    size_t got = 0;
    while (got < sizeof(helper)) {
        ssize_t n = read(ready[0], (char *)&helper + got,
                         sizeof(helper) - got);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;
        got += (size_t)n;
    }
    close(ready[0]);
    if (got != sizeof(helper) || helper <= 1) {
        close(ctrl[1]);
        waitpid(child, NULL, 0);
        TEST_FAIL(name, "child failed to report helper pid (got=%zu)", got);
        return 1;
    }
    int alive = 1;
    for (int i = 0; i < 12; ++i) {
        usleep(100 * 1000);
        if (!proc_is_live(helper) || !proc_is_live(child)) {
            alive = 0;
            break;
        }
    }
    if (!alive) {
        close(ctrl[1]);
        waitpid(child, NULL, 0);
        kill(helper, SIGKILL);
        TEST_FAIL(name, "helper died while host process stayed alive");
        return 1;
    }
    close(ctrl[1]);
    int st = 0;
    waitpid(child, &st, 0);
    if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
        kill(helper, SIGKILL);
        TEST_FAIL(name, "host child exited abnormally status=%d", st);
        return 1;
    }
    int dead = 0;
    for (int i = 0; i < 100; ++i) {
        if (!proc_is_live(helper)) {
            dead = 1;
            break;
        }
        usleep(50 * 1000);
    }
    if (!dead) {
        kill(helper, SIGKILL);
        TEST_FAIL(name, "helper survived host process exit");
        return 1;
    }
    TEST_PASS(name);
    return 0;
}

int main(int argc, char **argv)
{
    for (int i = 1; i + 1 < argc; i += 2) {
        const char *k = argv[i];
        const char *v = argv[i + 1];
        if (!strcmp(k, "--guest")) g_opt.guest = v;
        else if (!strcmp(k, "--helper")) g_opt.helper = v;
        else if (!strcmp(k, "--helper-dep")) g_opt.helper_dep = v;
        else if (!strcmp(k, "--helper-missing-dep")) g_opt.helper_missing_dep = v;
        else if (!strcmp(k, "--helper-bad-dep")) g_opt.helper_bad_dep = v;
        else if (!strcmp(k, "--helper-missing-deep")) g_opt.helper_missing_deep = v;
        else if (!strcmp(k, "--proc-self-exe")) g_opt.proc_self_exe = v;
        else if (!strcmp(k, "--linger-helper")) g_opt.linger_helper = v;
        else if (!strcmp(k, "--native")) g_opt.native = v;
        else if (!strcmp(k, "--work-dir")) g_opt.work_dir = v;
        else if (!strcmp(k, "--fake-lib-dir")) g_opt.fake_lib_dir = v;
        else if (!strcmp(k, "--path1")) g_opt.path1 = v;
        else if (!strcmp(k, "--path2")) g_opt.path2 = v;
        else if (!strcmp(k, "--setuid")) g_opt.setuid_path = v;
        else if (!strcmp(k, "--script-x86")) g_opt.script_x86 = v;
        else if (!strcmp(k, "--script-host")) g_opt.script_host = v;
        else if (!strcmp(k, "--script-multi")) g_opt.script_multi = v;
        else if (!strcmp(k, "--script-inner")) g_opt.script_inner = v;
        else if (!strcmp(k, "--script-loop")) g_opt.script_loop = v;
        else if (!strcmp(k, "--script-missing")) g_opt.script_missing = v;
        else if (!strcmp(k, "--path-all-eacces")) g_opt.path_all_eacces = v;
        else if (!strcmp(k, "--libpaths")) g_opt.libpaths = v;
        else if (!strcmp(k, "--case")) g_opt.only_case = v;
    }
    if (!g_opt.guest || !g_opt.helper || !g_opt.work_dir) {
        TEST_FAIL("guest_exec", "missing required arguments");
        return 2;
    }
    int fails = 0;
    fails += run_named("guest_exec.preflight", child_preflight, 0, NULL, NULL);
    fails += run_named("guest_exec.setuid", child_setuid, 0, NULL, NULL);
    fails += run_named("guest_exec.missing_dep", child_missing_dep, 0, NULL, NULL);
    fails += run_named("guest_exec.spawn_missing_dep", child_spawn_missing_dep,
                       0, NULL, NULL);
    fails += run_envp_exact("guest_exec.envp_exact", child_envp_exact);
    fails += run_named("guest_exec.envp_poison_ld", child_env_poison_ld, 0,
                       "argv0=ldpoison", NULL);
    fails += run_named("guest_exec.envp_poison_box64", child_env_poison_box64,
                       0, "argv0=b64poison", NULL);
    fails += run_named("guest_exec.shebang_x86", child_shebang_x86, 0,
                       "argv0=", "WEFT_EXEC_");
    char shebang_arg1[1024];
    snprintf(shebang_arg1, sizeof(shebang_arg1), "arg1=%s",
             g_opt.script_x86 ? g_opt.script_x86 : "");
    fails += run_named("guest_exec.shebang_x86_argv", child_shebang_x86, 0,
                       shebang_arg1, NULL);
    fails += run_named("guest_exec.shebang_loop", child_shebang_loop, 0,
                       NULL, NULL);
    fails += run_named("guest_exec.shebang_missing", child_shebang_missing, 0,
                       NULL, NULL);
    char multi_arg1[256], multi_arg2[1024], multi_arg3[256], multi_arg4[1024];
    snprintf(multi_arg1, sizeof(multi_arg1), "arg1=opt2");
    snprintf(multi_arg2, sizeof(multi_arg2), "arg2=%s",
             g_opt.script_inner ? g_opt.script_inner : "");
    snprintf(multi_arg3, sizeof(multi_arg3), "arg3=opt1");
    snprintf(multi_arg4, sizeof(multi_arg4), "arg4=%s",
             g_opt.script_multi ? g_opt.script_multi : "");
    fails += run_named("guest_exec.shebang_multi", child_shebang_multi, 0,
                       multi_arg1, NULL);
    fails += run_named("guest_exec.shebang_multi_inner", child_shebang_multi, 0,
                       multi_arg2, NULL);
    fails += run_named("guest_exec.shebang_multi_opt1", child_shebang_multi, 0,
                       multi_arg3, NULL);
    fails += run_named("guest_exec.shebang_multi_outer", child_shebang_multi, 0,
                       multi_arg4, NULL);
    fails += run_named("guest_exec.shebang_multi_orig", child_shebang_multi, 0,
                       "arg5=origarg", NULL);
    fails += run_named("guest_exec.guest_exit_42", child_exit_42, 42,
                       "ATEXIT", NULL);
    fails += run_case_rc_ex("guest_exec.guest_exit_42_once", 42, "ATEXIT",
                            NULL, "ATEXIT", child_exit_42);
    fails += run_named("guest_exec.guest__exit_43", child_underscore_exit, 43,
                       NULL, "ATEXIT");
    fails += run_named("guest_exec.load_fail_126", child_load_fail_bad_dep, 126,
                       "failed to load", NULL);
    fails += run_named("guest_exec.load_fail_127",
                       child_load_fail_deep_missing, 127, "No such file", NULL);
    fails += run_named("guest_exec.proc_self_helper", child_proc_self_helper,
                       0, "PROC_SELF_OK", NULL);
    fails += run_named("guest_exec.fd_cloexec", child_fd_cloexec, 0,
                       "FDCHECK open=1 closed=1", NULL);
    fails += run_named("guest_exec.argv_env_ebig", child_ebig, 0, NULL, NULL);
    fails += run_named("guest_exec.execvp_all_eacces", child_all_eacces, 0,
                       NULL, NULL);
    fails += run_named("guest_exec.spawn_bad_dep", child_spawn_bad_dep, 0,
                       NULL, NULL);
    fails += run_named("guest_exec.shebang_host", child_shebang_host, 0,
                       "SHELL_OK", NULL);
    fails += run_named("guest_exec.native", child_native, 0, "NATIVE_OK", NULL);
    fails += run_named("guest_exec.proc_self", child_proc_self, 0, NULL, NULL);
    fails += run_named("guest_exec.path_search", child_path_search, 0,
                       "argv0=myprog", NULL);
    fails += run_named("guest_exec.leading_dash", child_leading_dash, 3,
                       "argv0=argv0-custom", NULL);
    fails += run_named("guest_exec.dep_explicit", child_dep_explicit, 0,
                       "DEP=111", NULL);
    fails += run_named("guest_exec.spawn_success", child_spawn_success, 0,
                       NULL, NULL);
    fails += run_named("guest_exec.helper_missing", child_helper_missing, 0,
                       NULL, NULL);
    fails += test_helper_parent_death();
    return fails == 0 ? 0 : 1;
}
