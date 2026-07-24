#define _POSIX_C_SOURCE 200809L

#include "lcb/lock_diag.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <time.h>

typedef struct {
    lcb_diag_mutex_t *mutex;
    int result;
} waiter_context_t;

static atomic_uint diagnostic_event_count;

static void sleep_ms(long milliseconds) {
    struct timespec duration = {
        .tv_sec = milliseconds / 1000L,
        .tv_nsec = (milliseconds % 1000L) * 1000000L,
    };

    nanosleep(&duration, NULL);
}

static void print_event(const lcb_lock_event_t *event, void *user_data) {
    (void)user_data;
    atomic_fetch_add(&diagnostic_event_count, 1U);
    lcb_lock_diag_log_event(event, NULL);
}

static void *wait_for_disk_state(void *argument) {
    waiter_context_t *context = argument;

    lcb_lock_diag_set_thread_name("disk-waiter");
    context->result = lcb_diag_mutex_lock(context->mutex, 500);
    if (context->result == 0) {
        lcb_diag_mutex_unlock(context->mutex);
    }
    return NULL;
}

int main(void) {
    lcb_lock_diag_config_t config;
    lcb_diag_mutex_t *queue_lock = NULL;
    lcb_diag_mutex_t *disk_lock = NULL;
    waiter_context_t waiter_context = {0};
    pthread_t waiter;
    int error;

    lcb_lock_diag_default_config(&config);
    config.wait_warning_ms = 20U;
    config.wait_report_interval_ms = 1000U;
    config.capture_backtrace = true;
    config.fail_fast_on_deadlock = true;
    config.callback = print_event;
    error = lcb_lock_diag_configure(&config);
    if (error != 0) {
        return error;
    }
    lcb_lock_diag_set_thread_name("recorder-main");

    if (lcb_diag_mutex_create("dma-queue", &queue_lock) != 0 ||
        lcb_diag_mutex_create("disk-state", &disk_lock) != 0) {
        return 1;
    }

    /* First observed order: dma-queue -> disk-state. */
    lcb_diag_mutex_lock(queue_lock, LCB_WAIT_FOREVER);
    lcb_diag_mutex_lock(disk_lock, LCB_WAIT_FOREVER);
    lcb_diag_mutex_unlock(disk_lock);
    lcb_diag_mutex_unlock(queue_lock);

    /* Reverse order is still allowed, but emits an inversion warning. */
    lcb_diag_mutex_lock(disk_lock, LCB_WAIT_FOREVER);
    lcb_diag_mutex_lock(queue_lock, LCB_WAIT_FOREVER);
    lcb_diag_mutex_unlock(queue_lock);
    lcb_diag_mutex_unlock(disk_lock);

    /* A waiter reports who owns disk-state and where it was acquired. */
    lcb_diag_mutex_lock(disk_lock, LCB_WAIT_FOREVER);
    waiter_context.mutex = disk_lock;
    if (pthread_create(&waiter, NULL, wait_for_disk_state, &waiter_context) != 0) {
        return 1;
    }
    sleep_ms(60);
    lcb_diag_mutex_unlock(disk_lock);
    pthread_join(waiter, NULL);

    printf("diagnostic events: %u\n", atomic_load(&diagnostic_event_count));
    lcb_diag_mutex_destroy(queue_lock);
    lcb_diag_mutex_destroy(disk_lock);
    return waiter_context.result;
}
