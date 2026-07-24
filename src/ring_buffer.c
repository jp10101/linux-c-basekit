#include "lcb/ring_buffer.h"

#include "lcb/safe_size.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    size_t data_size;
    size_t occupied_size;
} ring_record_header_t;

struct lcb_ring_buffer {
    pthread_mutex_t mutex;
    pthread_cond_t readable;
    pthread_cond_t writable;
    unsigned char *mapping;
    size_t capacity;
    size_t header_size;
    size_t read_offset;
    size_t write_offset;
    size_t occupied_size;
    size_t payload_size;
    size_t record_count;
    size_t high_watermark;
    size_t reserved_size;
    size_t acquired_data_size;
    size_t acquired_occupied_size;
    size_t waiting_readers;
    size_t waiting_writers;
    pthread_t producer_owner;
    pthread_t consumer_owner;
    bool producer_active;
    bool consumer_active;
    bool closed;
};

static int make_deadline(int timeout_ms, struct timespec *deadline) {
    long additional_nanoseconds;

    if (clock_gettime(CLOCK_MONOTONIC, deadline) == -1) {
        return errno;
    }
    deadline->tv_sec += timeout_ms / 1000;
    additional_nanoseconds = (long)(timeout_ms % 1000) * 1000000L;
    deadline->tv_nsec += additional_nanoseconds;
    if (deadline->tv_nsec >= 1000000000L) {
        deadline->tv_sec++;
        deadline->tv_nsec -= 1000000000L;
    }
    return 0;
}

static int wait_for_condition(pthread_cond_t *condition, pthread_mutex_t *mutex,
                              int timeout_ms, const struct timespec *deadline) {
    if (timeout_ms == LCB_WAIT_FOREVER) {
        return pthread_cond_wait(condition, mutex);
    }
    return pthread_cond_timedwait(condition, mutex, deadline);
}

static int initialize_conditions(lcb_ring_buffer_t *ring_buffer) {
    pthread_condattr_t attributes;
    int result = pthread_condattr_init(&attributes);

    if (result != 0) {
        return result;
    }
    result = pthread_condattr_setclock(&attributes, CLOCK_MONOTONIC);
    if (result == 0) {
        result = pthread_cond_init(&ring_buffer->readable, &attributes);
    }
    if (result == 0) {
        result = pthread_cond_init(&ring_buffer->writable, &attributes);
        if (result != 0) {
            (void)pthread_cond_destroy(&ring_buffer->readable);
        }
    }
    (void)pthread_condattr_destroy(&attributes);
    return result;
}

