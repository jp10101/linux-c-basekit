#define _GNU_SOURCE

#include "lcb/lock_diag.h"

#include "test_support.h"

#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum { EVENT_CAPACITY = 32 };

typedef struct {
    pthread_mutex_t mutex;
    lcb_lock_event_t events[EVENT_CAPACITY];
    size_t count;
} event_log_t;

typedef struct {
    pthread_mutex_t mutex;
    pthread_cond_t condition;
    unsigned int arrived;
    unsigned int target;
} test_gate_t;

typedef struct {
    lcb_diag_mutex_t *held;
    lcb_diag_mutex_t *wanted;
    test_gate_t *gate;
    int wanted_result;
} cycle_context_t;

typedef struct {
    lcb_diag_mutex_t *mutex;
    atomic_bool started;
    int timeout_ms;
    int result;
} waiter_context_t;

typedef struct {
    lcb_diag_rwlock_t *rwlock;
    atomic_bool started;
    int result;
} writer_context_t;

typedef struct {
    lcb_diag_rwlock_t *rwlock;
    int result;
} reader_context_t;

typedef struct {
    lcb_diag_mutex_t *mutex;
    int result;
} unlock_context_t;

static event_log_t event_log = {
    .mutex = PTHREAD_MUTEX_INITIALIZER,
};

static void sleep_ms(long milliseconds) {
    struct timespec duration = {
        .tv_sec = milliseconds / 1000L,
        .tv_nsec = (milliseconds % 1000L) * 1000000L,
    };

    while (nanosleep(&duration, &duration) != 0 && errno == EINTR) {
    }
}

static void record_event(const lcb_lock_event_t *event, void *user_data) {
    event_log_t *log = user_data;

    pthread_mutex_lock(&log->mutex);
    if (log->count < EVENT_CAPACITY) {
        log->events[log->count] = *event;
        log->count++;
    }
    pthread_mutex_unlock(&log->mutex);
}

static void clear_events(void) {
    pthread_mutex_lock(&event_log.mutex);
    event_log.count = 0U;
    memset(event_log.events, 0, sizeof(event_log.events));
    pthread_mutex_unlock(&event_log.mutex);
}

static bool find_event(lcb_lock_event_kind_t kind, lcb_lock_event_t *event) {
    size_t index;
    bool found = false;

    pthread_mutex_lock(&event_log.mutex);
    for (index = 0U; index < event_log.count; index++) {
        if (event_log.events[index].kind == kind) {
            if (event != NULL) {
                *event = event_log.events[index];
            }
            found = true;
            break;
        }
    }
    pthread_mutex_unlock(&event_log.mutex);
    return found;
}

static void configure_diagnostics(void) {
    lcb_lock_diag_config_t config;

    lcb_lock_diag_default_config(&config);
    config.wait_warning_ms = 10U;
    config.wait_report_interval_ms = 1000U;
    config.detect_lock_order = true;
    config.capture_backtrace = true;
    config.fail_fast_on_deadlock = true;
    config.callback = record_event;
    config.callback_user_data = &event_log;
    EXPECT_EQ(0, lcb_lock_diag_configure(&config));
}

static int gate_init(test_gate_t *gate, unsigned int target) {
    int error;

    memset(gate, 0, sizeof(*gate));
    gate->target = target;
    error = pthread_mutex_init(&gate->mutex, NULL);
    if (error != 0) {
        return error;
    }
    error = pthread_cond_init(&gate->condition, NULL);
    if (error != 0) {
        pthread_mutex_destroy(&gate->mutex);
        return error;
    }
    return 0;
}

static void gate_wait(test_gate_t *gate) {
    pthread_mutex_lock(&gate->mutex);
    gate->arrived++;
    if (gate->arrived == gate->target) {
        pthread_cond_broadcast(&gate->condition);
    }
    while (gate->arrived < gate->target) {
        pthread_cond_wait(&gate->condition, &gate->mutex);
    }
    pthread_mutex_unlock(&gate->mutex);
}

static void gate_destroy(test_gate_t *gate) {
    pthread_cond_destroy(&gate->condition);
    pthread_mutex_destroy(&gate->mutex);
}

