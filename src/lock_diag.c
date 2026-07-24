#include "lcb/lock_diag.h"

#include <errno.h>
#include <execinfo.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

enum { INITIAL_HELD_CAPACITY = 8, WAIT_POLL_MAX_MS = 100, DEADLOCK_SCAN_MAX = 64 };

typedef struct lcb_lock_metadata lcb_lock_metadata_t;
typedef struct lcb_thread_state lcb_thread_state_t;

/*
 * 运行时模型包含两类有向边：
 *   1. 实时等待图：线程 -> 等待锁 -> 冲突持有线程，用于确认已经形成的死锁环；
 *   2. 历史顺序图：持有 A 时成功获得 B，就记录 A -> B，用于提前发现顺序反转。
 * 两张图都由 registry.mutex 保护；业务锁本身永远不能充当诊断元数据锁。
 */
typedef struct {
    lcb_lock_metadata_t *lock;
    lcb_lock_mode_t mode;
    lcb_lock_site_t site;
    struct timespec acquired_at;
} lcb_held_lock_t;

struct lcb_lock_metadata {
    uint64_t id;
    lcb_lock_kind_t kind;
    char name[LCB_LOCK_NAME_MAX];
    lcb_lock_metadata_t *next;
};

struct lcb_diag_mutex {
    pthread_mutex_t native;
    lcb_lock_metadata_t metadata;
};

struct lcb_diag_rwlock {
    pthread_rwlock_t native;
    lcb_lock_metadata_t metadata;
};

/*
 * 每个参与诊断的线程拥有一份 TLS 状态。held 数组只记录该线程当前持有的封装锁，
 * waiting_* 同一时刻最多描述一条等待边。这样沿“等待锁的冲突持有者”递归即可
 * 构建 wait-for graph，而不需要解析 pthread 的私有内部结构。
 */
struct lcb_thread_state {
    pthread_t pthread_id;
    uint64_t thread_id;
    char name[LCB_LOCK_THREAD_NAME_MAX];
    bool exited;
    bool waiting;
    lcb_lock_metadata_t *waiting_lock;
    lcb_lock_mode_t waiting_mode;
    lcb_lock_site_t waiting_site;
    struct timespec waiting_since;
    size_t waiting_backtrace_size;
    void *waiting_backtrace[LCB_LOCK_BACKTRACE_MAX];
    lcb_held_lock_t *held;
    size_t held_count;
    size_t held_capacity;
    lcb_thread_state_t *next;
};

typedef struct lcb_order_edge {
    lcb_lock_metadata_t *from;
    lcb_lock_metadata_t *to;
    struct lcb_order_edge *next;
} lcb_order_edge_t;

/*
 * 注册表锁只保护短小的内存元数据操作。事件回调、符号解析以及原生锁的阻塞等待
 * 都必须在释放它之后进行，否则诊断库本身可能成为全局死锁源。
 */
typedef struct {
    pthread_mutex_t mutex;
    pthread_key_t thread_key;
    pthread_once_t thread_key_once;
    int thread_key_error;
    uint64_t next_lock_id;
    uint64_t next_event_sequence;
    lcb_lock_diag_config_t config;
    lcb_lock_metadata_t *locks;
    lcb_thread_state_t *threads;
    lcb_order_edge_t *order_edges;
} lcb_lock_registry_t;

typedef int (*lcb_try_lock_fn)(void *native);
typedef int (*lcb_timed_lock_fn)(void *native, const struct timespec *deadline);

static lcb_lock_registry_t registry = {
    .mutex = PTHREAD_MUTEX_INITIALIZER,
    .thread_key_once = PTHREAD_ONCE_INIT,
    .next_lock_id = 1U,
    .next_event_sequence = 1U,
    .config =
        {
            .wait_warning_ms = 1000U,
            .wait_report_interval_ms = 5000U,
            .detect_lock_order = true,
            .capture_backtrace = false,
            .fail_fast_on_deadlock = false,
            .callback = lcb_lock_diag_log_event,
            .callback_user_data = NULL,
        },
};

static void thread_state_destroy(void *value);
static void clear_waiting_locked(lcb_thread_state_t *thread);

static void initialize_thread_key(void) {
    registry.thread_key_error =
        pthread_key_create(&registry.thread_key, thread_state_destroy);
}

static uint64_t current_thread_id(void) {
    return (uint64_t)syscall(SYS_gettid);
}

static int monotonic_now(struct timespec *now) {
    if (clock_gettime(CLOCK_MONOTONIC, now) != 0) {
        return errno;
    }
    return 0;
}

/*
 * 等待时长使用 CLOCK_MONOTONIC，避免系统时间校准导致时长倒退；pthread 的
 * timedlock API 接收 CLOCK_REALTIME 绝对时间，因此每个短等待片段单独换算 deadline。
 */
static uint64_t elapsed_ms(const struct timespec *start, const struct timespec *end) {
    int64_t seconds = (int64_t)end->tv_sec - (int64_t)start->tv_sec;
    int64_t nanoseconds = (int64_t)end->tv_nsec - (int64_t)start->tv_nsec;
    int64_t total;

    if (nanoseconds < 0) {
        seconds--;
        nanoseconds += 1000000000LL;
    }
    if (seconds < 0) {
        return 0U;
    }
    if (seconds > INT64_MAX / 1000LL) {
        return UINT64_MAX;
    }
    total = seconds * 1000LL + nanoseconds / 1000000LL;
    return total < 0 ? 0U : (uint64_t)total;
}