static int create_double_mapping(size_t capacity, unsigned char **mapping) {
    void *reserved_mapping;
    size_t mapping_size;
    int memory_fd;
    int saved_errno;

    if (!lcb_size_multiply(capacity, 2U, &mapping_size)) {
        return EOVERFLOW;
    }
    if (capacity > (size_t)INT64_MAX) {
        return EOVERFLOW;
    }

    memory_fd = memfd_create("lcb-ring-buffer", MFD_CLOEXEC);
    if (memory_fd == -1) {
        return errno;
    }
    if (ftruncate(memory_fd, (off_t)capacity) == -1) {
        saved_errno = errno;
        (void)close(memory_fd);
        return saved_errno;
    }

    reserved_mapping =
        mmap(NULL, mapping_size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (reserved_mapping == MAP_FAILED) {
        saved_errno = errno;
        (void)close(memory_fd);
        return saved_errno;
    }

    const void *const first_mapping =
        mmap(reserved_mapping, capacity, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED,
             memory_fd, 0);
    if (first_mapping == MAP_FAILED) {
        saved_errno = errno;
        (void)munmap(reserved_mapping, mapping_size);
        (void)close(memory_fd);
        return saved_errno;
    }

    const void *const second_mapping =
        mmap((unsigned char *)reserved_mapping + capacity, capacity,
             PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, memory_fd, 0);
    if (second_mapping == MAP_FAILED) {
        saved_errno = errno;
        (void)munmap(reserved_mapping, mapping_size);
        (void)close(memory_fd);
        return saved_errno;
    }

    (void)close(memory_fd);
    *mapping = reserved_mapping;
    return 0;
}

static bool calculate_record_size(const lcb_ring_buffer_t *ring_buffer,
                                  size_t data_size, size_t *record_size) {
    size_t unaligned_size;

    return lcb_size_add(ring_buffer->header_size, data_size, &unaligned_size) &&
           lcb_size_align_up(unaligned_size, _Alignof(max_align_t), record_size);
}

int lcb_ring_buffer_create(size_t capacity, lcb_ring_buffer_t **ring_buffer) {
    lcb_ring_buffer_t *created_buffer;
    size_t aligned_capacity;
    size_t header_size;
    long page_size;
    int result;

    if (ring_buffer == NULL) {
        return EINVAL;
    }
    *ring_buffer = NULL;
    if (capacity == 0U) {
        return EINVAL;
    }

    page_size = sysconf(_SC_PAGESIZE);
    if (page_size <= 0) {
        return errno != 0 ? errno : EIO;
    }
    if (!lcb_size_align_up(capacity, (size_t)page_size, &aligned_capacity) ||
        !lcb_size_align_up(sizeof(ring_record_header_t), _Alignof(max_align_t),
                           &header_size) ||
        aligned_capacity <= header_size) {
        return EOVERFLOW;
    }

    created_buffer = calloc(1U, sizeof(*created_buffer));
    if (created_buffer == NULL) {
        return ENOMEM;
    }
    result = create_double_mapping(aligned_capacity, &created_buffer->mapping);
    if (result != 0) {
        free(created_buffer);
        return result;
    }
    result = pthread_mutex_init(&created_buffer->mutex, NULL);
    if (result != 0) {
        (void)munmap(created_buffer->mapping, aligned_capacity * 2U);
        free(created_buffer);
        return result;
    }
    result = initialize_conditions(created_buffer);
    if (result != 0) {
        (void)pthread_mutex_destroy(&created_buffer->mutex);
        (void)munmap(created_buffer->mapping, aligned_capacity * 2U);
        free(created_buffer);
        return result;
    }

    created_buffer->capacity = aligned_capacity;
    created_buffer->header_size = header_size;
    *ring_buffer = created_buffer;
    return 0;
}

int lcb_ring_buffer_reserve(lcb_ring_buffer_t *ring_buffer, size_t requested_size,
                            int timeout_ms, lcb_ring_buffer_write_span_t *span) {
    struct timespec deadline = {0};
    size_t required_size;
    int result;

    if (span == NULL) {
        return EINVAL;
    }
    span->data = NULL;
    span->reserved_size = 0U;
    if (ring_buffer == NULL || timeout_ms < LCB_WAIT_FOREVER) {
        return EINVAL;
    }
    if (!calculate_record_size(ring_buffer, requested_size, &required_size) ||
        required_size > ring_buffer->capacity) {
        return EMSGSIZE;
    }
    if (timeout_ms > 0) {
        result = make_deadline(timeout_ms, &deadline);
        if (result != 0) {
            return result;
        }
    }

    result = pthread_mutex_lock(&ring_buffer->mutex);
    if (result != 0) {
        return result;
    }
    while (!ring_buffer->closed &&
           (ring_buffer->producer_active ||
            required_size > ring_buffer->capacity - ring_buffer->occupied_size)) {
        if (timeout_ms == 0) {
            (void)pthread_mutex_unlock(&ring_buffer->mutex);
            return EAGAIN;
        }
        ring_buffer->waiting_writers++;
        result = wait_for_condition(&ring_buffer->writable, &ring_buffer->mutex,
                                    timeout_ms, &deadline);
        ring_buffer->waiting_writers--;
        if (result != 0) {
            (void)pthread_mutex_unlock(&ring_buffer->mutex);
            return result;
        }
    }
    if (ring_buffer->closed) {
        (void)pthread_mutex_unlock(&ring_buffer->mutex);
        return ECANCELED;
    }

    ring_buffer->producer_active = true;
    ring_buffer->producer_owner = pthread_self();
    ring_buffer->reserved_size = requested_size;
    span->data =
        ring_buffer->mapping + ring_buffer->write_offset + ring_buffer->header_size;
    span->reserved_size = requested_size;
    return pthread_mutex_unlock(&ring_buffer->mutex);
}

int lcb_ring_buffer_commit(lcb_ring_buffer_t *ring_buffer, size_t data_size) {
    ring_record_header_t header;
    size_t occupied_size;
    int result;

    if (ring_buffer == NULL) {
        return EINVAL;
    }
    result = pthread_mutex_lock(&ring_buffer->mutex);
    if (result != 0) {
        return result;
    }
    if (!ring_buffer->producer_active ||
        !pthread_equal(ring_buffer->producer_owner, pthread_self())) {
        (void)pthread_mutex_unlock(&ring_buffer->mutex);
        return EPERM;
    }
    if (data_size > ring_buffer->reserved_size) {
        (void)pthread_mutex_unlock(&ring_buffer->mutex);
        return EMSGSIZE;
    }
    if (!calculate_record_size(ring_buffer, data_size, &occupied_size)) {
        (void)pthread_mutex_unlock(&ring_buffer->mutex);
        return EOVERFLOW;
    }

    header.data_size = data_size;
    header.occupied_size = occupied_size;
    memcpy(ring_buffer->mapping + ring_buffer->write_offset, &header, sizeof(header));
    ring_buffer->write_offset =
        (ring_buffer->write_offset + occupied_size) % ring_buffer->capacity;
    ring_buffer->occupied_size += occupied_size;
    ring_buffer->payload_size += data_size;
    ring_buffer->record_count++;
    if (ring_buffer->occupied_size > ring_buffer->high_watermark) {
        ring_buffer->high_watermark = ring_buffer->occupied_size;
    }
    ring_buffer->producer_active = false;
    ring_buffer->reserved_size = 0U;
    result = pthread_cond_signal(&ring_buffer->readable);
    if (result == 0) {
        result = pthread_cond_broadcast(&ring_buffer->writable);
    }
    {
        int unlock_result = pthread_mutex_unlock(&ring_buffer->mutex);
        return result != 0 ? result : unlock_result;
    }
}

int lcb_ring_buffer_cancel(lcb_ring_buffer_t *ring_buffer) {
    int result;

    if (ring_buffer == NULL) {
        return EINVAL;
    }
    result = pthread_mutex_lock(&ring_buffer->mutex);
    if (result != 0) {
        return result;
    }
    if (!ring_buffer->producer_active ||
        !pthread_equal(ring_buffer->producer_owner, pthread_self())) {
        (void)pthread_mutex_unlock(&ring_buffer->mutex);
        return EPERM;
    }

    ring_buffer->producer_active = false;
    ring_buffer->reserved_size = 0U;
    result = pthread_cond_broadcast(&ring_buffer->writable);
    if (result == 0) {
        result = pthread_cond_broadcast(&ring_buffer->readable);
    }
    {
        int unlock_result = pthread_mutex_unlock(&ring_buffer->mutex);
        return result != 0 ? result : unlock_result;
    }
}

int lcb_ring_buffer_acquire(lcb_ring_buffer_t *ring_buffer, int timeout_ms,
                            lcb_ring_buffer_read_span_t *span) {
    struct timespec deadline = {0};
    ring_record_header_t header;
    int result;

    if (span == NULL) {
        return EINVAL;
    }
    span->data = NULL;
    span->data_size = 0U;
    if (ring_buffer == NULL || timeout_ms < LCB_WAIT_FOREVER) {
        return EINVAL;
    }
    if (timeout_ms > 0) {
        result = make_deadline(timeout_ms, &deadline);
        if (result != 0) {
            return result;
        }
    }

    result = pthread_mutex_lock(&ring_buffer->mutex);
    if (result != 0) {
        return result;
    }
    while (ring_buffer->consumer_active || ring_buffer->record_count == 0U) {
        if (ring_buffer->record_count == 0U && ring_buffer->closed &&
            !ring_buffer->producer_active) {
            (void)pthread_mutex_unlock(&ring_buffer->mutex);
            return ECANCELED;
        }
        if (timeout_ms == 0) {
            (void)pthread_mutex_unlock(&ring_buffer->mutex);
            return EAGAIN;
        }
        ring_buffer->waiting_readers++;
        result = wait_for_condition(&ring_buffer->readable, &ring_buffer->mutex,
                                    timeout_ms, &deadline);
        ring_buffer->waiting_readers--;
        if (result != 0) {
            (void)pthread_mutex_unlock(&ring_buffer->mutex);
            return result;
        }
    }

    memcpy(&header, ring_buffer->mapping + ring_buffer->read_offset, sizeof(header));
    if (header.occupied_size > ring_buffer->occupied_size ||
        header.occupied_size < ring_buffer->header_size ||
        header.data_size > header.occupied_size - ring_buffer->header_size) {
        (void)pthread_mutex_unlock(&ring_buffer->mutex);
        return EIO;
    }

    ring_buffer->consumer_active = true;
    ring_buffer->consumer_owner = pthread_self();
    ring_buffer->acquired_data_size = header.data_size;
    ring_buffer->acquired_occupied_size = header.occupied_size;
    span->data =
        ring_buffer->mapping + ring_buffer->read_offset + ring_buffer->header_size;
    span->data_size = header.data_size;
    return pthread_mutex_unlock(&ring_buffer->mutex);
}

int lcb_ring_buffer_release(lcb_ring_buffer_t *ring_buffer) {
    int result;

    if (ring_buffer == NULL) {
        return EINVAL;
    }
    result = pthread_mutex_lock(&ring_buffer->mutex);
    if (result != 0) {
        return result;
    }
    if (!ring_buffer->consumer_active ||
        !pthread_equal(ring_buffer->consumer_owner, pthread_self())) {
        (void)pthread_mutex_unlock(&ring_buffer->mutex);
        return EPERM;
    }

    ring_buffer->read_offset =
        (ring_buffer->read_offset + ring_buffer->acquired_occupied_size) %
        ring_buffer->capacity;
    ring_buffer->occupied_size -= ring_buffer->acquired_occupied_size;
    ring_buffer->payload_size -= ring_buffer->acquired_data_size;
    ring_buffer->record_count--;
    ring_buffer->consumer_active = false;
    ring_buffer->acquired_data_size = 0U;
    ring_buffer->acquired_occupied_size = 0U;
    result = pthread_cond_broadcast(&ring_buffer->writable);
    if (result == 0) {
        result = pthread_cond_broadcast(&ring_buffer->readable);
    }
    {
        int unlock_result = pthread_mutex_unlock(&ring_buffer->mutex);
        return result != 0 ? result : unlock_result;
    }
}

int lcb_ring_buffer_close(lcb_ring_buffer_t *ring_buffer) {
    int result;
    int readable_result;
    int writable_result;

    if (ring_buffer == NULL) {
        return EINVAL;
    }
    result = pthread_mutex_lock(&ring_buffer->mutex);
    if (result != 0) {
        return result;
    }
    ring_buffer->closed = true;
    readable_result = pthread_cond_broadcast(&ring_buffer->readable);
    writable_result = pthread_cond_broadcast(&ring_buffer->writable);
    result = pthread_mutex_unlock(&ring_buffer->mutex);
    if (readable_result != 0) {
        return readable_result;
    }
    if (writable_result != 0) {
        return writable_result;
    }
    return result;
}

int lcb_ring_buffer_reset(lcb_ring_buffer_t *ring_buffer) {
    int result;
    int readable_result;
    int writable_result;

    if (ring_buffer == NULL) {
        return EINVAL;
    }
    result = pthread_mutex_lock(&ring_buffer->mutex);
    if (result != 0) {
        return result;
    }
    if (ring_buffer->producer_active || ring_buffer->consumer_active) {
        (void)pthread_mutex_unlock(&ring_buffer->mutex);
        return EBUSY;
    }

    ring_buffer->read_offset = 0U;
    ring_buffer->write_offset = 0U;
    ring_buffer->occupied_size = 0U;
    ring_buffer->payload_size = 0U;
    ring_buffer->record_count = 0U;
    ring_buffer->high_watermark = 0U;
    ring_buffer->closed = false;
    readable_result = pthread_cond_broadcast(&ring_buffer->readable);
    writable_result = pthread_cond_broadcast(&ring_buffer->writable);
    result = pthread_mutex_unlock(&ring_buffer->mutex);
    if (readable_result != 0) {
        return readable_result;
    }
    if (writable_result != 0) {
        return writable_result;
    }
    return result;
}

int lcb_ring_buffer_get_stats(lcb_ring_buffer_t *ring_buffer,
                              lcb_ring_buffer_stats_t *stats) {
    int result;

    if (ring_buffer == NULL || stats == NULL) {
        return EINVAL;
    }
    result = pthread_mutex_lock(&ring_buffer->mutex);
    if (result != 0) {
        return result;
    }

    stats->capacity = ring_buffer->capacity;
    stats->max_payload_size = ring_buffer->capacity - ring_buffer->header_size;
    stats->occupied_size = ring_buffer->occupied_size;
    stats->payload_size = ring_buffer->payload_size;
    stats->free_size = ring_buffer->capacity - ring_buffer->occupied_size;
    stats->record_count = ring_buffer->record_count;
    stats->high_watermark = ring_buffer->high_watermark;
    stats->waiting_producers = ring_buffer->waiting_writers;
    stats->waiting_consumers = ring_buffer->waiting_readers;
    stats->producer_reserved = ring_buffer->producer_active;
    stats->consumer_acquired = ring_buffer->consumer_active;
    stats->closed = ring_buffer->closed;
    return pthread_mutex_unlock(&ring_buffer->mutex);
}

int lcb_ring_buffer_destroy(lcb_ring_buffer_t *ring_buffer) {
    size_t mapping_size;
    int result;

    if (ring_buffer == NULL) {
        return EINVAL;
    }
    result = pthread_mutex_lock(&ring_buffer->mutex);
    if (result != 0) {
        return result;
    }
    if (ring_buffer->producer_active || ring_buffer->consumer_active ||
        ring_buffer->waiting_readers != 0U || ring_buffer->waiting_writers != 0U) {
        (void)pthread_mutex_unlock(&ring_buffer->mutex);
        return EBUSY;
    }
    result = pthread_mutex_unlock(&ring_buffer->mutex);
    if (result != 0) {
        return result;
    }

    result = pthread_cond_destroy(&ring_buffer->readable);
    if (result != 0) {
        return result;
    }
    result = pthread_cond_destroy(&ring_buffer->writable);
    if (result != 0) {
        return result;
    }
    result = pthread_mutex_destroy(&ring_buffer->mutex);
    if (result != 0) {
        return result;
    }
    mapping_size = ring_buffer->capacity * 2U;
    if (munmap(ring_buffer->mapping, mapping_size) == -1) {
        result = errno;
        free(ring_buffer);
        return result;
    }
    free(ring_buffer);
    return 0;
}