static void *run_cycle_thread(void *argument) {
    cycle_context_t *context = argument;

    lcb_lock_diag_set_thread_name("cycle-worker");
    if (lcb_diag_mutex_lock(context->held, LCB_WAIT_FOREVER) != 0) {
        context->wanted_result = EINVAL;
        return NULL;
    }
    gate_wait(context->gate);
    context->wanted_result = lcb_diag_mutex_lock(context->wanted, 500);
    if (context->wanted_result == 0) {
        lcb_diag_mutex_unlock(context->wanted);
    }
    lcb_diag_mutex_unlock(context->held);
    return NULL;
}

static void *run_mutex_waiter(void *argument) {
    waiter_context_t *context = argument;

    lcb_lock_diag_set_thread_name("mutex-waiter");
    atomic_store(&context->started, true);
    context->result = lcb_diag_mutex_lock(context->mutex, context->timeout_ms);
    if (context->result == 0) {
        lcb_diag_mutex_unlock(context->mutex);
    }
    return NULL;
}

static void *run_reader(void *argument) {
    reader_context_t *context = argument;

    context->result = lcb_diag_rwlock_read_lock(context->rwlock, LCB_WAIT_FOREVER);
    if (context->result == 0) {
        lcb_diag_rwlock_unlock(context->rwlock);
    }
    return NULL;
}

static void *run_foreign_unlock(void *argument) {
    unlock_context_t *context = argument;

    context->result = lcb_diag_mutex_unlock(context->mutex);
    return NULL;
}

static void *exit_while_holding(void *argument) {
    lcb_diag_mutex_t *mutex = argument;

    lcb_lock_diag_set_thread_name("exited-holder");
    lcb_diag_mutex_lock(mutex, LCB_WAIT_FOREVER);
    return NULL;
}

static void *run_writer(void *argument) {
    writer_context_t *context = argument;

    lcb_lock_diag_set_thread_name("rw-writer");
    atomic_store(&context->started, true);
    context->result = lcb_diag_rwlock_write_lock(context->rwlock, 500);
    if (context->result == 0) {
        lcb_diag_rwlock_unlock(context->rwlock);
    }
    return NULL;
}

static int guarded_increment(lcb_diag_mutex_t *mutex, int *value) {
    LCB_DIAG_MUTEX_GUARD(guard, mutex, LCB_WAIT_FOREVER);

    if (guard.error != 0) {
        return guard.error;
    }
    (*value)++;
    return 0;
}

static void test_validation_and_scope_guard(void) {
    lcb_diag_mutex_t *mutex = NULL;
    lcb_diag_rwlock_t *rwlock = NULL;
    lcb_lock_diag_config_t invalid_config;
    char long_name[LCB_LOCK_NAME_MAX + 1U];
    int value = 0;

    memset(long_name, 'x', sizeof(long_name));
    long_name[sizeof(long_name) - 1U] = '\0';
    lcb_lock_diag_default_config(&invalid_config);
    invalid_config.wait_report_interval_ms = 0U;
    EXPECT_EQ(EINVAL, lcb_lock_diag_configure(NULL));
    EXPECT_EQ(EINVAL, lcb_lock_diag_configure(&invalid_config));
    EXPECT_EQ(EINVAL, lcb_lock_diag_snapshot(NULL, 1U, NULL));
    EXPECT_EQ(EINVAL, lcb_lock_diag_set_thread_name(NULL));
    EXPECT_EQ(ERANGE, lcb_lock_diag_set_thread_name(long_name));
    EXPECT_EQ(EINVAL, lcb_diag_mutex_create(NULL, &mutex));
    EXPECT_EQ(EINVAL, lcb_diag_mutex_create("", &mutex));
    EXPECT_EQ(ENAMETOOLONG, lcb_diag_mutex_create(long_name, &mutex));
    EXPECT_EQ(EINVAL, lcb_diag_mutex_create("mutex", NULL));
    EXPECT_EQ(EINVAL, lcb_diag_mutex_lock(NULL, 0));
    EXPECT_EQ(EINVAL, lcb_diag_mutex_unlock(NULL));
    EXPECT_EQ(EINVAL, lcb_diag_mutex_destroy(NULL));
    EXPECT_EQ(EINVAL, lcb_diag_rwlock_create(NULL, &rwlock));
    EXPECT_EQ(EINVAL, lcb_diag_rwlock_create("rwlock", NULL));
    EXPECT_EQ(EINVAL, lcb_diag_rwlock_read_lock(NULL, 0));
    EXPECT_EQ(EINVAL, lcb_diag_rwlock_write_lock(NULL, 0));
    EXPECT_EQ(EINVAL, lcb_diag_rwlock_unlock(NULL));
    EXPECT_EQ(EINVAL, lcb_diag_rwlock_destroy(NULL));
    EXPECT_EQ(0, lcb_diag_mutex_create("guarded-state", &mutex));
    EXPECT_EQ(EINVAL, lcb_diag_mutex_lock(mutex, -2));
    EXPECT_EQ(0, guarded_increment(mutex, &value));
    EXPECT_EQ(1, value);
    EXPECT_EQ(0, lcb_diag_mutex_lock(mutex, 0));
    EXPECT_EQ(0, lcb_diag_mutex_unlock(mutex));
    EXPECT_EQ(0, lcb_diag_mutex_destroy(mutex));
}

