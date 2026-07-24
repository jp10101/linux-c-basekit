#define _POSIX_C_SOURCE 200809L

#include "lcb/ring_buffer.h"

#include "test_support.h"

#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

enum { CONCURRENT_RECORD_COUNT = 5000 };

typedef struct {
    uint32_t sequence;
    uint32_t inverse;
} test_record_t;

typedef struct {
    lcb_ring_buffer_t *ring_buffer;
    int result;
} thread_context_t;

typedef struct {
    lcb_ring_buffer_t *ring_buffer;
    bool commit_operation;
    int result;
} ownership_context_t;

typedef struct {
    lcb_ring_buffer_t *ring_buffer;
    int result;
    size_t data_size;
} waiting_consumer_context_t;

static int64_t milliseconds_between(const struct timespec *start,
                                    const struct timespec *end) {
    int64_t seconds = (int64_t)end->tv_sec - (int64_t)start->tv_sec;
    int64_t nanoseconds = (int64_t)end->tv_nsec - (int64_t)start->tv_nsec;

    return seconds * 1000 + nanoseconds / 1000000;
}

static lcb_ring_buffer_t *create_page_sized_buffer(void) {
    lcb_ring_buffer_t *ring_buffer = NULL;
    long page_size = sysconf(_SC_PAGESIZE);

    EXPECT_TRUE(page_size > 0);
    EXPECT_EQ(0, lcb_ring_buffer_create((size_t)page_size, &ring_buffer));
    return ring_buffer;
}

static void test_create_and_validation(void) {
    lcb_ring_buffer_t *ring_buffer = NULL;
    lcb_ring_buffer_stats_t stats = {0};
    long page_size = sysconf(_SC_PAGESIZE);

    EXPECT_EQ(EINVAL, lcb_ring_buffer_create(0U, &ring_buffer));
    EXPECT_EQ(EINVAL, lcb_ring_buffer_create(1U, NULL));
    EXPECT_EQ(EOVERFLOW, lcb_ring_buffer_create(SIZE_MAX, &ring_buffer));
    EXPECT_EQ(0, lcb_ring_buffer_create(17U, &ring_buffer));
    EXPECT_EQ(0, lcb_ring_buffer_get_stats(ring_buffer, &stats));
    EXPECT_TRUE(page_size > 0);
    EXPECT_TRUE(stats.capacity >= 17U);
    EXPECT_EQ(0U, stats.capacity % (size_t)page_size);
    EXPECT_TRUE(stats.max_payload_size < stats.capacity);
    EXPECT_EQ(stats.capacity, stats.free_size);
    EXPECT_EQ(0U, stats.occupied_size);
    EXPECT_EQ(0U, stats.payload_size);
    EXPECT_EQ(0U, stats.record_count);
    EXPECT_TRUE(!stats.closed);
    EXPECT_EQ(EINVAL, lcb_ring_buffer_get_stats(NULL, &stats));
    EXPECT_EQ(EINVAL, lcb_ring_buffer_get_stats(ring_buffer, NULL));
    EXPECT_EQ(0, lcb_ring_buffer_destroy(ring_buffer));
    EXPECT_EQ(EINVAL, lcb_ring_buffer_destroy(NULL));
}

