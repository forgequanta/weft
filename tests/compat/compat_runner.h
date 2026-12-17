#ifndef WEFT_COMPAT_RUNNER_H
#define WEFT_COMPAT_RUNNER_H

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

static const char *g_case_name = "compat";

#define CHECK(cond, ...)                                                   \
    do {                                                                   \
        if (!(cond)) {                                                     \
            printf("[FAIL] %s: ", g_case_name);                            \
            printf(__VA_ARGS__);                                           \
            printf("\n");                                                  \
            fflush(stdout);                                                \
            return 1;                                                      \
        }                                                                  \
    } while (0)

typedef int (*compat_case_fn)(void);

static int compat_run_case(const char *name, compat_case_fn fn, int no_fork)
{
    if (no_fork) {
        int rc;
        g_case_name = name;
        rc = fn();
        if (rc == 0) {
            printf("[PASS] %s\n", name);
            fflush(stdout);
        }
        return rc;
    }
    fflush(stdout);
    fflush(stderr);
    {
        pid_t pid = fork();
        int st = 0;
        if (pid < 0) {
            printf("[FAIL] %s: fork failed: %s\n", name, strerror(errno));
            fflush(stdout);
            return 1;
        }
        if (pid == 0) {
            int rc;
            g_case_name = name;
            rc = fn();
            fflush(stdout);
            fflush(stderr);
            _exit(rc ? 1 : 0);
        }
        while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {
        }
        if (WIFEXITED(st) && WEXITSTATUS(st) == 0) {
            printf("[PASS] %s\n", name);
            fflush(stdout);
            return 0;
        }
        if (WIFSIGNALED(st))
            printf("[FAIL] %s: child killed by signal %d\n", name,
                   WTERMSIG(st));
        else
            printf("[FAIL] %s: child exited %d\n", name,
                   WIFEXITED(st) ? WEXITSTATUS(st) : -1);
        fflush(stdout);
        return 1;
    }
}

#endif