static void realtime_deadline_after(uint64_t milliseconds, struct timespec *deadline) {
    uint64_t seconds;
    uint64_t nanoseconds;

    clock_gettime(CLOCK_REALTIME, deadline);
    seconds = milliseconds / 1000U;
    nanoseconds = (milliseconds % 1000U) * 1000000U;
    deadline->tv_sec += (time_t)seconds;
    deadline->tv_nsec += (long)nanoseconds;
    if (deadline->tv_nsec >= 1000000000L) {
        deadline->tv_sec++;
        deadline->tv_nsec -= 1000000000L;
    }
}

static void copy_string(char *destination, size_t capacity, const char *source) {
    if (capacity == 0U) {
        return;
    }
    if (source == NULL) {
        destination[0] = '\0';
        return;
    }
    snprintf(destination, capacity, "%s", source);
}

static void read_native_thread_name(char *name) {
    if (pthread_getname_np(pthread_self(), name, LCB_LOCK_THREAD_NAME_MAX) != 0) {
        snprintf(name, LCB_LOCK_THREAD_NAME_MAX, "tid-%" PRIu64, current_thread_id());
    }
}

static void remove_thread_state_locked(lcb_thread_state_t *state) {
    lcb_thread_state_t **cursor = &registry.threads;

    while (*cursor != NULL) {
        if (*cursor == state) {
            *cursor = state->next;
            return;
        }
        cursor = &(*cursor)->next;
    }
}

static void thread_state_destroy(void *value) {
    lcb_thread_state_t *state = value;
    bool preserve_state;

    if (state == NULL) {
        return;
    }
    pthread_mutex_lock(&registry.mutex);
    preserve_state = state->held_count > 0U;
    if (preserve_state) {
        /*
         * 线程退出不会自动释放普通 pthread mutex。此时不能销毁 TLS 记录，否则
         * 现场最重要的“最后持有者和获取位置”会消失；故意保留到进程结束。
         */
        state->exited = true;
        clear_waiting_locked(state);
    } else {
        remove_thread_state_locked(state);
    }
    pthread_mutex_unlock(&registry.mutex);
    if (preserve_state) {
        return;
    }
    free(state->held);
    free(state);
}

static lcb_thread_state_t *get_thread_state(void) {
    lcb_thread_state_t *state;

    pthread_once(&registry.thread_key_once, initialize_thread_key);
    if (registry.thread_key_error != 0) {
        return NULL;
    }
    state = pthread_getspecific(registry.thread_key);
    if (state != NULL) {
        return state;
    }

    state = calloc(1U, sizeof(*state));
    if (state == NULL) {
        return NULL;
    }
    state->held = calloc(INITIAL_HELD_CAPACITY, sizeof(*state->held));
    if (state->held == NULL) {
        free(state);
        return NULL;
    }
    state->held_capacity = INITIAL_HELD_CAPACITY;
    state->pthread_id = pthread_self();
    state->thread_id = current_thread_id();
    read_native_thread_name(state->name);
    if (pthread_setspecific(registry.thread_key, state) != 0) {
        free(state->held);
        free(state);
        return NULL;
    }

    pthread_mutex_lock(&registry.mutex);
    /* 先完成 TLS 绑定再加入全局链表，快照不会看到尚未初始化完整的线程状态。 */
    state->next = registry.threads;
    registry.threads = state;
    pthread_mutex_unlock(&registry.mutex);
    return state;
}

static int ensure_held_capacity_locked(lcb_thread_state_t *state) {
    lcb_held_lock_t *expanded;
    size_t new_capacity;

    if (state->held_count < state->held_capacity) {
        return 0;
    }
    if (state->held_capacity > SIZE_MAX / 2U) {
        return EOVERFLOW;
    }
    new_capacity = state->held_capacity * 2U;
    expanded = realloc(state->held, new_capacity * sizeof(*expanded));
    if (expanded == NULL) {
        return ENOMEM;
    }
    state->held = expanded;
    state->held_capacity = new_capacity;
    return 0;
}

static lcb_held_lock_t *find_held_lock_locked(lcb_thread_state_t *state,
                                              const lcb_lock_metadata_t *lock) {
    size_t index;

    for (index = state->held_count; index > 0U; index--) {
        if (state->held[index - 1U].lock == lock) {
            return &state->held[index - 1U];
        }
    }
    return NULL;
}

static bool modes_conflict(lcb_lock_kind_t kind, lcb_lock_mode_t requested,
                           lcb_lock_mode_t held) {
    if (kind == LCB_LOCK_KIND_MUTEX) {
        return true;
    }
    return requested == LCB_LOCK_MODE_WRITE || held == LCB_LOCK_MODE_WRITE;
}

/*
 * mutex 的任意持有者都会阻塞新请求；rwlock 只有“写请求”或“已有写持有者”时
 * 才冲突。该判断同时服务于长等待持有者列表和真实死锁环搜索。
 */
static bool thread_blocks_lock_locked(const lcb_thread_state_t *thread,
                                      const lcb_lock_metadata_t *lock,
                                      lcb_lock_mode_t requested,
                                      lcb_held_lock_t **held_lock) {
    size_t index;

    for (index = 0U; index < thread->held_count; index++) {
        if (thread->held[index].lock == lock &&
            modes_conflict(lock->kind, requested, thread->held[index].mode)) {
            if (held_lock != NULL) {
                *held_lock = &thread->held[index];
            }
            return true;
        }
    }
    return false;
}

static void fill_step(lcb_lock_event_step_t *step, const lcb_thread_state_t *thread,
                      const lcb_lock_metadata_t *lock, lcb_lock_mode_t mode,
                      lcb_lock_site_t site) {
    memset(step, 0, sizeof(*step));
    step->thread_id = thread->thread_id;
    copy_string(step->thread_name, sizeof(step->thread_name), thread->name);
    step->lock_id = lock->id;
    copy_string(step->lock_name, sizeof(step->lock_name), lock->name);
    step->lock_kind = lock->kind;
    step->mode = mode;
    step->site = site;
}