static void test_reserve_commit_acquire_release(void) {
    lcb_ring_buffer_t *ring_buffer = create_page_sized_buffer();
    lcb_ring_buffer_write_span_t write_span = {0};
    lcb_ring_buffer_read_span_t read_span = {0};
    lcb_ring_buffer_stats_t stats = {0};
    uint8_t expected[73];
    size_t index;

    for (index = 0U; index < sizeof(expected); index++) {
        expected[index] = (uint8_t)(index ^ 0x5aU);
    }

    EXPECT_EQ(0, lcb_ring_buffer_reserve(ring_buffer, 100U, 0, &write_span));
    EXPECT_TRUE(write_span.data != NULL);
    EXPECT_EQ(100U, write_span.reserved_size);
    EXPECT_EQ(0, lcb_ring_buffer_get_stats(ring_buffer, &stats));
    EXPECT_TRUE(stats.producer_reserved);
    memcpy(write_span.data, expected, sizeof(expected));
    EXPECT_EQ(0, lcb_ring_buffer_commit(ring_buffer, sizeof(expected)));

    EXPECT_EQ(0, lcb_ring_buffer_get_stats(ring_buffer, &stats));
    EXPECT_TRUE(!stats.producer_reserved);
    EXPECT_EQ(1U, stats.record_count);
    EXPECT_EQ(sizeof(expected), stats.payload_size);
    EXPECT_TRUE(stats.occupied_size >= sizeof(expected));
    EXPECT_EQ(stats.occupied_size, stats.high_watermark);

    EXPECT_EQ(0, lcb_ring_buffer_acquire(ring_buffer, 0, &read_span));
    EXPECT_TRUE(read_span.data != NULL);
    EXPECT_EQ(sizeof(expected), read_span.data_size);
    EXPECT_MEMORY_EQ(expected, read_span.data, sizeof(expected));
    EXPECT_EQ(0, lcb_ring_buffer_get_stats(ring_buffer, &stats));
    EXPECT_TRUE(stats.consumer_acquired);
    EXPECT_EQ(0, lcb_ring_buffer_release(ring_buffer));

    EXPECT_EQ(0, lcb_ring_buffer_get_stats(ring_buffer, &stats));
    EXPECT_EQ(0U, stats.record_count);
    EXPECT_EQ(0U, stats.payload_size);
    EXPECT_EQ(0U, stats.occupied_size);
    EXPECT_EQ(stats.capacity, stats.free_size);
    EXPECT_EQ(0, lcb_ring_buffer_destroy(ring_buffer));
}

static void test_wrap_is_exposed_as_contiguous_memory(void) {
    lcb_ring_buffer_t *ring_buffer = create_page_sized_buffer();
    lcb_ring_buffer_stats_t stats = {0};
    lcb_ring_buffer_write_span_t write_span = {0};
    lcb_ring_buffer_read_span_t read_span = {0};
    size_t first_size;
    size_t second_size = 256U;
    uint8_t expected[256];
    size_t index;

    EXPECT_EQ(0, lcb_ring_buffer_get_stats(ring_buffer, &stats));
    first_size = stats.max_payload_size - 128U;
    EXPECT_EQ(0, lcb_ring_buffer_reserve(ring_buffer, first_size, 0, &write_span));
    memset(write_span.data, 0x11, first_size);
    EXPECT_EQ(0, lcb_ring_buffer_commit(ring_buffer, first_size));
    EXPECT_EQ(0, lcb_ring_buffer_acquire(ring_buffer, 0, &read_span));
    EXPECT_EQ(0, lcb_ring_buffer_release(ring_buffer));

    for (index = 0U; index < second_size; index++) {
        expected[index] = (uint8_t)index;
    }
    EXPECT_EQ(0, lcb_ring_buffer_reserve(ring_buffer, second_size, 0, &write_span));
    memcpy(write_span.data, expected, second_size);
    EXPECT_EQ(0, lcb_ring_buffer_commit(ring_buffer, second_size));
    EXPECT_EQ(0, lcb_ring_buffer_acquire(ring_buffer, 0, &read_span));
    EXPECT_EQ(second_size, read_span.data_size);
    EXPECT_MEMORY_EQ(expected, read_span.data, second_size);
    EXPECT_EQ(0, lcb_ring_buffer_release(ring_buffer));
    EXPECT_EQ(0, lcb_ring_buffer_destroy(ring_buffer));
}

