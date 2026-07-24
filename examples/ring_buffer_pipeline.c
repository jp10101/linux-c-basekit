#include "lcb/ring_buffer.h"

#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { DEMO_RECORD_COUNT = 1000, DEMO_RING_CAPACITY = 4096, DEMO_MAX_DATA_SIZE = 127 };

typedef struct {
    lcb_ring_buffer_t *ring_buffer;
    int result;
} producer_context_t;

static void *produce_variable_records(void *argument) {
    producer_context_t *context = argument;
    uint32_t sequence;

    for (sequence = 0U; sequence < (uint32_t)DEMO_RECORD_COUNT; sequence++) {
        lcb_ring_buffer_write_span_t span = {0};
        size_t data_size = sizeof(sequence) +
                           sequence % ((uint32_t)DEMO_MAX_DATA_SIZE - sizeof(sequence));

        context->result = lcb_ring_buffer_reserve(context->ring_buffer, data_size,
                                                  LCB_WAIT_FOREVER, &span);
        if (context->result != 0) {
            break;
        }

        memcpy(span.data, &sequence, sizeof(sequence));
        memset((unsigned char *)span.data + sizeof(sequence), (int)(sequence & 0xffU),
               data_size - sizeof(sequence));
        context->result = lcb_ring_buffer_commit(context->ring_buffer, data_size);
        if (context->result != 0) {
            (void)lcb_ring_buffer_cancel(context->ring_buffer);
            break;
        }
    }

    (void)lcb_ring_buffer_close(context->ring_buffer);
    return NULL;
}

int main(void) {
    lcb_ring_buffer_t *ring_buffer = NULL;
    lcb_ring_buffer_stats_t stats = {0};
    producer_context_t context = {0};
    pthread_t producer;
    uint32_t expected_sequence = 0U;
    int result;

    result = lcb_ring_buffer_create(DEMO_RING_CAPACITY, &ring_buffer);
    if (result != 0) {
        fprintf(stderr, "ring buffer creation failed: %s\n", strerror(result));
        return EXIT_FAILURE;
    }
    context.ring_buffer = ring_buffer;
    result = pthread_create(&producer, NULL, produce_variable_records, &context);
    if (result != 0) {
        fprintf(stderr, "producer creation failed: %s\n", strerror(result));
        (void)lcb_ring_buffer_destroy(ring_buffer);
        return EXIT_FAILURE;
    }

    for (;;) {
        lcb_ring_buffer_read_span_t span = {0};
        uint32_t actual_sequence;

        result = lcb_ring_buffer_acquire(ring_buffer, LCB_WAIT_FOREVER, &span);
        if (result == ECANCELED) {
            result = 0;
            break;
        }
        if (result != 0 || span.data_size < sizeof(actual_sequence)) {
            result = result != 0 ? result : EPROTO;
            break;
        }

        memcpy(&actual_sequence, span.data, sizeof(actual_sequence));
        if (actual_sequence != expected_sequence) {
            result = EILSEQ;
            break;
        }
        expected_sequence++;
        result = lcb_ring_buffer_release(ring_buffer);
        if (result != 0) {
            break;
        }
    }

    (void)pthread_join(producer, NULL);
    if (result == 0) {
        result = context.result;
    }
    if (result == 0 && expected_sequence != (uint32_t)DEMO_RECORD_COUNT) {
        result = ENODATA;
    }
    if (result == 0) {
        result = lcb_ring_buffer_get_stats(ring_buffer, &stats);
    }
    if (result == 0) {
        printf("consumed %u variable records, high watermark=%zu/%zu bytes\n",
               expected_sequence, stats.high_watermark, stats.capacity);
    } else {
        fprintf(stderr, "ring buffer pipeline failed: %s\n", strerror(result));
    }

    if (lcb_ring_buffer_destroy(ring_buffer) != 0) {
        return EXIT_FAILURE;
    }
    return result == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
