/*
 * Dummy host-side test for the Weft initial test harness.
 *
 * It does not depend on libweft. It verifies:
 *   - simple assertions using common.h
 *   - fork() isolation and child exit-status checking
 *   - [PASS]/[FAIL] output and return-code convention
 *
 * Modes:
 *   --tamper     intentionally corrupt the expected value so the test fails
 *   --no-fork    run the assertion directly in the parent (debugging)
 * Environment:
 *   EXPECT_OVERRIDE  if set to a value, overrides the expected result
 *                    (e.g. EXPECT_OVERRIDE=6 triggers a deliberate failure)
 *   WEFT_NO_FORK=1   same as --no-fork
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include <errno.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "common.h"

static int dummy_add(int a, int b)
{
    return a + b;
}

static int dummy_timeout_ms(void)
{
    const char *env = getenv("WEFT_CASE_TIMEOUT");
    if (env != NULL && env[0] != '\0') {
        char *end = NULL;
        long sec = strtol(env, &end, 10);
        if (end != NULL && *end == '\0' && sec > 0 && sec <= 120)
            return (int)(sec * 1000);
    }
    return 10000;
}

static int expected_result(int tamper)
{
    const char *env = getenv("EXPECT_OVERRIDE");
    if (env != NULL && env[0] != '\0') {
        return atoi(env);
    }
    return tamper ? 6 : 5;
}

int main(int argc, char **argv)
{
    int tamper = 0;
    int no_fork = 0;
    int i;

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--tamper") == 0) {
            tamper = 1;
        } else if (strcmp(argv[i], "--no-fork") == 0) {
            no_fork = 1;
        }
    }

    {
        const char *env = getenv("WEFT_NO_FORK");
        if (env != NULL && env[0] != '\0' && strcmp(env, "0") != 0) {
            no_fork = 1;
        }
    }

    if (no_fork) {
        ASSERT_EQ(dummy_add(2, 3), expected_result(tamper), "dummy.add");
        return TEST_SUMMARY("dummy.add");
    }

    {
        pid_t pid = fork();
        int status = 0;
        int timeout_ms = dummy_timeout_ms();
        int waited = 0;
        int timed_out = 0;
        if (pid < 0) {
            TEST_FAIL("dummy.fork_isolation", "fork failed: %s", strerror(errno));
            return 1;
        }
        if (pid == 0) {
            int child_rc;
            (void)setpgid(0, 0);
            ASSERT_EQ(dummy_add(2, 3), expected_result(tamper), "dummy.add");
            child_rc = TEST_SUMMARY("dummy.add");
            fflush(stdout);
            _exit(child_rc);
        }
        (void)setpgid(pid, pid);
        for (;;) {
            pid_t got = waitpid(pid, &status, WNOHANG);
            if (got == pid)
                break;
            if (got < 0) {
                if (errno == EINTR)
                    continue;
                TEST_FAIL("dummy.fork_isolation", "waitpid failed: %s",
                          strerror(errno));
                return 1;
            }
            if (waited >= timeout_ms) {
                timed_out = 1;
                break;
            }
            {
                struct timespec ts = {0, 10 * 1000 * 1000};
                nanosleep(&ts, NULL);
            }
            waited += 10;
        }
        if (timed_out) {
            (void)kill(-pid, SIGKILL);
            (void)kill(pid, SIGKILL);
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
                ;
            (void)kill(-pid, SIGKILL);
            TEST_FAIL("dummy.fork_isolation",
                      "child timed out after %dms (process group killed)",
                      timeout_ms);
            return 1;
        }
        if (!WIFEXITED(status)) {
            if (WIFSIGNALED(status))
                (void)kill(-pid, SIGKILL);
            TEST_FAIL("dummy.fork_isolation", "child did not exit normally (status=0x%x)", status);
            return 1;
        }
        if (WEXITSTATUS(status) != 0) {
            TEST_FAIL("dummy.fork_isolation", "child exited with code %d", WEXITSTATUS(status));
            return 1;
        }
        TEST_PASS("dummy.fork_isolation");
        return 0;
    }
}
