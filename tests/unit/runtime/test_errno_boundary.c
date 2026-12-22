/*
 * Direct unit tests for the per-thread host <-> guest errno frame stacks.
 */
#include <errno.h>
#include <stdio.h>

#include "runtime/weft_runtime.h"

static int failures;

#define CHECK(cond)                                                            \
    do {                                                                       \
        if (!(cond)) {                                                         \
            failures++;                                                        \
            fprintf(stderr, "test_errno_boundary:%d: CHECK failed: %s\n",      \
                    __LINE__, #cond);                                          \
        }                                                                      \
    } while (0)

static void test_basic_and_nested(void)
{
    errno = EDOM;
    int s1 = weft_errno_host_enter();
    CHECK(s1 == 1);
    errno = 1234;
    int c1 = weft_errno_callback_enter();
    CHECK(c1 == 1);
    CHECK(errno == EDOM);
    errno = 777;
    int s2 = weft_errno_host_enter();
    CHECK(s2 == 1);
    CHECK(errno == 1234);
    errno = 5678;
    int c2 = weft_errno_callback_enter();
    CHECK(c2 == 1);
    CHECK(errno == 777);
    errno = 5688;
    weft_errno_callback_leave();
    CHECK(errno == 5678);
    weft_errno_host_leave(s2);
    CHECK(errno == 777);
    weft_errno_callback_leave();
    CHECK(errno == 1234);
    weft_errno_host_leave(s1);
    CHECK(errno == EDOM);
}

static void test_callback_from_host_edge(void)
{
    errno = 600;
    int s1 = weft_errno_host_enter();
    CHECK(s1 == 1);
    errno = 610;
    weft_errno_host_leave(s1);
    CHECK(errno == 600);

    /* Enter a callback while in host context (prev_in_guest == 0). */
    errno = 900;
    int c1 = weft_errno_callback_enter();
    CHECK(c1 == 1);
    int s2 = weft_errno_host_enter();
    CHECK(s2 == 1);
    CHECK(errno == 900);
    errno = 999;
    weft_errno_host_leave(s2);
    weft_errno_callback_leave();
    CHECK(errno == 900);
    /* tls_guest_errno must also be restored to 900, not left at 999. */
    int s3 = weft_errno_host_enter();
    CHECK(s3 == 1);
    CHECK(errno == 900);
    weft_errno_host_leave(s3);
    CHECK(errno == 900);
}

int main(void)
{
    test_basic_and_nested();
    test_callback_from_host_edge();
    if (failures) {
        fprintf(stderr, "[FAIL] unit.runtime.errno_boundary: failures=%d\n",
                failures);
        return 1;
    }
    printf("[PASS] unit.runtime.errno_boundary\n");
    return 0;
}