static void test_backpressure_cancel_and_smaller_commit(void) {
    lcb_ring_buffer_t *ring_buffer = create_page_sized_buffer();
    lcb_ring_buffer_stats_t stats = {0};
    lcb_ring_buffer_write_span_t write_span = {0};
    lcb_ring_buffer_read_span_t read_span = {0};

    EXPECT_EQ(0, lcb_ring_buffer_get_stats(ring_buffer, &stats));
    EXPECT_EQ(0, lcb_ring_buffer_reserve(ring_buffer, stats.max_payload_size, 0,
                                         &write_span));
    EXPECT_EQ(0, lcb_ring_buffer_commit(ring_buffer, stats.max_payload_size));
    EXPECT_EQ(EAGAIN, lcb_ring_buffer_reserve(ring_buffer, 0U, 0, &write_span));
    EXPECT_TRUE(write_span.data == NULL);
    EXPECT_EQ(0U, write_span.reserved_size);

    EXPECT_EQ(0, lcb_ring_buffer_acquire(ring_buffer, 0, &read_span));
    EXPECT_EQ(EAGAIN, lcb_ring_buffer_reserve(ring_buffer, 0U, 0, &write_span));
    EXPECT_EQ(0, lcb_ring_buffer_release(ring_buffer));

    EXPECT_EQ(0, lcb_ring_buffer_reserve(ring_buffer, 100U, 0, &write_span));
    EXPECT_EQ(0, lcb_ring_buffer_cancel(ring_buffer));
    EXPECT_EQ(EPERM, lcb_ring_buffer_commit(ring_buffer, 0U));

    EXPECT_EQ(0, lcb_ring_buffer_reserve(ring_buffer, 100U, 0, &write_span));
    EXPECT_EQ(0, lcb_ring_buffer_commit(ring_buffer, 1U));
    EXPECT_EQ(0, lcb_ring_buffer_acquire(ring_buffer, 0, &read_span));
    EXPECT_EQ(1U, read_span.data_size);
    EXPECT_EQ(0, lcb_ring_buffer_release(ring_buffer));
    EXPECT_EQ(0, lcb_ring_buffer_destroy(ring_buffer));
}

static void test_zero_length_record(void) {
    lcb_ring_buffer_t *ring_buffer = create_page_sized_buffer();
    lcb_ring_buffer_write_span_t write_span = {0};
    lcb_ring_buffer_read_span_t read_span = {0};

    EXPECT_EQ(0, lcb_ring_buffer_reserve(ring_buffer, 0U, 0, &write_span));
    EXPECT_TRUE(write_span.data != NULL);
    EXPECT_EQ(0U, write_span.reserved_size);
    EXPECT_EQ(0, lcb_ring_buffer_commit(ring_buffer, 0U));
    EXPECT_EQ(0, lcb_ring_buffer_acquire(ring_buffer, 0, &read_span));
    EXPECT_TRUE(read_span.data != NULL);
    EXPECT_EQ(0U, read_span.data_size);
    EXPECT_EQ(0, lcb_ring_buffer_release(ring_buffer));
    EXPECT_EQ(0, lcb_ring_buffer_destroy(ring_buffer));
}

static void test_close_drain_and_reset(void) {
    lcb_ring_buffer_t *ring_buffer = create_page_sized_buffer();
    lcb_ring_buffer_write_span_t write_span = {0};
    lcb_ring_buffer_read_span_t read_span = {0};
    lcb_ring_buffer_stats_t stats = {0};

    EXPECT_EQ(0, lcb_ring_buffer_reserve(ring_buffer, 8U, 0, &write_span));
    EXPECT_EQ(0, lcb_ring_buffer_commit(ring_buffer, 8U));
    EXPECT_EQ(0, lcb_ring_buffer_close(ring_buffer));
    EXPECT_EQ(0, lcb_ring_buffer_close(ring_buffer));
    EXPECT_EQ(ECANCELED, lcb_ring_buffer_reserve(ring_buffer, 1U, 0, &write_span));
    EXPECT_EQ(0, lcb_ring_buffer_acquire(ring_buffer, 0, &read_span));
    EXPECT_EQ(8U, read_span.data_size);
    EXPECT_EQ(0, lcb_ring_buffer_release(ring_buffer));
    EXPECT_EQ(ECANCELED, lcb_ring_buffer_acquire(ring_buffer, 0, &read_span));

    EXPECT_EQ(0, lcb_ring_buffer_reset(ring_buffer));
    EXPECT_EQ(0, lcb_ring_buffer_get_stats(ring_buffer, &stats));
    EXPECT_TRUE(!stats.closed);
    EXPECT_EQ(0U, stats.high_watermark);
    EXPECT_EQ(0, lcb_ring_buffer_reserve(ring_buffer, 1U, 0, &write_span));
    EXPECT_EQ(0, lcb_ring_buffer_cancel(ring_buffer));
    EXPECT_EQ(0, lcb_ring_buffer_destroy(ring_buffer));
}

