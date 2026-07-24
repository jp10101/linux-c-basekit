#include "lcb/lock_diag.h"

#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum {
    DEFAULT_ITERATIONS = 250000,
    DEFAULT_THREAD_COUNT = 4,
    DEFAULT_REPETITIONS = 3,
    MAX_ITERATIONS = 1000000000,
    MAX_THREAD_COUNT = 64,
    MAX_REPETITIONS = 9
};

typedef enum { BACKEND_PTHREAD, BACKEND_LCB } lock_backend_t;

typedef enum { LAYOUT_SHARED, LAYOUT_INDEPENDENT } lock_layout_t;

/*
 * 独立锁场景必须避免两个 pthread_mutex_t 落在同一条缓存行中，否则测到的主要是
 * false sharing，而不是锁封装本身的成本。_Alignas 会让数组中的每个元素按缓存行
 * 对齐，结构体大小也会向该对齐值取整。
 */
typedef struct {
    _Alignas(64) pthread_mutex_t mutex;
} raw_lock_slot_t;

typedef struct {
    _Alignas(64) uint64_t value;
} counter_slot_t;

typedef struct {
    const char *name;
    lock_backend_t backend;
    lock_layout_t layout;
    bool detect_lock_order;
    size_t thread_count;
    uint64_t iterations;
} benchmark_case_t;

typedef struct {
    benchmark_case_t definition;
    raw_lock_slot_t *raw_locks;
    lcb_diag_mutex_t **diagnostic_locks;
    counter_slot_t *counters;
    atomic_size_t ready_count;
    atomic_bool start;
    atomic_bool abort;
    atomic_int first_error;
} benchmark_context_t;

typedef struct {
    benchmark_context_t *context;
    size_t thread_index;
} worker_argument_t;

typedef struct {
    double nanoseconds_per_operation;
    double operations_per_second;
} benchmark_result_t;

static int monotonic_raw_now(struct timespec *time_value) {
    if (clock_gettime(CLOCK_MONOTONIC_RAW, time_value) != 0) {
        return errno;
    }
    return 0;
}

static uint64_t nanoseconds_between(const struct timespec *start,
                                    const struct timespec *end) {
    int64_t seconds = (int64_t)end->tv_sec - (int64_t)start->tv_sec;
    int64_t nanoseconds = (int64_t)end->tv_nsec - (int64_t)start->tv_nsec;

    if (nanoseconds < 0) {
        seconds--;
        nanoseconds += 1000000000LL;
    }
    return (uint64_t)seconds * 1000000000U + (uint64_t)nanoseconds;
}

static void record_first_error(benchmark_context_t *context, int error) {
    int expected = 0;

    atomic_compare_exchange_strong(&context->first_error, &expected, error);
}

static void *run_worker(void *argument) {
    worker_argument_t *worker = argument;
    benchmark_context_t *context = worker->context;
    size_t lock_index =
        context->definition.layout == LAYOUT_SHARED ? 0U : worker->thread_index;
    uint64_t iteration;
    char thread_name[LCB_LOCK_THREAD_NAME_MAX];

    /*
     * 线程创建、TLS 元数据初始化和线程命名都在计时区间外完成。这样结果只包含
     * lock/unlock 与临界区内一次自增，不会把一次性启动成本算进每次加解锁。
     */
    snprintf(thread_name, sizeof(thread_name), "bench-%02zu", worker->thread_index);
    if (context->definition.backend == BACKEND_LCB) {
        int error = lcb_lock_diag_set_thread_name(thread_name);

        if (error != 0) {
            record_first_error(context, error);
        }
    }
    atomic_fetch_add_explicit(&context->ready_count, 1U, memory_order_release);
    while (!atomic_load_explicit(&context->start, memory_order_acquire)) {
        sched_yield();
    }
    if (atomic_load_explicit(&context->abort, memory_order_relaxed)) {
        return NULL;
    }

    for (iteration = 0U; iteration < context->definition.iterations; iteration++) {
        int error;

        if (context->definition.backend == BACKEND_PTHREAD) {
            error = pthread_mutex_lock(&context->raw_locks[lock_index].mutex);
        } else {
            error = lcb_diag_mutex_lock(context->diagnostic_locks[lock_index],
                                        LCB_WAIT_FOREVER);
        }
        if (error != 0) {
            record_first_error(context, error);
            return NULL;
        }

        context->counters[lock_index].value++;

        if (context->definition.backend == BACKEND_PTHREAD) {
            error = pthread_mutex_unlock(&context->raw_locks[lock_index].mutex);
        } else {
            error = lcb_diag_mutex_unlock(context->diagnostic_locks[lock_index]);
        }
        if (error != 0) {
            record_first_error(context, error);
            return NULL;
        }
    }
    return NULL;
}

