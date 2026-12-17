#ifndef WEFT_TEST_COMMON_H
#define WEFT_TEST_COMMON_H

/*
 * Lightweight host-side test helpers for Weft initial suites.
 *
 * Output convention:
 *   [PASS] <name>   -- test or assertion group passed
 *   [FAIL] <name>: <detail>
 * Return code convention:
 *   0  -- all assertions passed
 *   1  -- at least one assertion failed
 *
 * A test program typically ends with `return TEST_SUMMARY("case_name");`.
 */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int weft_test_failures = 0;

#define TEST_PASS(name)                                    \
    do {                                                   \
        printf("[PASS] %s\n", (name));                     \
        fflush(stdout);                                    \
    } while (0)

#define TEST_FAIL(name, ...)                               \
    do {                                                   \
        printf("[FAIL] %s", (name));                       \
        printf(": ");                                      \
        printf(__VA_ARGS__);                               \
        printf("\n");                                      \
        fflush(stdout);                                    \
        weft_test_failures++;                              \
    } while (0)

#define ASSERT_TRUE(cond, name)                            \
    do {                                                   \
        if (!(cond)) {                                     \
            TEST_FAIL(name, "assertion failed: %s", #cond);\
        }                                                  \
    } while (0)

#define ASSERT_FALSE(cond, name) ASSERT_TRUE(!(cond), name)

#define ASSERT_EQ(actual, expected, name)                  \
    do {                                                   \
        long long _weft_a = (long long)(actual);           \
        long long _weft_e = (long long)(expected);         \
        if (_weft_a != _weft_e) {                          \
            TEST_FAIL(name, "ASSERT_EQ(%s, %s): got %lld, expected %lld", \
                      #actual, #expected, _weft_a, _weft_e);           \
        }                                                  \
    } while (0)

#define ASSERT_NE(actual, unexpected, name)                \
    do {                                                   \
        long long _weft_a = (long long)(actual);           \
        long long _weft_e = (long long)(unexpected);       \
        if (_weft_a == _weft_e) {                          \
            TEST_FAIL(name, "ASSERT_NE(%s, %s): both %lld", \
                      #actual, #unexpected, _weft_a);      \
        }                                                  \
    } while (0)

#define ASSERT_STREQ(actual, expected, name)               \
    do {                                                   \
        const char *_weft_a = (actual);                    \
        const char *_weft_e = (expected);                  \
        if (_weft_a == NULL || _weft_e == NULL ||          \
            strcmp(_weft_a, _weft_e) != 0) {               \
            TEST_FAIL(name, "ASSERT_STREQ(%s, %s): got \"%s\", expected \"%s\"", \
                      #actual, #expected,                      \
                      _weft_a ? _weft_a : "(null)",            \
                      _weft_e ? _weft_e : "(null)");           \
        }                                                  \
    } while (0)

#define ASSERT_NOT_NULL(ptr, name)                         \
    do {                                                   \
        if ((ptr) == NULL) {                               \
            TEST_FAIL(name, "expected non-NULL: %s", #ptr);\
        }                                                  \
    } while (0)

#define ASSERT_NULL(ptr, name)                             \
    do {                                                   \
        if ((ptr) != NULL) {                               \
            TEST_FAIL(name, "expected NULL: %s", #ptr);    \
        }                                                  \
    } while (0)

/* Print [PASS] name and return 0 if no failures; otherwise return 1. */
#define TEST_SUMMARY(name)                                 \
    (weft_test_failures == 0                               \
         ? (printf("[PASS] %s\n", (name)), fflush(stdout), 0) \
         : 1)

#endif /* WEFT_TEST_COMMON_H */
