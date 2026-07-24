#include "lcb/safe_size.h"

#include "test_support.h"

#include <stdint.h>

static void test_add(void) {
    size_t result = 99U;

    EXPECT_TRUE(lcb_size_add(20U, 22U, &result));
    EXPECT_EQ(42U, result);
    EXPECT_TRUE(!lcb_size_add(SIZE_MAX, 1U, &result));
    EXPECT_TRUE(!lcb_size_add(1U, 1U, NULL));
}

static void test_multiply(void) {
    size_t result = 99U;

    EXPECT_TRUE(lcb_size_multiply(6U, 7U, &result));
    EXPECT_EQ(42U, result);
    EXPECT_TRUE(lcb_size_multiply(0U, SIZE_MAX, &result));
    EXPECT_EQ(0U, result);
    EXPECT_TRUE(!lcb_size_multiply(SIZE_MAX, 2U, &result));
    EXPECT_TRUE(!lcb_size_multiply(1U, 1U, NULL));
}

static void test_align_up(void) {
    size_t result = 0U;

    EXPECT_TRUE(lcb_size_align_up(4097U, 4096U, &result));
    EXPECT_EQ(8192U, result);
    EXPECT_TRUE(lcb_size_align_up(8192U, 4096U, &result));
    EXPECT_EQ(8192U, result);
    EXPECT_TRUE(!lcb_size_align_up(1U, 0U, &result));
    EXPECT_TRUE(!lcb_size_align_up(1U, 3U, &result));
    EXPECT_TRUE(!lcb_size_align_up(SIZE_MAX, 4096U, &result));
    EXPECT_TRUE(!lcb_size_align_up(1U, 1U, NULL));
}

int main(void) {
    test_add();
    test_multiply();
    test_align_up();
    return test_result();
}