static void destroy_case_locks(benchmark_context_t *context,
                               size_t initialized_lock_count) {
    size_t index;

    for (index = 0U; index < initialized_lock_count; index++) {
        if (context->definition.backend == BACKEND_PTHREAD) {
            pthread_mutex_destroy(&context->raw_locks[index].mutex);
        } else if (context->diagnostic_locks[index] != NULL) {
            lcb_diag_mutex_destroy(context->diagnostic_locks[index]);
        }
    }
}

static int initialize_case_locks(benchmark_context_t *context, size_t lock_count,
                                 size_t *initialized_lock_count) {
    lcb_lock_diag_config_t config;
    size_t index;

    *initialized_lock_count = 0U;
    if (context->definition.backend == BACKEND_LCB) {
        /*
         * 基准关闭日志、长等待事件和 backtrace，避免终端 I/O 污染结果。锁顺序检测
         * 是否开启由具体 case 决定，因此可以单独看这项功能的增量成本。
         */
        lcb_lock_diag_default_config(&config);
        config.wait_warning_ms = 0U;
        config.detect_lock_order = context->definition.detect_lock_order;
        config.capture_backtrace = false;
        config.callback = NULL;
        if (lcb_lock_diag_configure(&config) != 0) {
            return EINVAL;
        }
    }

    for (index = 0U; index < lock_count; index++) {
        int error;

        if (context->definition.backend == BACKEND_PTHREAD) {
            error = pthread_mutex_init(&context->raw_locks[index].mutex, NULL);
        } else {
            char lock_name[LCB_LOCK_NAME_MAX];

            snprintf(lock_name, sizeof(lock_name), "benchmark-%zu", index);
            error = lcb_diag_mutex_create(lock_name, &context->diagnostic_locks[index]);
        }
        if (error != 0) {
            return error;
        }
        (*initialized_lock_count)++;
    }
    return 0;
}

static int validate_counters(const benchmark_context_t *context) {
    uint64_t actual = 0U;
    uint64_t expected =
        (uint64_t)context->definition.thread_count * context->definition.iterations;
    size_t lock_count = context->definition.layout == LAYOUT_SHARED
                            ? 1U
                            : context->definition.thread_count;
    size_t index;

    for (index = 0U; index < lock_count; index++) {
        actual += context->counters[index].value;
    }
    return actual == expected ? 0 : EIO;
}