static void initialize_event_locked(lcb_lock_event_t *event, lcb_lock_event_kind_t kind,
                                    uint64_t waited_ms) {
    memset(event, 0, sizeof(*event));
    event->kind = kind;
    event->sequence = registry.next_event_sequence++;
    event->waited_ms = waited_ms;
}

static bool append_step(lcb_lock_event_t *event, const lcb_thread_state_t *thread,
                        const lcb_lock_metadata_t *lock, lcb_lock_mode_t mode,
                        lcb_lock_site_t site) {
    if (event->chain_size >= LCB_LOCK_EVENT_CHAIN_MAX) {
        event->chain_truncated = true;
        return false;
    }
    fill_step(&event->chain[event->chain_size], thread, lock, mode, site);
    event->chain_size++;
    return true;
}

static bool thread_was_visited(const lcb_thread_state_t *thread,
                               lcb_thread_state_t *const *visited,
                               size_t visited_count) {
    size_t index;

    for (index = 0U; index < visited_count; index++) {
        if (visited[index] == thread) {
            return true;
        }
    }
    return false;
}

static bool find_wait_cycle_locked(lcb_thread_state_t *current,
                                   lcb_thread_state_t *origin,
                                   lcb_thread_state_t **visited, size_t visited_count,
                                   lcb_lock_event_t *event) {
    lcb_thread_state_t *owner;
    size_t saved_chain_size;

    if (!current->waiting || visited_count >= DEADLOCK_SCAN_MAX ||
        thread_was_visited(current, visited, visited_count)) {
        return false;
    }
    visited[visited_count] = current;
    saved_chain_size = event->chain_size;
    append_step(event, current, current->waiting_lock, current->waiting_mode,
                current->waiting_site);

    /*
     * 从当前线程等待的锁出发，枚举所有冲突持有者。若某个持有者最终又等待
     * origin 持有的锁，就得到完整等待环。分支搜索失败时回退事件链长度。
     */
    for (owner = registry.threads; owner != NULL; owner = owner->next) {
        if (!thread_blocks_lock_locked(owner, current->waiting_lock,
                                       current->waiting_mode, NULL)) {
            continue;
        }
        if (owner == origin) {
            return true;
        }
        if (find_wait_cycle_locked(owner, origin, visited, visited_count + 1U, event)) {
            return true;
        }
    }
    event->chain_size = saved_chain_size;
    return false;
}

static void copy_wait_backtrace(lcb_lock_event_t *event,
                                const lcb_thread_state_t *thread) {
    event->backtrace_size = thread->waiting_backtrace_size;
    if (event->backtrace_size > 0U) {
        memcpy(event->backtrace, thread->waiting_backtrace,
               event->backtrace_size * sizeof(event->backtrace[0]));
    }
}

static void build_long_wait_event_locked(const lcb_thread_state_t *waiter,
                                         uint64_t waited_ms, lcb_lock_event_t *event) {
    const lcb_thread_state_t *owner;
    lcb_held_lock_t *held;

    initialize_event_locked(event, LCB_LOCK_EVENT_WAIT_LONG, waited_ms);
    append_step(event, waiter, waiter->waiting_lock, waiter->waiting_mode,
                waiter->waiting_site);
    /* 一个写锁请求可能同时被多个读持有者阻塞，因此不能只记录第一个 owner。 */
    for (owner = registry.threads; owner != NULL; owner = owner->next) {
        held = NULL;
        if (thread_blocks_lock_locked(owner, waiter->waiting_lock, waiter->waiting_mode,
                                      &held)) {
            append_step(event, owner, held->lock, held->mode, held->site);
        }
    }
    copy_wait_backtrace(event, waiter);
}

static bool order_edge_exists_locked(const lcb_lock_metadata_t *from,
                                     const lcb_lock_metadata_t *to) {
    const lcb_order_edge_t *edge;

    for (edge = registry.order_edges; edge != NULL; edge = edge->next) {
        if (edge->from == from && edge->to == to) {
            return true;
        }
    }
    return false;
}

static bool order_path_exists_locked(const lcb_lock_metadata_t *from,
                                     const lcb_lock_metadata_t *to,
                                     const lcb_lock_metadata_t **visited,
                                     size_t visited_count) {
    const lcb_order_edge_t *edge;
    size_t index;

    if (from == to) {
        return true;
    }
    if (visited_count >= DEADLOCK_SCAN_MAX) {
        return false;
    }
    for (index = 0U; index < visited_count; index++) {
        if (visited[index] == from) {
            return false;
        }
    }
    visited[visited_count] = from;
    /* 顺序边通常远少于业务操作次数，DFS 只在成功嵌套获取锁时执行。 */
    for (edge = registry.order_edges; edge != NULL; edge = edge->next) {
        if (edge->from == from &&
            order_path_exists_locked(edge->to, to, visited, visited_count + 1U)) {
            return true;
        }
    }
    return false;
}

static int add_order_edge_locked(lcb_lock_metadata_t *from, lcb_lock_metadata_t *to) {
    lcb_order_edge_t *edge;

    if (from == to || order_edge_exists_locked(from, to)) {
        return 0;
    }
    edge = calloc(1U, sizeof(*edge));
    if (edge == NULL) {
        return ENOMEM;
    }
    edge->from = from;
    edge->to = to;
    edge->next = registry.order_edges;
    registry.order_edges = edge;
    return 0;
}