static bool wait_for_waiting_consumers(lcb_ring_buffer_t *ring_buffer,
                                       size_t expected_count) {
    struct timespec delay = {.tv_nsec = 1000000L};
    unsigned int attempt;

    for (attempt = 0U; attempt < 1000U; attempt++) {
        lcb_ring_buffer_stats_t stats = {0};

        EXPECT_EQ(0, lcb_ring_buffer_get_stats(ring_buffer, &stats));
        if (stats.waiting_consumers == expected_count) {
            return true;
        }
        (void)nanosleep(&delay, NULL);
    }
    return false;
}

static void *consume_one_record(void *argument) {
    waiting_consumer_context_t *context = argument;
    lcb_ring_buffer_read_span_t span = {0};

    context->result =
        lcb_ring_buffer_acquire(context->ring_buffer, LCB_WAIT_FOREVER, &span);
    if (context->result == 0) {
        context->data_size = span.data_size;
        context->result = lcb_ring_buffer_release(context->ring_buffer);
    }
    return NULL;
}

static void test_close_waits_for_an_active_producer(void) {
    lcb_ring_buffer_t *ring_buffer = create_page_sized_buffer();
    lcb_ring_buffer_write_span_t write_span = {0};
    waiting_consumer_context_t context = {.ring_buffer = ring_buffer};
    pthread_t consumer;

    EXPECT_EQ(0, lcb_ring_buffer_reserve(ring_buffer, 8U, 0, &write_span));
    EXPECT_EQ(0, pthread_create(&consumer, NULL, consume_one_record, &context));
    EXPECT_TRUE(wait_for_waiting_consumers(ring_buffer, 1U));
    EXPECT_EQ(0, lcb_ring_buffer_close(ring_buffer));
    EXPECT_TRUE(wait_for_waiting_consumers(ring_buffer, 1U));
    EXPECT_EQ(0, lcb_ring_buffer_commit(ring_buffer, 8U));
    EXPECT_EQ(0, pthread_join(consumer, NULL));
    EXPECT_EQ(0, context.result);
    EXPECT_EQ(8U, context.data_size);
    EXPECT_EQ(0, lcb_ring_buffer_destroy(ring_buffer));

    ring_buffer = create_page_sized_buffer();
    context.ring_buffer = ring_buffer;
    context.result = 0;
    context.data_size = 0U;
    EXPECT_EQ(0, lcb_ring_buffer_reserve(ring_buffer, 8U, 0, &write_span));
    EXPECT_EQ(0, pthread_create(&consumer, NULL, consume_one_record, &context));
    EXPECT_TRUE(wait_for_waiting_consumers(ring_buffer, 1U));
    EXPECT_EQ(0, lcb_ring_buffer_close(ring_buffer));
    EXPECT_EQ(0, lcb_ring_buffer_cancel(ring_buffer));
    EXPECT_EQ(0, pthread_join(consumer, NULL));
    EXPECT_EQ(ECANCELED, context.result);
    EXPECT_EQ(0, lcb_ring_buffer_destroy(ring_buffer));
}