static int run_once(const benchmark_case_t *definition, benchmark_result_t *result) {
    benchmark_context_t context = {
        .definition = *definition,
    };
    size_t lock_count =
        definition->layout == LAYOUT_SHARED ? 1U : definition->thread_count;
    pthread_t *threads = NULL;
    worker_argument_t *arguments = NULL;
    size_t initialized_lock_count = 0U;
    size_t created_thread_count = 0U;
    size_t index;
    struct timespec start;
    struct timespec end;
    uint64_t elapsed_ns;
    uint64_t total_operations;
    int error = 0;

    context.raw_locks = calloc(lock_count, sizeof(*context.raw_locks));
    context.diagnostic_locks = calloc(lock_count, sizeof(*context.diagnostic_locks));
    context.counters = calloc(lock_count, sizeof(*context.counters));
    threads = calloc(definition->thread_count, sizeof(*threads));
    arguments = calloc(definition->thread_count, sizeof(*arguments));
    if (context.raw_locks == NULL || context.diagnostic_locks == NULL ||
        context.counters == NULL || threads == NULL || arguments == NULL) {
        error = ENOMEM;
        goto cleanup;
    }
    atomic_init(&context.ready_count, 0U);
    atomic_init(&context.start, false);
    atomic_init(&context.abort, false);
    atomic_init(&context.first_error, 0);

    error = initialize_case_locks(&context, lock_count, &initialized_lock_count);
    if (error != 0) {
        goto cleanup;
    }
    for (index = 0U; index < definition->thread_count; index++) {
        arguments[index].context = &context;
        arguments[index].thread_index = index;
        error = pthread_create(&threads[index], NULL, run_worker, &arguments[index]);
        if (error != 0) {
            atomic_store(&context.abort, true);
            break;
        }
        created_thread_count++;
    }
    if (error != 0) {
        atomic_store_explicit(&context.start, true, memory_order_release);
        goto join_threads;
    }

    while (atomic_load_explicit(&context.ready_count, memory_order_acquire) <
           definition->thread_count) {
        sched_yield();
    }
    error = monotonic_raw_now(&start);
    if (error != 0) {
        atomic_store(&context.abort, true);
    }
    atomic_store_explicit(&context.start, true, memory_order_release);

join_threads:
    for (index = 0U; index < created_thread_count; index++) {
        int join_error = pthread_join(threads[index], NULL);

        if (error == 0 && join_error != 0) {
            error = join_error;
        }
    }
    if (error != 0) {
        goto cleanup;
    }
    error = monotonic_raw_now(&end);
    if (error != 0) {
        goto cleanup;
    }
    error = atomic_load(&context.first_error);
    if (error == 0) {
        error = validate_counters(&context);
    }
    if (error != 0) {
        goto cleanup;
    }

    elapsed_ns = nanoseconds_between(&start, &end);
    total_operations = (uint64_t)definition->thread_count * definition->iterations;
    result->nanoseconds_per_operation = (double)elapsed_ns / (double)total_operations;
    result->operations_per_second =
        (double)total_operations * 1000000000.0 / (double)elapsed_ns;

cleanup:
    destroy_case_locks(&context, initialized_lock_count);
    free(arguments);
    free(threads);
    free(context.counters);
    free(context.diagnostic_locks);
    free(context.raw_locks);
    return error;
}

static int compare_double(const void *left, const void *right) {
    double left_value = *(const double *)left;
    double right_value = *(const double *)right;

    if (left_value < right_value) {
        return -1;
    }
    if (left_value > right_value) {
        return 1;
    }
    return 0;
}

static int run_median(const benchmark_case_t *definition, size_t repetitions,
                      benchmark_result_t *result) {
    double samples[MAX_REPETITIONS] = {0};
    size_t index;

    for (index = 0U; index < repetitions; index++) {
        benchmark_result_t sample = {0};
        int error = run_once(definition, &sample);

        if (error != 0) {
            return error;
        }
        samples[index] = sample.nanoseconds_per_operation;
    }
    qsort(samples, repetitions, sizeof(samples[0]), compare_double);
    result->nanoseconds_per_operation = samples[repetitions / 2U];
    result->operations_per_second = 1000000000.0 / result->nanoseconds_per_operation;
    return 0;
}

static int parse_positive_size(const char *text, size_t maximum, size_t *value) {
    char *end = NULL;
    unsigned long long parsed;

    errno = 0;
    parsed = strtoull(text, &end, 10);
    if (errno != 0 || end == text || *end != '\0' || parsed == 0U || parsed > maximum) {
        return EINVAL;
    }
    *value = (size_t)parsed;
    return 0;
}