static bool record_acquisition_locked(lcb_thread_state_t *thread,
                                      lcb_lock_metadata_t *lock, lcb_lock_mode_t mode,
                                      lcb_lock_site_t site, const struct timespec *now,
                                      lcb_lock_event_t *order_event) {
    bool has_event = false;

    if (registry.config.detect_lock_order) {
        const lcb_lock_metadata_t *visited[DEADLOCK_SCAN_MAX] = {0};
        size_t index;

        for (index = 0U; index < thread->held_count; index++) {
            lcb_held_lock_t *held = &thread->held[index];

            memset(visited, 0, sizeof(visited));
            /*
             * 即将新增 held -> lock；若历史图已经存在 lock -> held 的路径，
             * 新边会闭环，因此先上报顺序反转，再保存本次真实观察到的顺序。
             */
            if (!has_event && held->lock != lock &&
                order_path_exists_locked(lock, held->lock, visited, 0U)) {
                initialize_event_locked(order_event, LCB_LOCK_EVENT_ORDER_INVERSION,
                                        0U);
                append_step(order_event, thread, held->lock, held->mode, held->site);
                append_step(order_event, thread, lock, mode, site);
                has_event = true;
            }
            (void)add_order_edge_locked(held->lock, lock);
        }
    }

    thread->held[thread->held_count].lock = lock;
    thread->held[thread->held_count].mode = mode;
    thread->held[thread->held_count].site = site;
    thread->held[thread->held_count].acquired_at = *now;
    thread->held_count++;
    return has_event;
}

static void remove_held_lock_locked(lcb_thread_state_t *thread,
                                    const lcb_held_lock_t *held) {
    size_t index = (size_t)(held - thread->held);

    thread->held_count--;
    if (index != thread->held_count) {
        thread->held[index] = thread->held[thread->held_count];
    }
    memset(&thread->held[thread->held_count], 0, sizeof(thread->held[0]));
}

static void clear_waiting_locked(lcb_thread_state_t *thread) {
    thread->waiting = false;
    thread->waiting_lock = NULL;
    thread->waiting_mode = 0;
    memset(&thread->waiting_site, 0, sizeof(thread->waiting_site));
    memset(&thread->waiting_since, 0, sizeof(thread->waiting_since));
    thread->waiting_backtrace_size = 0U;
}

static void dispatch_event(const lcb_lock_event_t *event,
                           lcb_lock_event_callback_t callback, void *user_data) {
    if (callback != NULL) {
        callback(event, user_data);
    }
}

static int begin_wait(lcb_thread_state_t *thread, lcb_lock_metadata_t *lock,
                      lcb_lock_mode_t mode, lcb_lock_site_t site,
                      const struct timespec *now) {
    lcb_thread_state_t *visited[DEADLOCK_SCAN_MAX] = {0};
    lcb_lock_event_t event;
    lcb_lock_event_callback_t callback = NULL;
    void *callback_user_data = NULL;
    bool cycle;
    bool fail_fast;
    int error;

    pthread_mutex_lock(&registry.mutex);
    error = ensure_held_capacity_locked(thread);
    if (error != 0) {
        pthread_mutex_unlock(&registry.mutex);
        return error;
    }
    thread->waiting = true;
    thread->waiting_lock = lock;
    thread->waiting_mode = mode;
    thread->waiting_site = site;
    thread->waiting_since = *now;
    /*
     * backtrace 只在 trylock 已确认存在竞争后采集。无竞争快路径不会调用
     * backtrace()，默认配置也关闭该选项。
     */
    if (registry.config.capture_backtrace) {
        int frame_count = backtrace(thread->waiting_backtrace, LCB_LOCK_BACKTRACE_MAX);
        thread->waiting_backtrace_size = frame_count > 0 ? (size_t)frame_count : 0U;
    }

    memset(&event, 0, sizeof(event));
    event.kind = LCB_LOCK_EVENT_DEADLOCK_CYCLE;
    cycle = find_wait_cycle_locked(thread, thread, visited, 0U, &event);
    fail_fast = cycle && registry.config.fail_fast_on_deadlock;
    if (cycle) {
        event.sequence = registry.next_event_sequence++;
        copy_wait_backtrace(&event, thread);
        callback = registry.config.callback;
        callback_user_data = registry.config.callback_user_data;
    }
    if (fail_fast) {
        /* fail-fast 不进入原生阻塞等待，必须同步撤销刚登记的等待边。 */
        clear_waiting_locked(thread);
    }
    pthread_mutex_unlock(&registry.mutex);

    if (cycle) {
        dispatch_event(&event, callback, callback_user_data);
    }
    return fail_fast ? EDEADLK : 0;
}

static uint64_t next_poll_delay_ms(uint64_t elapsed, uint64_t timeout_ms,
                                   uint64_t next_report_ms) {
    uint64_t delay = WAIT_POLL_MAX_MS;

    if (timeout_ms != UINT64_MAX && elapsed < timeout_ms &&
        timeout_ms - elapsed < delay) {
        delay = timeout_ms - elapsed;
    }
    if (next_report_ms != UINT64_MAX && elapsed < next_report_ms &&
        next_report_ms - elapsed < delay) {
        delay = next_report_ms - elapsed;
    }
    return delay == 0U ? 1U : delay;
}