static void test_timed_waits(void) {
    lcb_ring_buffer_t *ring_buffer = create_page_sized_buffer();
    lcb_ring_buffer_stats_t stats = {0};
    lcb_ring_buffer_write_span_t write_span = {0};
    lcb_ring_buffer_read_span_t read_span = {0};
    struct timespec start;
    struct timespec end;
    int64_t elapsed;

    EXPECT_EQ(0, clock_gettime(CLOCK_MONOTONIC, &start));
    EXPECT_EQ(ETIMEDOUT, lcb_ring_buffer_acquire(ring_buffer, 40, &read_span));
    EXPECT_EQ(0, clock_gettime(CLOCK_MONOTONIC, &end));
    elapsed = milliseconds_between(&start, &end);
    EXPECT_TRUE(elapsed >= 25);
    EXPECT_TRUE(elapsed < 1000);

    EXPECT_EQ(0, lcb_ring_buffer_get_stats(ring_buffer, &stats));
    EXPECT_EQ(0, lcb_ring_buffer_reserve(ring_buffer, stats.max_payload_size, 0,
                                         &write_span));
    EXPECT_EQ(0, lcb_ring_buffer_commit(ring_buffer, stats.max_payload_size));
    EXPECT_EQ(ETIMEDOUT, lcb_ring_buffer_reserve(ring_buffer, 0U, 40, &write_span));
    EXPECT_EQ(0, lcb_ring_buffer_acquire(ring_buffer, 0, &read_span));
    EXPECT_EQ(0, lcb_ring_buffer_release(ring_buffer));
    EXPECT_EQ(0, lcb_ring_buffer_destroy(ring_buffer));
}

static void *produce_records(void *argument) {
    thread_context_t *context = argument;
    uint32_t sequence;

    for (sequence = 0U; sequence < CONCURRENT_RECORD_COUNT; sequence++) {
        lcb_ring_buffer_write_span_t span = {0};
        test_record_t record = {
            .sequence = sequence,
            .inverse = ~sequence,
        };

        context->result = lcb_ring_buffer_reserve(context->ring_buffer, sizeof(record),
                                                  LCB_WAIT_FOREVER, &span);
        if (context->result != 0) {
            return NULL;
        }
        memcpy(span.data, &record, sizeof(record));
        context->result = lcb_ring_buffer_commit(context->ring_buffer, sizeof(record));
        if (context->result != 0) {
            return NULL;
        }
    }
    return NULL;
}

static void test_concurrent_ordering(void) {
    lcb_ring_buffer_t *ring_buffer = create_page_sized_buffer();
    thread_context_t context = {.ring_buffer = ring_buffer};
    pthread_t producer;
    uint32_t expected_sequence;

    EXPECT_EQ(0, pthread_create(&producer, NULL, produce_records, &context));
    for (expected_sequence = 0U; expected_sequence < CONCURRENT_RECORD_COUNT;
         expected_sequence++) {
        lcb_ring_buffer_read_span_t span = {0};
        test_record_t record;

        EXPECT_EQ(0, lcb_ring_buffer_acquire(ring_buffer, LCB_WAIT_FOREVER, &span));
        EXPECT_EQ(sizeof(record), span.data_size);
        memcpy(&record, span.data, sizeof(record));
        EXPECT_EQ(expected_sequence, record.sequence);
        EXPECT_EQ(~expected_sequence, record.inverse);
        EXPECT_EQ(0, lcb_ring_buffer_release(ring_buffer));
    }
    EXPECT_EQ(0, pthread_join(producer, NULL));
    EXPECT_EQ(0, context.result);
    EXPECT_EQ(0, lcb_ring_buffer_destroy(ring_buffer));
}

static void *perform_wrong_owner_operation(void *argument) {
    ownership_context_t *context = argument;

    context->result = context->commit_operation
                          ? lcb_ring_buffer_commit(context->ring_buffer, 0U)
                          : lcb_ring_buffer_release(context->ring_buffer);
    return NULL;
}

