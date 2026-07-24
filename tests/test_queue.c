#define _POSIX_C_SOURCE 200809L

#include "lcb/queue.h"

#include "test_support.h"

#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <time.h>

enum { ITEM_COUNT = 10000 };

typedef struct {
    lcb_queue_t *queue;
    int result;
} producer_context_t;

static void *produce_numbers(void *argument) {
    producer_context_t *context = argument;
    uint32_t value;

    for (value = 0U; value < ITEM_COUNT; value++) {
        context->result = lcb_queue_push(context->queue, &value, LCB_WAIT_FOREVER);
        if (context->result != 0) {
            return NULL;
        }
    }
    return NULL;
}

static int64_t milliseconds_between(const struct timespec *start,
                                    const struct timespec *end) {
    int64_t seconds = (int64_t)end->tv_sec - (int64_t)start->tv_sec;
    int64_t nanoseconds = (int64_t)end->tv_nsec - (int64_t)start->tv_nsec;

    return seconds * 1000 + nanoseconds / 1000000;
}

static void test_fifo_and_bounds(void) {
    lcb_queue_t *queue = NULL;
    uint32_t first = 10U;
    uint32_t second = 20U;
    uint32_t output = 0U;

    EXPECT_EQ(0, lcb_queue_create(2U, sizeof(first), &queue));
    EXPECT_EQ(2U, lcb_queue_capacity(queue));
    EXPECT_EQ(0U, lcb_queue_size(queue));
    EXPECT_EQ(0, lcb_queue_push(queue, &first, 0));
    EXPECT_EQ(0, lcb_queue_push(queue, &second, 0));
    EXPECT_EQ(2U, lcb_queue_size(queue));
    EXPECT_EQ(EAGAIN, lcb_queue_push(queue, &first, 0));
    EXPECT_EQ(0, lcb_queue_pop(queue, &output, 0));
    EXPECT_EQ(first, output);
    EXPECT_EQ(0, lcb_queue_pop(queue, &output, 0));
    EXPECT_EQ(second, output);
    EXPECT_EQ(EAGAIN, lcb_queue_pop(queue, &output, 0));
    lcb_queue_destroy(queue);
}

static void test_threaded_ordering(void) {
    lcb_queue_t *queue = NULL;
    producer_context_t context = {0};
    pthread_t producer;
    uint32_t expected;

    EXPECT_EQ(0, lcb_queue_create(7U, sizeof(uint32_t), &queue));
    context.queue = queue;
    EXPECT_EQ(0, pthread_create(&producer, NULL, produce_numbers, &context));

    for (expected = 0U; expected < ITEM_COUNT; expected++) {
        uint32_t actual = UINT32_MAX;
        EXPECT_EQ(0, lcb_queue_pop(queue, &actual, LCB_WAIT_FOREVER));
        EXPECT_EQ(expected, actual);
    }

    EXPECT_EQ(0, pthread_join(producer, NULL));
    EXPECT_EQ(0, context.result);
    lcb_queue_destroy(queue);
}

static void test_timed_wait(void) {
    lcb_queue_t *queue = NULL;
    uint32_t output = 0U;
    struct timespec start;
    struct timespec end;
    int64_t elapsed;

    EXPECT_EQ(0, lcb_queue_create(1U, sizeof(output), &queue));
    EXPECT_EQ(0, clock_gettime(CLOCK_MONOTONIC, &start));
    EXPECT_EQ(ETIMEDOUT, lcb_queue_pop(queue, &output, 40));
    EXPECT_EQ(0, clock_gettime(CLOCK_MONOTONIC, &end));
    elapsed = milliseconds_between(&start, &end);
    EXPECT_TRUE(elapsed >= 25);
    EXPECT_TRUE(elapsed < 1000);
    lcb_queue_destroy(queue);
}

static void test_close_drains_items_and_wakes_waiters(void) {
    lcb_queue_t *queue = NULL;
    uint32_t input = 42U;
    uint32_t output = 0U;

    EXPECT_EQ(0, lcb_queue_create(2U, sizeof(input), &queue));
    EXPECT_EQ(0, lcb_queue_push(queue, &input, 0));
    EXPECT_EQ(0, lcb_queue_close(queue));
    EXPECT_EQ(ECANCELED, lcb_queue_push(queue, &input, 0));
    EXPECT_EQ(0, lcb_queue_pop(queue, &output, 0));
    EXPECT_EQ(input, output);
    EXPECT_EQ(ECANCELED, lcb_queue_pop(queue, &output, 0));
    EXPECT_EQ(0, lcb_queue_close(queue));
    lcb_queue_destroy(queue);
}

static void test_validation_and_overflow(void) {
    lcb_queue_t *queue = NULL;
    uint8_t item = 0U;

    EXPECT_EQ(EINVAL, lcb_queue_create(0U, 1U, &queue));
    EXPECT_EQ(EINVAL, lcb_queue_create(1U, 0U, &queue));
    EXPECT_EQ(EINVAL, lcb_queue_create(1U, 1U, NULL));
    EXPECT_EQ(EOVERFLOW, lcb_queue_create(SIZE_MAX, 2U, &queue));
    EXPECT_EQ(EINVAL, lcb_queue_push(NULL, &item, 0));
    EXPECT_EQ(EINVAL, lcb_queue_pop(NULL, &item, 0));
    EXPECT_EQ(EINVAL, lcb_queue_close(NULL));
}

int main(void) {
    test_fifo_and_bounds();
    test_threaded_ordering();
    test_timed_wait();
    test_close_drains_items_and_wakes_waiters();
    test_validation_and_overflow();
    return test_result();
}