static void test_misuse_busy_destroy_and_timeout(void) {
    lcb_diag_mutex_t *mutex = NULL;
    unlock_context_t unlock_context = {0};
    waiter_context_t waiter_context = {0};
    pthread_t worker;
    lcb_lock_event_t event = {0};

    clear_events();
    EXPECT_EQ(0, lcb_diag_mutex_create("misuse-lock", &mutex));
    EXPECT_EQ(0, lcb_diag_mutex_lock(mutex, LCB_WAIT_FOREVER));
    EXPECT_EQ(EBUSY, lcb_diag_mutex_destroy(mutex));
    EXPECT_EQ(EDEADLK, lcb_diag_mutex_lock(mutex, 0));

    unlock_context.mutex = mutex;
    EXPECT_EQ(0, pthread_create(&worker, NULL, run_foreign_unlock, &unlock_context));
    EXPECT_EQ(0, pthread_join(worker, NULL));
    EXPECT_EQ(EPERM, unlock_context.result);
    EXPECT_TRUE(find_event(LCB_LOCK_EVENT_MISUSE, &event));

    waiter_context.mutex = mutex;
    waiter_context.timeout_ms = 0;
    atomic_init(&waiter_context.started, false);
    EXPECT_EQ(0, pthread_create(&worker, NULL, run_mutex_waiter, &waiter_context));
    EXPECT_EQ(0, pthread_join(worker, NULL));
    EXPECT_EQ(EAGAIN, waiter_context.result);

    waiter_context.timeout_ms = 20;
    atomic_store(&waiter_context.started, false);
    EXPECT_EQ(0, pthread_create(&worker, NULL, run_mutex_waiter, &waiter_context));
    EXPECT_EQ(0, pthread_join(worker, NULL));
    EXPECT_EQ(ETIMEDOUT, waiter_context.result);
    EXPECT_EQ(0, lcb_diag_mutex_unlock(mutex));
    EXPECT_EQ(0, lcb_diag_mutex_destroy(mutex));
}

static void test_snapshot_reports_owner_and_context(void) {
    lcb_diag_mutex_t *mutex = NULL;
    lcb_lock_thread_snapshot_t snapshots[4] = {0};
    size_t thread_count = 0U;
    size_t index;
    bool found = false;

    EXPECT_EQ(0, lcb_lock_diag_set_thread_name("snapshot-main"));
    EXPECT_EQ(0, lcb_diag_mutex_create("snapshot-lock", &mutex));
    EXPECT_EQ(0, lcb_diag_mutex_lock(mutex, LCB_WAIT_FOREVER));
    EXPECT_EQ(0, lcb_lock_diag_snapshot(snapshots, 4U, &thread_count));
    for (index = 0U; index < thread_count && index < 4U; index++) {
        if (snapshots[index].held_count > 0U &&
            strcmp(snapshots[index].held[0].lock_name, "snapshot-lock") == 0) {
            found = true;
            EXPECT_TRUE(strcmp(snapshots[index].thread_name, "snapshot-main") == 0);
            EXPECT_TRUE(snapshots[index].held[0].acquired_at.line > 0U);
            EXPECT_TRUE(snapshots[index].held[0].acquired_at.file != NULL);
        }
    }
    EXPECT_TRUE(found);
    EXPECT_EQ(0, lcb_diag_mutex_unlock(mutex));
    EXPECT_EQ(0, lcb_diag_mutex_destroy(mutex));
}