static int finish_acquisition(lcb_thread_state_t *thread, lcb_lock_metadata_t *lock,
                              lcb_lock_mode_t mode, lcb_lock_site_t site) {
    struct timespec now;
    lcb_lock_event_t event;
    lcb_lock_event_callback_t callback = NULL;
    void *callback_user_data = NULL;
    bool has_event;
    int error = monotonic_now(&now);

    if (error != 0) {
        /*
         * 此时原生锁已经成功获取。即使诊断时钟异常，也不能把成功改报为失败，
         * 否则调用方会认为未持锁而遗漏 unlock；仅把持有时长降级为从 0 计算。
         */
        memset(&now, 0, sizeof(now));
    }
    pthread_mutex_lock(&registry.mutex);
    clear_waiting_locked(thread);
    has_event = record_acquisition_locked(thread, lock, mode, site, &now, &event);
    if (has_event) {
        callback = registry.config.callback;
        callback_user_data = registry.config.callback_user_data;
    }
    pthread_mutex_unlock(&registry.mutex);
    if (has_event) {
        dispatch_event(&event, callback, callback_user_data);
    }
    return 0;
}

static int lock_with_diagnostics(void *native, lcb_lock_metadata_t *lock,
                                 lcb_lock_mode_t mode, int timeout_ms,
                                 lcb_lock_site_t site, lcb_try_lock_fn try_lock,
                                 lcb_timed_lock_fn timed_lock) {
    lcb_thread_state_t *thread;
    struct timespec start;
    struct timespec now;
    struct timespec native_deadline;
    uint64_t timeout_limit;
    uint64_t warning_ms;
    uint64_t report_interval_ms;
    uint64_t next_report;
    lcb_lock_event_t event;
    lcb_lock_event_callback_t callback;
    void *callback_user_data;
    int error;

    if (native == NULL || lock == NULL || site.file == NULL || site.function == NULL ||
        timeout_ms < LCB_WAIT_FOREVER) {
        return EINVAL;
    }
    thread = get_thread_state();
    if (thread == NULL) {
        return ENOMEM;
    }

    pthread_mutex_lock(&registry.mutex);
    if (find_held_lock_locked(thread, lock) != NULL) {
        initialize_event_locked(&event, LCB_LOCK_EVENT_DEADLOCK_CYCLE, 0U);
        append_step(&event, thread, lock, mode, site);
        callback = registry.config.callback;
        callback_user_data = registry.config.callback_user_data;
        pthread_mutex_unlock(&registry.mutex);
        dispatch_event(&event, callback, callback_user_data);
        return EDEADLK;
    }
    error = ensure_held_capacity_locked(thread);
    pthread_mutex_unlock(&registry.mutex);
    if (error != 0) {
        return error;
    }

    error = try_lock(native);
    if (error == 0) {
        /* 无竞争路径不进入 timedlock 循环，也不采集等待 backtrace。 */
        return finish_acquisition(thread, lock, mode, site);
    }
    if (error != EBUSY) {
        return error;
    }
    if (timeout_ms == 0) {
        return EAGAIN;
    }
    error = monotonic_now(&start);
    if (error != 0) {
        return error;
    }
    error = begin_wait(thread, lock, mode, site, &start);
    if (error != 0) {
        return error;
    }

    timeout_limit = timeout_ms == LCB_WAIT_FOREVER ? UINT64_MAX : (uint64_t)timeout_ms;
    pthread_mutex_lock(&registry.mutex);
    warning_ms = registry.config.wait_warning_ms;
    report_interval_ms = registry.config.wait_report_interval_ms;
    pthread_mutex_unlock(&registry.mutex);
    next_report = warning_ms == 0U ? UINT64_MAX : warning_ms;

    /*
     * 竞争路径把一次长阻塞拆成最长 100 ms 的 timedlock 片段。这样即使没有
     * 形成等待环（例如持有者卡在 I/O），库仍能按阈值持续报告现场；业务超时
     * 始终用单调时钟累计判断，不受 CLOCK_REALTIME 跳变影响。
     */
    for (;;) {
        uint64_t elapsed;
        uint64_t poll_ms;

        error = monotonic_now(&now);
        if (error != 0) {
            break;
        }
        elapsed = elapsed_ms(&start, &now);
        if (timeout_limit != UINT64_MAX && elapsed >= timeout_limit) {
            error = ETIMEDOUT;
            break;
        }
        poll_ms = next_poll_delay_ms(elapsed, timeout_limit, next_report);
        realtime_deadline_after(poll_ms, &native_deadline);
        error = timed_lock(native, &native_deadline);
        if (error == 0) {
            return finish_acquisition(thread, lock, mode, site);
        }
        if (error != ETIMEDOUT && error != EINTR) {
            break;
        }

        error = monotonic_now(&now);
        if (error != 0) {
            break;
        }
        elapsed = elapsed_ms(&start, &now);
        if (next_report != UINT64_MAX && elapsed >= next_report) {
            pthread_mutex_lock(&registry.mutex);
            build_long_wait_event_locked(thread, elapsed, &event);
            callback = registry.config.callback;
            callback_user_data = registry.config.callback_user_data;
            pthread_mutex_unlock(&registry.mutex);
            dispatch_event(&event, callback, callback_user_data);
            if (report_interval_ms == 0U ||
                next_report > UINT64_MAX - report_interval_ms) {
                next_report = UINT64_MAX;
            } else {
                next_report += report_interval_ms;
            }
        }
    }

    pthread_mutex_lock(&registry.mutex);
    clear_waiting_locked(thread);
    pthread_mutex_unlock(&registry.mutex);
    return error;
}

static int native_mutex_try_lock(void *native) {
    return pthread_mutex_trylock(native);
}

static int native_mutex_timed_lock(void *native, const struct timespec *deadline) {
    return pthread_mutex_timedlock(native, deadline);
}

static int native_rwlock_try_read(void *native) {
    return pthread_rwlock_tryrdlock(native);
}

static int native_rwlock_timed_read(void *native, const struct timespec *deadline) {
    return pthread_rwlock_timedrdlock(native, deadline);
}

static int native_rwlock_try_write(void *native) {
    return pthread_rwlock_trywrlock(native);
}

