#ifndef LCB_RING_BUFFER_H
#define LCB_RING_BUFFER_H

#include "lcb/wait.h"

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct lcb_ring_buffer lcb_ring_buffer_t;

typedef struct {
    void *data;
    size_t reserved_size;
} lcb_ring_buffer_write_span_t;

typedef struct {
    const void *data;
    size_t data_size;
} lcb_ring_buffer_read_span_t;

typedef struct {
    size_t capacity;
    size_t max_payload_size;
    size_t occupied_size;
    size_t payload_size;
    size_t free_size;
    size_t record_count;
    size_t high_watermark;
    size_t waiting_producers;
    size_t waiting_consumers;
    bool producer_reserved;
    bool consumer_acquired;
    bool closed;
} lcb_ring_buffer_stats_t;

/**
 * Creates a variable-record ring buffer.
 *
 * The requested capacity is rounded up to the system page size so the storage
 * can be mapped twice. The actual capacity is available through
 * lcb_ring_buffer_get_stats().
 */
int lcb_ring_buffer_create(size_t capacity, lcb_ring_buffer_t **ring_buffer);

/**
 * Reserves contiguous writable storage for one record.
 *
 * Only one reservation may be active at a time. timeout_ms accepts zero for a
 * non-blocking operation, a positive timeout, or LCB_WAIT_FOREVER.
 */
int lcb_ring_buffer_reserve(lcb_ring_buffer_t *ring_buffer, size_t requested_size,
                            int timeout_ms, lcb_ring_buffer_write_span_t *span);

/**
 * Publishes an active reservation.
 *
 * data_size may be smaller than the reserved size. The call must be made by
 * the thread that reserved the span.
 */
int lcb_ring_buffer_commit(lcb_ring_buffer_t *ring_buffer, size_t data_size);

/** Cancels the calling thread's active reservation without publishing it. */
int lcb_ring_buffer_cancel(lcb_ring_buffer_t *ring_buffer);

/**
 * Acquires the oldest committed record as one contiguous read-only span.
 *
 * The data remains valid until lcb_ring_buffer_release() is called by the same
 * thread.
 */
int lcb_ring_buffer_acquire(lcb_ring_buffer_t *ring_buffer, int timeout_ms,
                            lcb_ring_buffer_read_span_t *span);

/** Recycles the calling thread's currently acquired record. */
int lcb_ring_buffer_release(lcb_ring_buffer_t *ring_buffer);

/**
 * Stops new reservations and wakes waiters.
 *
 * Already committed records remain available to consumers until drained.
 */
int lcb_ring_buffer_close(lcb_ring_buffer_t *ring_buffer);

/**
 * Clears all records, statistics, and the closed state for reuse.
 *
 * Returns EBUSY while a producer reservation or consumer acquisition is
 * active. Callers must externally coordinate reset with waiting threads.
 */
int lcb_ring_buffer_reset(lcb_ring_buffer_t *ring_buffer);

int lcb_ring_buffer_get_stats(lcb_ring_buffer_t *ring_buffer,
                              lcb_ring_buffer_stats_t *stats);

/**
 * Deletes a ring buffer.
 *
 * Returns EBUSY while a producer reservation or consumer acquisition is
 * active. All waiting threads must be stopped and joined before deletion.
 */
int lcb_ring_buffer_destroy(lcb_ring_buffer_t *ring_buffer);

#ifdef __cplusplus
}
#endif

#endif
