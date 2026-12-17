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
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "common.h"

static int dummy_add(int a, int b)
{
    return a + b;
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
        if (pid < 0) {
            TEST_FAIL("dummy.fork_isolation", "fork failed: %s", strerror(errno));
            return 1;
        }
        if (pid == 0) {
            int child_rc;
            ASSERT_EQ(dummy_add(2, 3), expected_result(tamper), "dummy.add");
            child_rc = TEST_SUMMARY("dummy.add");
            fflush(stdout);
            _exit(child_rc);
        }
        if (waitpid(pid, &status, 0) < 0) {
            TEST_FAIL("dummy.fork_isolation", "waitpid failed: %s", strerror(errno));
            return 1;
        }
        if (!WIFEXITED(status)) {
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