static void test_exited_owner_context_survives_in_child(void) {
    pid_t child = fork();
    int status = 0;

    EXPECT_TRUE(child >= 0);
    if (child == 0) {
        lcb_diag_mutex_t *mutex = NULL;
        lcb_lock_thread_snapshot_t snapshots[4] = {0};
        pthread_t holder;
        size_t thread_count = 0U;
        size_t index;
        bool found = false;

        if (lcb_diag_mutex_create("abandoned-lock", &mutex) != 0 ||
            pthread_create(&holder, NULL, exit_while_holding, mutex) != 0 ||
            pthread_join(holder, NULL) != 0 ||
            lcb_lock_diag_snapshot(snapshots, 4U, &thread_count) != 0) {
            _exit(2);
        }
        for (index = 0U; index < thread_count && index < 4U; index++) {
            if (snapshots[index].thread_exited && snapshots[index].held_count == 1U &&
                strcmp(snapshots[index].held[0].lock_name, "abandoned-lock") == 0) {
                found = true;
            }
        }
        _exit(found ? 0 : 3);
    }
    if (child > 0) {
        EXPECT_EQ(child, waitpid(child, &status, 0));
        EXPECT_TRUE(WIFEXITED(status));
        EXPECT_EQ(0, WEXITSTATUS(status));
    }
}

static void test_long_wait_reports_holder_and_backtrace(void) {
    lcb_diag_mutex_t *mutex = NULL;
    waiter_context_t context = {0};
    pthread_t waiter;
    lcb_lock_event_t event = {0};
    size_t snapshots_needed = 0U;

    clear_events();
    EXPECT_EQ(0, lcb_diag_mutex_create("contended-lock", &mutex));
    EXPECT_EQ(0, lcb_diag_mutex_lock(mutex, LCB_WAIT_FOREVER));
    context.mutex = mutex;
    context.timeout_ms = 500;
    atomic_init(&context.started, false);
    EXPECT_EQ(0, pthread_create(&waiter, NULL, run_mutex_waiter, &context));
    while (!atomic_load(&context.started)) {
        sleep_ms(1);
    }
    sleep_ms(30);
    {
        lcb_lock_thread_snapshot_t too_small[1];

        EXPECT_EQ(ENOSPC, lcb_lock_diag_snapshot(too_small, 1U, &snapshots_needed));
    }
    EXPECT_EQ(0, lcb_lock_diag_snapshot(NULL, 0U, &snapshots_needed));
    EXPECT_TRUE(snapshots_needed >= 2U);
    EXPECT_EQ(0, lcb_diag_mutex_unlock(mutex));
    EXPECT_EQ(0, pthread_join(waiter, NULL));
    EXPECT_EQ(0, context.result);
    EXPECT_TRUE(find_event(LCB_LOCK_EVENT_WAIT_LONG, &event));
    EXPECT_TRUE(event.waited_ms >= 10U);
    EXPECT_TRUE(event.chain_size >= 2U);
    EXPECT_TRUE(strcmp(event.chain[0].lock_name, "contended-lock") == 0);
    EXPECT_TRUE(event.chain[0].site.line > 0U);
    EXPECT_TRUE(event.chain[1].thread_id != event.chain[0].thread_id);
    EXPECT_TRUE(event.backtrace_size > 0U);
    EXPECT_EQ(0, lcb_diag_mutex_destroy(mutex));
}

static void test_actual_deadlock_cycle_fails_fast(void) {
    lcb_diag_mutex_t *first = NULL;
    lcb_diag_mutex_t *second = NULL;
    test_gate_t gate;
    cycle_context_t contexts[2] = {0};
    pthread_t threads[2];
    lcb_lock_event_t event = {0};

    clear_events();
    EXPECT_EQ(0, gate_init(&gate, 2U));
    EXPECT_EQ(0, lcb_diag_mutex_create("cycle-a", &first));
    EXPECT_EQ(0, lcb_diag_mutex_create("cycle-b", &second));
    contexts[0].held = first;
    contexts[0].wanted = second;
    contexts[0].gate = &gate;
    contexts[1].held = second;
    contexts[1].wanted = first;
    contexts[1].gate = &gate;
    EXPECT_EQ(0, pthread_create(&threads[0], NULL, run_cycle_thread, &contexts[0]));
    EXPECT_EQ(0, pthread_create(&threads[1], NULL, run_cycle_thread, &contexts[1]));
    EXPECT_EQ(0, pthread_join(threads[0], NULL));
    EXPECT_EQ(0, pthread_join(threads[1], NULL));
    EXPECT_TRUE(contexts[0].wanted_result == EDEADLK ||
                contexts[1].wanted_result == EDEADLK);
    EXPECT_TRUE(find_event(LCB_LOCK_EVENT_DEADLOCK_CYCLE, &event));
    EXPECT_TRUE(event.chain_size >= 2U);
    EXPECT_TRUE(event.chain[0].site.line > 0U);
    EXPECT_EQ(0, lcb_diag_mutex_destroy(first));
    EXPECT_EQ(0, lcb_diag_mutex_destroy(second));
    gate_destroy(&gate);
}

