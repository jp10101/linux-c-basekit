#include "lcb/fd.h"
#include "lcb/io.h"
#include "lcb/queue.h"
#include "lcb/waker.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <unistd.h>

enum { BLOCK_SIZE = 4096, BLOCK_COUNT = 64, QUEUE_DEPTH = 8 };

typedef struct {
    uint64_t sequence;
    uint8_t data[BLOCK_SIZE];
} record_block_t;

typedef struct {
    lcb_queue_t *queue;
    lcb_waker_t *completion_waker;
    int output_fd;
    int result;
} pipeline_context_t;

static void *produce_blocks(void *argument) {
    pipeline_context_t *context = argument;
    uint64_t sequence;

    for (sequence = 0U; sequence < BLOCK_COUNT; sequence++) {
        record_block_t block = {.sequence = sequence};

        memset(block.data, (int)(sequence & 0xffU), sizeof(block.data));
        context->result = lcb_queue_push(context->queue, &block, LCB_WAIT_FOREVER);
        if (context->result != 0) {
            break;
        }
    }
    (void)lcb_queue_close(context->queue);
    return NULL;
}

static void *write_blocks(void *argument) {
    pipeline_context_t *context = argument;
    record_block_t block;

    for (;;) {
        size_t written_size = 0U;
        off_t offset;

        context->result = lcb_queue_pop(context->queue, &block, LCB_WAIT_FOREVER);
        if (context->result == ECANCELED) {
            context->result = 0;
            break;
        }
        if (context->result != 0) {
            break;
        }

        offset = (off_t)(block.sequence * BLOCK_SIZE);
        context->result = lcb_pwrite_all(context->output_fd, block.data,
                                         sizeof(block.data), offset, &written_size);
        if (context->result != 0) {
            fprintf(stderr, "write block %llu failed after %zu bytes: %s\n",
                    (unsigned long long)block.sequence, written_size,
                    strerror(context->result));
            break;
        }
    }

    if (context->result == 0 && fdatasync(context->output_fd) == -1) {
        context->result = errno;
    }
    (void)lcb_waker_notify(context->completion_waker);
    return NULL;
}

int main(int argument_count, char **arguments) {
    const char *output_path = argument_count > 1 ? arguments[1] : "recording.bin";
    pipeline_context_t context = {.output_fd = -1};
    lcb_waker_t completion_waker = {.fd = -1};
    lcb_queue_t *queue = NULL;
    struct epoll_event event = {0};
    pthread_t producer;
    pthread_t writer;
    uint64_t notifications = 0U;
    int epoll_fd = -1;
    int result;

    result = lcb_queue_create(QUEUE_DEPTH, sizeof(record_block_t), &queue);
    if (result != 0) {
        fprintf(stderr, "queue creation failed: %s\n", strerror(result));
        return EXIT_FAILURE;
    }
    result = lcb_waker_init(&completion_waker);
    if (result != 0) {
        fprintf(stderr, "waker creation failed: %s\n", strerror(result));
        lcb_queue_destroy(queue);
        return EXIT_FAILURE;
    }
    result = lcb_epoll_create(&epoll_fd);
    if (result != 0) {
        fprintf(stderr, "epoll creation failed: %s\n", strerror(result));
        lcb_waker_destroy(&completion_waker);
        lcb_queue_destroy(queue);
        return EXIT_FAILURE;
    }

    context.output_fd =
        open(output_path, O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, 0644);
    if (context.output_fd == -1) {
        perror("open");
        close(epoll_fd);
        lcb_waker_destroy(&completion_waker);
        lcb_queue_destroy(queue);
        return EXIT_FAILURE;
    }
    context.queue = queue;
    context.completion_waker = &completion_waker;

    result = lcb_epoll_add(epoll_fd, lcb_waker_fd(&completion_waker), EPOLLIN, 1U);
    if (result != 0) {
        fprintf(stderr, "epoll add failed: %s\n", strerror(result));
        goto cleanup;
    }
    result = pthread_create(&writer, NULL, write_blocks, &context);
    if (result != 0) {
        fprintf(stderr, "writer creation failed: %s\n", strerror(result));
        goto cleanup;
    }
    result = pthread_create(&producer, NULL, produce_blocks, &context);
    if (result != 0) {
        fprintf(stderr, "producer creation failed: %s\n", strerror(result));
        (void)lcb_queue_close(queue);
        (void)pthread_join(writer, NULL);
        goto cleanup;
    }

    if (epoll_wait(epoll_fd, &event, 1, -1) != 1) {
        context.result = errno;
    }
    (void)lcb_waker_consume(&completion_waker, &notifications);
    (void)pthread_join(producer, NULL);
    (void)pthread_join(writer, NULL);

    if (context.result == 0) {
        printf("recorded %d blocks (%d bytes), completion events=%llu\n", BLOCK_COUNT,
               BLOCK_COUNT * BLOCK_SIZE, (unsigned long long)notifications);
    }
    result = context.result;

cleanup:
    close(context.output_fd);
    close(epoll_fd);
    lcb_waker_destroy(&completion_waker);
    lcb_queue_destroy(queue);
    return result == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