static int native_rwlock_timed_write(void *native, const struct timespec *deadline) {
    return pthread_rwlock_timedwrlock(native, deadline);
}

static int register_lock(lcb_lock_metadata_t *lock, const char *name,
                         lcb_lock_kind_t kind) {
    size_t name_length;

    if (lock == NULL || name == NULL || name[0] == '\0') {
        return EINVAL;
    }
    name_length = strlen(name);
    if (name_length >= LCB_LOCK_NAME_MAX) {
        return ENAMETOOLONG;
    }
    memset(lock, 0, sizeof(*lock));
    lock->kind = kind;
    copy_string(lock->name, sizeof(lock->name), name);
    pthread_mutex_lock(&registry.mutex);
    lock->id = registry.next_lock_id++;
    lock->next = registry.locks;
    registry.locks = lock;
    pthread_mutex_unlock(&registry.mutex);
    return 0;
}

static void remove_order_edges_locked(const lcb_lock_metadata_t *lock) {
    lcb_order_edge_t **cursor = &registry.order_edges;

    while (*cursor != NULL) {
        lcb_order_edge_t *edge = *cursor;

        if (edge->from == lock || edge->to == lock) {
            *cursor = edge->next;
            free(edge);
        } else {
            cursor = &edge->next;
        }
    }
}

static void unregister_lock_locked(lcb_lock_metadata_t *lock) {
    lcb_lock_metadata_t **cursor = &registry.locks;

    while (*cursor != NULL) {
        if (*cursor == lock) {
            *cursor = lock->next;
            break;
        }
        cursor = &(*cursor)->next;
    }
    remove_order_edges_locked(lock);
}

static bool lock_is_in_use_locked(const lcb_lock_metadata_t *lock) {
    lcb_thread_state_t *thread;

    for (thread = registry.threads; thread != NULL; thread = thread->next) {
        if ((thread->waiting && thread->waiting_lock == lock) ||
            find_held_lock_locked(thread, lock) != NULL) {
            return true;
        }
    }
    return false;
}

static void build_misuse_event_locked(const lcb_thread_state_t *thread,
                                      const lcb_lock_metadata_t *lock,
                                      lcb_lock_site_t site, lcb_lock_event_t *event) {
    initialize_event_locked(event, LCB_LOCK_EVENT_MISUSE, 0U);
    append_step(event, thread, lock,
                lock->kind == LCB_LOCK_KIND_MUTEX ? LCB_LOCK_MODE_MUTEX
                                                  : LCB_LOCK_MODE_WRITE,
                site);
}

void lcb_lock_diag_default_config(lcb_lock_diag_config_t *config) {
    if (config == NULL) {
        return;
    }
    config->wait_warning_ms = 1000U;
    config->wait_report_interval_ms = 5000U;
    config->detect_lock_order = true;
    config->capture_backtrace = false;
    config->fail_fast_on_deadlock = false;
    config->callback = lcb_lock_diag_log_event;
    config->callback_user_data = NULL;
}

int lcb_lock_diag_configure(const lcb_lock_diag_config_t *config) {
    if (config == NULL ||
        (config->wait_warning_ms > 0U && config->wait_report_interval_ms == 0U)) {
        return EINVAL;
    }
    pthread_mutex_lock(&registry.mutex);
    registry.config = *config;
    pthread_mutex_unlock(&registry.mutex);
    return 0;
}

int lcb_lock_diag_set_thread_name(const char *name) {
    lcb_thread_state_t *thread;
    size_t length;
    int error;

    if (name == NULL || name[0] == '\0') {
        return EINVAL;
    }
    length = strlen(name);
    if (length >= LCB_LOCK_THREAD_NAME_MAX) {
        return ERANGE;
    }
    thread = get_thread_state();
    if (thread == NULL) {
        return ENOMEM;
    }
    error = pthread_setname_np(pthread_self(), name);
    if (error != 0) {
        return error;
    }
    pthread_mutex_lock(&registry.mutex);
    copy_string(thread->name, sizeof(thread->name), name);
    pthread_mutex_unlock(&registry.mutex);
    return 0;
}

int lcb_lock_diag_snapshot(lcb_lock_thread_snapshot_t *threads, size_t capacity,
                           size_t *thread_count) {
    lcb_thread_state_t *thread;
    struct timespec now;
    size_t total = 0U;
    size_t output_index = 0U;
    size_t held_index;
    int error;

    if (thread_count == NULL || (capacity > 0U && threads == NULL)) {
        return EINVAL;
    }
    error = monotonic_now(&now);
    if (error != 0) {
        return error;
    }

    pthread_mutex_lock(&registry.mutex);
    /*
     * 快照只复制固定大小的值和静态源码字符串指针，不在注册表锁内分配内存。
     * 它表示调用瞬间的诊断视图，不是阻止业务线程继续运行的一致性屏障。
     */
    for (thread = registry.threads; thread != NULL; thread = thread->next) {
        lcb_lock_thread_snapshot_t *snapshot;

        if (!thread->waiting && thread->held_count == 0U) {
            continue;
        }
        total++;
        if (output_index >= capacity) {
            continue;
        }
        snapshot = &threads[output_index++];
        memset(snapshot, 0, sizeof(*snapshot));
        snapshot->thread_id = thread->thread_id;
        copy_string(snapshot->thread_name, sizeof(snapshot->thread_name), thread->name);
        snapshot->thread_exited = thread->exited;
        snapshot->waiting = thread->waiting;
        if (thread->waiting) {
            snapshot->waited_ms = elapsed_ms(&thread->waiting_since, &now);
            snapshot->waiting_lock_id = thread->waiting_lock->id;
            copy_string(snapshot->waiting_lock_name,
                        sizeof(snapshot->waiting_lock_name),
                        thread->waiting_lock->name);
            snapshot->waiting_lock_kind = thread->waiting_lock->kind;
            snapshot->waiting_mode = thread->waiting_mode;
            snapshot->waiting_at = thread->waiting_site;
        }
        snapshot->held_count = thread->held_count;
        snapshot->held_truncated = thread->held_count > LCB_LOCK_SNAPSHOT_HELD_MAX;
        for (held_index = 0U;
             held_index < thread->held_count && held_index < LCB_LOCK_SNAPSHOT_HELD_MAX;
             held_index++) {
            lcb_lock_held_snapshot_t *held_snapshot = &snapshot->held[held_index];
            const lcb_held_lock_t *held = &thread->held[held_index];

            held_snapshot->lock_id = held->lock->id;
            copy_string(held_snapshot->lock_name, sizeof(held_snapshot->lock_name),
                        held->lock->name);
            held_snapshot->lock_kind = held->lock->kind;
            held_snapshot->mode = held->mode;
            held_snapshot->held_ms = elapsed_ms(&held->acquired_at, &now);
            held_snapshot->acquired_at = held->site;
        }
    }
    pthread_mutex_unlock(&registry.mutex);
    *thread_count = total;
    return capacity > 0U && capacity < total ? ENOSPC : 0;
}