static void test_lock_order_inversion_is_reported(void) {
    lcb_diag_mutex_t *first = NULL;
    lcb_diag_mutex_t *second = NULL;
    lcb_lock_event_t event = {0};

    clear_events();
    EXPECT_EQ(0, lcb_diag_mutex_create("order-a", &first));
    EXPECT_EQ(0, lcb_diag_mutex_create("order-b", &second));
    EXPECT_EQ(0, lcb_diag_mutex_lock(first, LCB_WAIT_FOREVER));
    EXPECT_EQ(0, lcb_diag_mutex_lock(second, LCB_WAIT_FOREVER));
    EXPECT_EQ(0, lcb_diag_mutex_unlock(second));
    EXPECT_EQ(0, lcb_diag_mutex_unlock(first));

    EXPECT_EQ(0, lcb_diag_mutex_lock(second, LCB_WAIT_FOREVER));
    EXPECT_EQ(0, lcb_diag_mutex_lock(first, LCB_WAIT_FOREVER));
    EXPECT_EQ(0, lcb_diag_mutex_unlock(first));
    EXPECT_EQ(0, lcb_diag_mutex_unlock(second));
    EXPECT_TRUE(find_event(LCB_LOCK_EVENT_ORDER_INVERSION, &event));
    EXPECT_TRUE(event.chain_size >= 2U);
    EXPECT_TRUE(strcmp(event.chain[0].lock_name, "order-b") == 0);
    EXPECT_TRUE(strcmp(event.chain[1].lock_name, "order-a") == 0);
    EXPECT_EQ(0, lcb_diag_mutex_destroy(first));
    EXPECT_EQ(0, lcb_diag_mutex_destroy(second));
}

static void test_rwlock_readers_and_waiting_writer(void) {
    lcb_diag_rwlock_t *rwlock = NULL;
    writer_context_t context = {0};
    reader_context_t reader_context = {0};
    pthread_t reader;
    pthread_t writer;
    lcb_lock_event_t event = {0};

    clear_events();
    EXPECT_EQ(0, lcb_diag_rwlock_create("record-index", &rwlock));
    EXPECT_EQ(0, lcb_diag_rwlock_read_lock(rwlock, LCB_WAIT_FOREVER));
    EXPECT_EQ(EBUSY, lcb_diag_rwlock_destroy(rwlock));
    EXPECT_EQ(EDEADLK, lcb_diag_rwlock_write_lock(rwlock, LCB_WAIT_FOREVER));
    reader_context.rwlock = rwlock;
    EXPECT_EQ(0, pthread_create(&reader, NULL, run_reader, &reader_context));
    EXPECT_EQ(0, pthread_join(reader, NULL));
    EXPECT_EQ(0, reader_context.result);
    context.rwlock = rwlock;
    atomic_init(&context.started, false);
    EXPECT_EQ(0, pthread_create(&writer, NULL, run_writer, &context));
    while (!atomic_load(&context.started)) {
        sleep_ms(1);
    }
    sleep_ms(30);
    EXPECT_EQ(0, lcb_diag_rwlock_unlock(rwlock));
    EXPECT_EQ(0, pthread_join(writer, NULL));
    EXPECT_EQ(0, context.result);
    EXPECT_TRUE(find_event(LCB_LOCK_EVENT_WAIT_LONG, &event));
    EXPECT_TRUE(strcmp(event.chain[0].lock_name, "record-index") == 0);
    EXPECT_EQ(LCB_LOCK_MODE_WRITE, event.chain[0].mode);
    EXPECT_EQ(0, lcb_diag_rwlock_destroy(rwlock));
}

int main(void) {
    configure_diagnostics();
    test_validation_and_scope_guard();
    test_misuse_busy_destroy_and_timeout();
    test_snapshot_reports_owner_and_context();
    test_exited_owner_context_survives_in_child();
    test_long_wait_reports_holder_and_backtrace();
    test_actual_deadlock_cycle_fails_fast();
    test_lock_order_inversion_is_reported();
    test_rwlock_readers_and_waiting_writer();
    return test_result();
}
