#ifndef LCB_TEST_SUPPORT_H
#define LCB_TEST_SUPPORT_H

#include <stdio.h>

static int test_failures;

#define EXPECT_TRUE(expression)                                                        \
    do {                                                                               \
        if (!(expression)) {                                                           \
            fprintf(stderr, "%s:%d: EXPECT_TRUE(%s) failed\n", __FILE__, __LINE__,     \
                    #expression);                                                      \
            test_failures++;                                                           \
        }                                                                              \
    } while (0)

#define EXPECT_EQ(expected, actual)                                                    \
    do {                                                                               \
        long long test_expected = (long long)(expected);                               \
        long long test_actual = (long long)(actual);                                   \
        if (test_expected != test_actual) {                                            \
            fprintf(stderr, "%s:%d: expected %lld, got %lld\n", __FILE__, __LINE__,    \
                    test_expected, test_actual);                                       \
            test_failures++;                                                           \
        }                                                                              \
    } while (0)

#define EXPECT_MEMORY_EQ(expected, actual, size)                                       \
    do {                                                                               \
        if (memcmp((expected), (actual), (size)) != 0) {                               \
            fprintf(stderr, "%s:%d: memory differs\n", __FILE__, __LINE__);            \
            test_failures++;                                                           \
        }                                                                              \
    } while (0)

static int test_result(void) {
    if (test_failures == 0) {
        puts("PASS");
        return 0;
    }

    fprintf(stderr, "FAIL: %d assertion(s)\n", test_failures);
    return 1;
}

#endif