void lcb_lock_diag_log_event(const lcb_lock_event_t *event, void *user_data) {
    static const char *event_names[] = {
        "unknown", "long-wait", "deadlock-cycle", "lock-order-inversion", "misuse",
    };
    size_t index;
    const char *event_name = "unknown";

    (void)user_data;
    if (event == NULL) {
        return;
    }
    if ((size_t)event->kind < sizeof(event_names) / sizeof(event_names[0])) {
        event_name = event_names[event->kind];
    }
    fprintf(stderr,
            "[lcb-lock] event=%s sequence=%" PRIu64 " waited_ms=%" PRIu64
            " chain=%zu%s\n",
            event_name, event->sequence, event->waited_ms, event->chain_size,
            event->chain_truncated ? "+" : "");
    for (index = 0U; index < event->chain_size; index++) {
        const lcb_lock_event_step_t *step = &event->chain[index];

        fprintf(stderr,
                "  tid=%" PRIu64 " thread=%s lock=%s id=%" PRIu64
                " mode=%d at %s:%u (%s)\n",
                step->thread_id, step->thread_name, step->lock_name, step->lock_id,
                (int)step->mode, step->site.file != NULL ? step->site.file : "?",
                step->site.line,
                step->site.function != NULL ? step->site.function : "?");
    }
    if (event->backtrace_size > 0U) {
        backtrace_symbols_fd(event->backtrace, (int)event->backtrace_size,
                             STDERR_FILENO);
    }
}

int lcb_diag_mutex_create(const char *name, lcb_diag_mutex_t **mutex) {
    lcb_diag_mutex_t *created;
    pthread_mutexattr_t attributes;
    bool attributes_initialized = false;
    int error;

    if (mutex == NULL) {
        return EINVAL;
    }
    *mutex = NULL;
    created = calloc(1U, sizeof(*created));
    if (created == NULL) {
        return ENOMEM;
    }
    error = pthread_mutexattr_init(&attributes);
    attributes_initialized = error == 0;
    if (error == 0) {
        error = pthread_mutexattr_settype(&attributes, PTHREAD_MUTEX_ERRORCHECK);
    }
    if (error == 0) {
        error = pthread_mutex_init(&created->native, &attributes);
    }
    if (attributes_initialized) {
        pthread_mutexattr_destroy(&attributes);
    }
    if (error != 0) {
        free(created);
        return error;
    }
    error = register_lock(&created->metadata, name, LCB_LOCK_KIND_MUTEX);
    if (error != 0) {
        pthread_mutex_destroy(&created->native);
        free(created);
        return error;
    }
    *mutex = created;
    return 0;
}

int lcb_diag_mutex_lock_at(lcb_diag_mutex_t *mutex, int timeout_ms,
                           lcb_lock_site_t site) {
    if (mutex == NULL) {
        return EINVAL;
    }
    return lock_with_diagnostics(&mutex->native, &mutex->metadata, LCB_LOCK_MODE_MUTEX,
                                 timeout_ms, site, native_mutex_try_lock,
                                 native_mutex_timed_lock);
}

int lcb_diag_mutex_unlock_at(lcb_diag_mutex_t *mutex, lcb_lock_site_t site) {
    lcb_thread_state_t *thread;
    const lcb_held_lock_t *held;
    lcb_lock_event_t event;
    int error;

    if (mutex == NULL || site.file == NULL || site.function == NULL) {
        return EINVAL;
    }
    thread = get_thread_state();
    if (thread == NULL) {
        return ENOMEM;
    }
    pthread_mutex_lock(&registry.mutex);
    held = find_held_lock_locked(thread, &mutex->metadata);
    if (held == NULL) {
        lcb_lock_event_callback_t callback;
        void *callback_user_data;

        build_misuse_event_locked(thread, &mutex->metadata, site, &event);
        callback = registry.config.callback;
        callback_user_data = registry.config.callback_user_data;
        pthread_mutex_unlock(&registry.mutex);
        dispatch_event(&event, callback, callback_user_data);
        return EPERM;
    }
    pthread_mutex_unlock(&registry.mutex);

    /*
     * 先让 pthread 完成真实解锁，再删除诊断持有记录。两步之间等待者即使已经
     * 获得原生锁，也会被 registry.mutex 串行化，最终看到先删旧 owner、再加新
     * owner 的确定顺序。
     */
    error = pthread_mutex_unlock(&mutex->native);
    if (error != 0) {
        return error;
    }
    pthread_mutex_lock(&registry.mutex);
    held = find_held_lock_locked(thread, &mutex->metadata);
    if (held != NULL) {
        remove_held_lock_locked(thread, held);
    }
    pthread_mutex_unlock(&registry.mutex);
    return 0;
}

