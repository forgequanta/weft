#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "weft_engine.h"

extern char **environ;

static int read_status(int fd, int32_t *status, int32_t *err)
{
    struct {
        int32_t status;
        int32_t err;
    } st;
    size_t got = 0;
    while (got < sizeof(st)) {
        ssize_t n = read(fd, (char *)&st + got, sizeof(st) - got);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return -1;
        got += (size_t)n;
    }
    if (status)
        *status = st.status;
    if (err)
        *err = st.err;
    return 0;
}

static void fill_cfg(weft_engine_config *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->struct_size = sizeof(*cfg);
    cfg->abi_version = WEFT_ABI_VERSION;
    cfg->dynarec = 0;
    cfg->trace = 0;
    cfg->exit_policy = WEFT_EXIT_LINUX;
    cfg->host_dispatch_signal = 1;
    cfg->guest_stack_size = 256u * 1024u;
}

static int call_exec(const char *target, const void *auxv, int32_t *st_out,
                     int32_t *err_out)
{
    weft_engine_config cfg;
    fill_cfg(&cfg);
    int sp[2];
    if (pipe(sp) != 0)
        return -999;
    char *const argv[] = {(char *)"weft-exec", (char *)target, NULL};
    char **envp = environ;
    int rc = weft_engine_exec_main(&cfg, "guest0", 2,
                                   (const char *const *)argv, envp, sp[1],
                                   auxv);
    close(sp[1]);
    if (rc < 0 && st_out && err_out) {
        if (read_status(sp[0], st_out, err_out) != 0) {
            *st_out = -1;
            *err_out = EPROTO;
        }
        close(sp[0]);
        return rc;
    }
    close(sp[0]);
    return rc;
}

static int test_invalid_cfg_rolls_back(const void *auxv)
{
    char path[] = "/tmp/weft-badelf-XXXXXX";
    int fd = mkstemp(path);
    if (fd < 0)
        return 10;
    if (write(fd, "not an elf\n", 11) != 11) {
        close(fd);
        unlink(path);
        return 11;
    }
    close(fd);
    chmod(path, 0755);
    int32_t st = 0, err = 0;
    int rc1 = call_exec(path, auxv, &st, &err);
    unlink(path);
    if (rc1 >= 0 || st >= 0 || err == 0)
        return 12;
    /* State must be rolled back so a retry is not rejected as BUSY. */
    int32_t st2 = 0, err2 = 0;
    int rc2 = call_exec("/nonexistent/weft-exec-retry", auxv, &st2, &err2);
    if (rc2 == WEFT_ERR_BUSY || rc2 >= 0 || st2 >= 0)
        return 13;

    /* Unsupported config fields fail closed before touching global state. */
    weft_engine_config cfg;
    fill_cfg(&cfg);
    cfg.library_policy = (weft_engine_library_policy_fn)(void *)1;
    int sp[2];
    if (pipe(sp) != 0)
        return 14;
    char *const argv[] = {(char *)"weft-exec", (char *)"/nonexistent/x", NULL};
    int rc3 = weft_engine_exec_main(&cfg, "g", 2,
                                    (const char *const *)argv, environ, sp[1],
                                    auxv);
    close(sp[1]);
    int32_t st3 = 0, err3 = 0;
    if (read_status(sp[0], &st3, &err3) != 0)
        return 15;
    close(sp[0]);
    if (rc3 != WEFT_ERR_INVALID || st3 >= 0 || err3 != ENOTSUP)
        return 16;
    return 0;
}

struct blocking_arg {
    const char *target;
    const void *auxv;
    int status_fd;
};

static void *blocking_guest_thread(void *opaque)
{
    struct blocking_arg *a = (struct blocking_arg *)opaque;
    weft_engine_config cfg;
    fill_cfg(&cfg);
    char *const argv[] = {(char *)"weft-exec", (char *)a->target, NULL};
    (void)weft_engine_exec_main(&cfg, "loop0", 2,
                                (const char *const *)argv, environ,
                                a->status_fd, a->auxv);
    return NULL;
}

static int test_double_init(const char *loop_target, const void *auxv)
{
    int sp[2];
    if (pipe(sp) != 0)
        return 20;
    struct blocking_arg arg = {loop_target, auxv, sp[1]};
    pthread_t th;
    if (pthread_create(&th, NULL, blocking_guest_thread, &arg) != 0)
        return 21;
    int32_t st = 0, err = 0;
    int got = read_status(sp[0], &st, &err);
    close(sp[0]);
    close(sp[1]);
    if (got != 0 || st != 0)
        return 22;
    /* While the first entry is running in guest, a second call must be
     * rejected atomically as BUSY. */
    int32_t st2 = 0, err2 = 0;
    int rc2 = call_exec("/nonexistent/weft-exec-second", auxv, &st2, &err2);
    if (rc2 != WEFT_ERR_BUSY || st2 >= 0 || err2 != EBUSY)
        return 23;
    /* Do not join the looping guest thread; the forked probe process exits
     * immediately after this returns and tears it down. */
    return 0;
}

int main(int argc, char **argv)
{
    const char *loop_target = NULL;
    for (int i = 1; i + 1 < argc; i += 2) {
        if (strcmp(argv[i], "--loop") == 0)
            loop_target = argv[i + 1];
    }
    char **real_env = environ;
    while (real_env && *real_env)
        ++real_env;
    const void *auxv = real_env ? (const void *)(real_env + 1) : NULL;

    pid_t pid = fork();
    if (pid == 0) {
        int rc = test_invalid_cfg_rolls_back(auxv);
        _exit(rc == 0 ? 0 : (rc < 100 ? rc : 99));
    }
    int st = 0;
    waitpid(pid, &st, 0);
    if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
        fprintf(stderr, "[FAIL] guest_exec.exec_main_invalid_cfg_rolls_back status=%d\n", st);
        return 1;
    }
    printf("[PASS] guest_exec.exec_main_invalid_cfg_rolls_back\n");
    fflush(stdout);

    if (loop_target && *loop_target) {
        pid = fork();
        if (pid == 0) {
            int rc = test_double_init(loop_target, auxv);
            _exit(rc == 0 ? 0 : (rc < 100 ? rc : 99));
        }
        st = 0;
        waitpid(pid, &st, 0);
        if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
            fprintf(stderr, "[FAIL] guest_exec.exec_main_double_init_rejected status=%d\n", st);
            return 1;
        }
        printf("[PASS] guest_exec.exec_main_double_init_rejected\n");
        fflush(stdout);
    }
    return 0;
}
