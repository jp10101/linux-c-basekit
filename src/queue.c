#define _POSIX_C_SOURCE 200809L

#include "lcb/queue.h"

#include "lcb/safe_size.h"

#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

struct lcb_queue {
    pthread_mutex_t mutex;
    pthread_cond_t not_empty;
    pthread_cond_t not_full;
    unsigned char *storage;
    size_t capacity;
    size_t element_size;
    size_t head;
    size_t tail;
    size_t size;
    bool closed;
};

static int make_deadline(int timeout_ms, struct timespec *deadline) {
    int result;
    long additional_nanoseconds;

    result = clock_gettime(CLOCK_MONOTONIC, deadline);
    if (result == -1) {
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

static int initialize_conditions(lcb_queue_t *queue) {
    pthread_condattr_t attributes;
    int result = pthread_condattr_init(&attributes);

    if (result != 0) {
        return result;
    }
    result = pthread_condattr_setclock(&attributes, CLOCK_MONOTONIC);
    if (result == 0) {
        result = pthread_cond_init(&queue->not_empty, &attributes);
    }
    if (result == 0) {
        result = pthread_cond_init(&queue->not_full, &attributes);
        if (result != 0) {
            (void)pthread_cond_destroy(&queue->not_empty);
        }
    }
    (void)pthread_condattr_destroy(&attributes);
    return result;
}

int lcb_queue_create(size_t capacity, size_t element_size, lcb_queue_t **queue) {
    lcb_queue_t *created_queue;
    size_t allocation_size;
    int result;

    if (queue == NULL) {
        return EINVAL;
    }
    *queue = NULL;
    if (capacity == 0U || element_size == 0U) {
        return EINVAL;
    }
    if (!lcb_size_multiply(capacity, element_size, &allocation_size)) {
        return EOVERFLOW;
    }

    created_queue = calloc(1U, sizeof(*created_queue));
    if (created_queue == NULL) {
        return ENOMEM;
    }
    created_queue->storage = malloc(allocation_size);
    if (created_queue->storage == NULL) {
        free(created_queue);
        return ENOMEM;
    }

    result = pthread_mutex_init(&created_queue->mutex, NULL);
    if (result != 0) {
        free(created_queue->storage);
        free(created_queue);
        return result;
    }
    result = initialize_conditions(created_queue);
    if (result != 0) {
        (void)pthread_mutex_destroy(&created_queue->mutex);
        free(created_queue->storage);
        free(created_queue);
        return result;
    }

    created_queue->capacity = capacity;
    created_queue->element_size = element_size;
    *queue = created_queue;
    return 0;
}

static int wait_for_condition(pthread_cond_t *condition, pthread_mutex_t *mutex,
                              int timeout_ms, const struct timespec *deadline) {
    if (timeout_ms == LCB_WAIT_FOREVER) {
        return pthread_cond_wait(condition, mutex);
    }
    return pthread_cond_timedwait(condition, mutex, deadline);
}

int lcb_queue_push(lcb_queue_t *queue, const void *element, int timeout_ms) {
    struct timespec deadline = {0};
    int result;

    if (queue == NULL || element == NULL || timeout_ms < LCB_WAIT_FOREVER) {
        return EINVAL;
    }
    if (timeout_ms > 0) {
        result = make_deadline(timeout_ms, &deadline);
        if (result != 0) {
            return result;
        }
    }

    result = pthread_mutex_lock(&queue->mutex);
    if (result != 0) {
        return result;
    }

    while (queue->size == queue->capacity && !queue->closed) {
        if (timeout_ms == 0) {
            (void)pthread_mutex_unlock(&queue->mutex);
            return EAGAIN;
        }
        result =
            wait_for_condition(&queue->not_full, &queue->mutex, timeout_ms, &deadline);
        if (result != 0) {
            (void)pthread_mutex_unlock(&queue->mutex);
            return result;
        }
    }

    if (queue->closed) {
        (void)pthread_mutex_unlock(&queue->mutex);
        return ECANCELED;
    }

    memcpy(queue->storage + queue->tail * queue->element_size, element,
           queue->element_size);
    queue->tail = (queue->tail + 1U) % queue->capacity;
    queue->size++;
    result = pthread_cond_signal(&queue->not_empty);
    {
        int unlock_result = pthread_mutex_unlock(&queue->mutex);
        return result != 0 ? result : unlock_result;
    }
}

int lcb_queue_pop(lcb_queue_t *queue, void *element, int timeout_ms) {
    struct timespec deadline = {0};
    int result;

    if (queue == NULL || element == NULL || timeout_ms < LCB_WAIT_FOREVER) {
        return EINVAL;
    }
    if (timeout_ms > 0) {
        result = make_deadline(timeout_ms, &deadline);
        if (result != 0) {
            return result;
        }
    }

    result = pthread_mutex_lock(&queue->mutex);
    if (result != 0) {
        return result;
    }

    while (queue->size == 0U && !queue->closed) {
        if (timeout_ms == 0) {
            (void)pthread_mutex_unlock(&queue->mutex);
            return EAGAIN;
        }
        result =
            wait_for_condition(&queue->not_empty, &queue->mutex, timeout_ms, &deadline);
        if (result != 0) {
            (void)pthread_mutex_unlock(&queue->mutex);
            return result;
        }
    }

    if (queue->size == 0U && queue->closed) {
        (void)pthread_mutex_unlock(&queue->mutex);
        return ECANCELED;
    }

    memcpy(element, queue->storage + queue->head * queue->element_size,
           queue->element_size);
    queue->head = (queue->head + 1U) % queue->capacity;
    queue->size--;
    result = pthread_cond_signal(&queue->not_full);
    {
        int unlock_result = pthread_mutex_unlock(&queue->mutex);
        return result != 0 ? result : unlock_result;
    }
}

int lcb_queue_close(lcb_queue_t *queue) {
    int result;
    int first_broadcast_result;
    int second_broadcast_result;

    if (queue == NULL) {
        return EINVAL;
    }
    result = pthread_mutex_lock(&queue->mutex);
    if (result != 0) {
        return result;
    }

    queue->closed = true;
    first_broadcast_result = pthread_cond_broadcast(&queue->not_empty);
    second_broadcast_result = pthread_cond_broadcast(&queue->not_full);
    result = pthread_mutex_unlock(&queue->mutex);
    if (first_broadcast_result != 0) {
        return first_broadcast_result;
    }
    if (second_broadcast_result != 0) {
        return second_broadcast_result;
    }
    return result;
}

size_t lcb_queue_size(lcb_queue_t *queue) {
    size_t size;

    if (queue == NULL || pthread_mutex_lock(&queue->mutex) != 0) {
        return 0U;
    }
    size = queue->size;
    (void)pthread_mutex_unlock(&queue->mutex);
    return size;
}

size_t lcb_queue_capacity(const lcb_queue_t *queue) {
    return queue == NULL ? 0U : queue->capacity;
}

void lcb_queue_destroy(lcb_queue_t *queue) {
    if (queue == NULL) {
        return;
    }

    (void)pthread_cond_destroy(&queue->not_empty);
    (void)pthread_cond_destroy(&queue->not_full);
    (void)pthread_mutex_destroy(&queue->mutex);
    free(queue->storage);
    free(queue);
}