int lcb_diag_mutex_destroy(lcb_diag_mutex_t *mutex) {
    int error;

    if (mutex == NULL) {
        return EINVAL;
    }
    pthread_mutex_lock(&registry.mutex);
    if (lock_is_in_use_locked(&mutex->metadata)) {
        pthread_mutex_unlock(&registry.mutex);
        return EBUSY;
    }
    error = pthread_mutex_destroy(&mutex->native);
    if (error == 0) {
        unregister_lock_locked(&mutex->metadata);
    }
    pthread_mutex_unlock(&registry.mutex);
    if (error == 0) {
        free(mutex);
    }
    return error;
}

int lcb_diag_rwlock_create(const char *name, lcb_diag_rwlock_t **rwlock) {
    lcb_diag_rwlock_t *created;
    int error;

    if (rwlock == NULL) {
        return EINVAL;
    }
    *rwlock = NULL;
    created = calloc(1U, sizeof(*created));
    if (created == NULL) {
        return ENOMEM;
    }
    error = pthread_rwlock_init(&created->native, NULL);
    if (error != 0) {
        free(created);
        return error;
    }
    error = register_lock(&created->metadata, name, LCB_LOCK_KIND_RWLOCK);
    if (error != 0) {
        pthread_rwlock_destroy(&created->native);
        free(created);
        return error;
    }
    *rwlock = created;
    return 0;
}

int lcb_diag_rwlock_read_lock_at(lcb_diag_rwlock_t *rwlock, int timeout_ms,
                                 lcb_lock_site_t site) {
    if (rwlock == NULL) {
        return EINVAL;
    }
    return lock_with_diagnostics(&rwlock->native, &rwlock->metadata, LCB_LOCK_MODE_READ,
                                 timeout_ms, site, native_rwlock_try_read,
                                 native_rwlock_timed_read);
}

int lcb_diag_rwlock_write_lock_at(lcb_diag_rwlock_t *rwlock, int timeout_ms,
                                  lcb_lock_site_t site) {
    if (rwlock == NULL) {
        return EINVAL;
    }
    return lock_with_diagnostics(&rwlock->native, &rwlock->metadata,
                                 LCB_LOCK_MODE_WRITE, timeout_ms, site,
                                 native_rwlock_try_write, native_rwlock_timed_write);
}

int lcb_diag_rwlock_unlock_at(lcb_diag_rwlock_t *rwlock, lcb_lock_site_t site) {
    lcb_thread_state_t *thread;
    const lcb_held_lock_t *held;
    lcb_lock_event_t event;
    int error;

    if (rwlock == NULL || site.file == NULL || site.function == NULL) {
        return EINVAL;
    }
    thread = get_thread_state();
    if (thread == NULL) {
        return ENOMEM;
    }
    pthread_mutex_lock(&registry.mutex);
    held = find_held_lock_locked(thread, &rwlock->metadata);
    if (held == NULL) {
        lcb_lock_event_callback_t callback;
        void *callback_user_data;

        build_misuse_event_locked(thread, &rwlock->metadata, site, &event);
        callback = registry.config.callback;
        callback_user_data = registry.config.callback_user_data;
        pthread_mutex_unlock(&registry.mutex);
        dispatch_event(&event, callback, callback_user_data);
        return EPERM;
    }
    pthread_mutex_unlock(&registry.mutex);

    /* 与 mutex 相同：真实解锁成功后再移除本线程的读/写持有记录。 */
    error = pthread_rwlock_unlock(&rwlock->native);
    if (error != 0) {
        return error;
    }
    pthread_mutex_lock(&registry.mutex);
    held = find_held_lock_locked(thread, &rwlock->metadata);
    if (held != NULL) {
        remove_held_lock_locked(thread, held);
    }
    pthread_mutex_unlock(&registry.mutex);
    return 0;
}

int lcb_diag_rwlock_destroy(lcb_diag_rwlock_t *rwlock) {
    int error;

    if (rwlock == NULL) {
        return EINVAL;
    }
    pthread_mutex_lock(&registry.mutex);
    if (lock_is_in_use_locked(&rwlock->metadata)) {
        pthread_mutex_unlock(&registry.mutex);
        return EBUSY;
    }
    error = pthread_rwlock_destroy(&rwlock->native);
    if (error == 0) {
        unregister_lock_locked(&rwlock->metadata);
    }
    pthread_mutex_unlock(&registry.mutex);
    if (error == 0) {
        free(rwlock);
    }
    return error;
}

lcb_lock_guard_t lcb_lock_guard_acquire_at(lcb_diag_mutex_t *mutex, int timeout_ms,
                                           lcb_lock_site_t site) {
    lcb_lock_guard_t guard = {
        .mutex = mutex,
        .error = lcb_diag_mutex_lock_at(mutex, timeout_ms, site),
        .owns_lock = false,
    };

    guard.owns_lock = guard.error == 0;
    return guard;
}

void lcb_lock_guard_cleanup(lcb_lock_guard_t *guard) {
    if (guard == NULL || !guard->owns_lock) {
        return;
    }
    guard->error =
        lcb_diag_mutex_unlock_at(guard->mutex, (lcb_lock_site_t){
                                                   .file = "<scope-cleanup>",
                                                   .function = "lcb_lock_guard_cleanup",
                                                   .line = 0U,
                                               });
    guard->owns_lock = false;
}