static int parse_positive_u64(const char *text, uint64_t maximum, uint64_t *value) {
    char *end = NULL;
    unsigned long long parsed;

    errno = 0;
    parsed = strtoull(text, &end, 10);
    if (errno != 0 || end == text || *end != '\0' || parsed == 0U || parsed > maximum) {
        return EINVAL;
    }
    *value = (uint64_t)parsed;
    return 0;
}

static void print_result(const benchmark_case_t *definition,
                         const benchmark_result_t *result, double baseline_ns) {
    printf("%-31s %7zu %12.2f %12.3f %10.2fx\n", definition->name,
           definition->thread_count, result->nanoseconds_per_operation,
           result->operations_per_second / 1000000.0,
           result->nanoseconds_per_operation / baseline_ns);
}

int main(int argc, char **argv) {
    uint64_t iterations = DEFAULT_ITERATIONS;
    size_t thread_count = DEFAULT_THREAD_COUNT;
    size_t repetitions = DEFAULT_REPETITIONS;
    benchmark_case_t cases[] = {
        {"pthread / single", BACKEND_PTHREAD, LAYOUT_SHARED, false, 1U, 0U},
        {"lcb / single / order-off", BACKEND_LCB, LAYOUT_SHARED, false, 1U, 0U},
        {"lcb / single / order-on", BACKEND_LCB, LAYOUT_SHARED, true, 1U, 0U},
        {"pthread / shared", BACKEND_PTHREAD, LAYOUT_SHARED, false, 0U, 0U},
        {"lcb / shared / order-off", BACKEND_LCB, LAYOUT_SHARED, false, 0U, 0U},
        {"pthread / independent", BACKEND_PTHREAD, LAYOUT_INDEPENDENT, false, 0U, 0U},
        {"lcb / independent / order-off", BACKEND_LCB, LAYOUT_INDEPENDENT, false, 0U,
         0U},
    };
    benchmark_result_t results[sizeof(cases) / sizeof(cases[0])] = {0};
    size_t case_count = sizeof(cases) / sizeof(cases[0]);
    size_t index;

    if (argc > 4 ||
        (argc > 1 && parse_positive_u64(argv[1], MAX_ITERATIONS, &iterations) != 0) ||
        (argc > 2 &&
         parse_positive_size(argv[2], MAX_THREAD_COUNT, &thread_count) != 0) ||
        (argc > 3 &&
         parse_positive_size(argv[3], MAX_REPETITIONS, &repetitions) != 0)) {
        fprintf(stderr,
                "usage: %s [iterations-per-thread<=%d] [threads<=%d] "
                "[repetitions<=%d]\n",
                argv[0], MAX_ITERATIONS, MAX_THREAD_COUNT, MAX_REPETITIONS);
        return 2;
    }

    for (index = 0U; index < case_count; index++) {
        int error;

        cases[index].iterations = iterations;
        if (cases[index].thread_count == 0U) {
            cases[index].thread_count = thread_count;
        }
        error = run_median(&cases[index], repetitions, &results[index]);
        if (error != 0) {
            fprintf(stderr, "benchmark '%s' failed: %s\n", cases[index].name,
                    strerror(error));
            return 1;
        }
    }

    printf("iterations/thread=%llu, threads=%zu, repetitions=%zu (median)\n",
           (unsigned long long)iterations, thread_count, repetitions);
    printf("%-31s %7s %12s %12s %10s\n", "case", "threads", "ns/lock-pair", "M pairs/s",
           "vs raw");
    for (index = 0U; index < case_count; index++) {
        double baseline;

        if (index <= 2U) {
            baseline = results[0].nanoseconds_per_operation;
        } else if (index <= 4U) {
            baseline = results[3].nanoseconds_per_operation;
        } else {
            baseline = results[5].nanoseconds_per_operation;
        }
        print_result(&cases[index], &results[index], baseline);
    }
    return 0;
}