static void test_ownership_and_busy_lifecycle(void) {
    lcb_ring_buffer_t *ring_buffer = create_page_sized_buffer();
    lcb_ring_buffer_write_span_t write_span = {0};
    lcb_ring_buffer_read_span_t read_span = {0};
    ownership_context_t context = {
        .ring_buffer = ring_buffer,
        .commit_operation = true,
    };
    pthread_t other_thread;

    EXPECT_EQ(0, lcb_ring_buffer_reserve(ring_buffer, 8U, 0, &write_span));
    EXPECT_EQ(EBUSY, lcb_ring_buffer_reset(ring_buffer));
    EXPECT_EQ(EBUSY, lcb_ring_buffer_destroy(ring_buffer));
    EXPECT_EQ(0, pthread_create(&other_thread, NULL, perform_wrong_owner_operation,
                                &context));
    EXPECT_EQ(0, pthread_join(other_thread, NULL));
    EXPECT_EQ(EPERM, context.result);
    EXPECT_EQ(EMSGSIZE, lcb_ring_buffer_commit(ring_buffer, 9U));
    EXPECT_EQ(0, lcb_ring_buffer_commit(ring_buffer, 8U));

    EXPECT_EQ(0, lcb_ring_buffer_acquire(ring_buffer, 0, &read_span));
    context.commit_operation = false;
    EXPECT_EQ(0, pthread_create(&other_thread, NULL, perform_wrong_owner_operation,
                                &context));
    EXPECT_EQ(0, pthread_join(other_thread, NULL));
    EXPECT_EQ(EPERM, context.result);
    EXPECT_EQ(EBUSY, lcb_ring_buffer_reset(ring_buffer));
    EXPECT_EQ(EBUSY, lcb_ring_buffer_destroy(ring_buffer));
    EXPECT_EQ(0, lcb_ring_buffer_release(ring_buffer));
    EXPECT_EQ(0, lcb_ring_buffer_destroy(ring_buffer));
}

static void test_operation_validation(void) {
    lcb_ring_buffer_t *ring_buffer = create_page_sized_buffer();
    lcb_ring_buffer_stats_t stats = {0};
    lcb_ring_buffer_write_span_t write_span = {0};
    lcb_ring_buffer_read_span_t read_span = {0};

    EXPECT_EQ(EINVAL, lcb_ring_buffer_reserve(NULL, 1U, 0, &write_span));
    EXPECT_EQ(EINVAL, lcb_ring_buffer_reserve(ring_buffer, 1U, 0, NULL));
    EXPECT_EQ(EINVAL, lcb_ring_buffer_reserve(ring_buffer, 1U, -2, &write_span));
    EXPECT_EQ(0, lcb_ring_buffer_get_stats(ring_buffer, &stats));
    EXPECT_EQ(EMSGSIZE, lcb_ring_buffer_reserve(
                            ring_buffer, stats.max_payload_size + 1U, 0, &write_span));
    EXPECT_EQ(EINVAL, lcb_ring_buffer_commit(NULL, 0U));
    EXPECT_EQ(EPERM, lcb_ring_buffer_commit(ring_buffer, 0U));
    EXPECT_EQ(EINVAL, lcb_ring_buffer_cancel(NULL));
    EXPECT_EQ(EPERM, lcb_ring_buffer_cancel(ring_buffer));
    EXPECT_EQ(EINVAL, lcb_ring_buffer_acquire(NULL, 0, &read_span));
    EXPECT_EQ(EINVAL, lcb_ring_buffer_acquire(ring_buffer, 0, NULL));
    EXPECT_EQ(EINVAL, lcb_ring_buffer_acquire(ring_buffer, -2, &read_span));
    EXPECT_EQ(EAGAIN, lcb_ring_buffer_acquire(ring_buffer, 0, &read_span));
    EXPECT_EQ(EINVAL, lcb_ring_buffer_release(NULL));
    EXPECT_EQ(EPERM, lcb_ring_buffer_release(ring_buffer));
    EXPECT_EQ(EINVAL, lcb_ring_buffer_close(NULL));
    EXPECT_EQ(EINVAL, lcb_ring_buffer_reset(NULL));
    EXPECT_EQ(0, lcb_ring_buffer_destroy(ring_buffer));
}

int main(void) {
    test_create_and_validation();
    test_reserve_commit_acquire_release();
    test_wrap_is_exposed_as_contiguous_memory();
    test_backpressure_cancel_and_smaller_commit();
    test_zero_length_record();
    test_close_drain_and_reset();
    test_close_waits_for_an_active_producer();
    test_timed_waits();
    test_concurrent_ordering();
    test_ownership_and_busy_lifecycle();
    test_operation_validation();
    return test_result();
}
