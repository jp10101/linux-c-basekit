#ifndef LCB_LOCK_DIAG_H
#define LCB_LOCK_DIAG_H

#include "lcb/wait.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    LCB_LOCK_NAME_MAX = 64,
    LCB_LOCK_THREAD_NAME_MAX = 16,
    LCB_LOCK_EVENT_CHAIN_MAX = 8,
    LCB_LOCK_BACKTRACE_MAX = 16,
    LCB_LOCK_SNAPSHOT_HELD_MAX = 8
};

typedef struct lcb_diag_mutex lcb_diag_mutex_t;
typedef struct lcb_diag_rwlock lcb_diag_rwlock_t;

typedef enum { LCB_LOCK_KIND_MUTEX = 1, LCB_LOCK_KIND_RWLOCK = 2 } lcb_lock_kind_t;

typedef enum {
    LCB_LOCK_MODE_MUTEX = 1,
    LCB_LOCK_MODE_READ = 2,
    LCB_LOCK_MODE_WRITE = 3
} lcb_lock_mode_t;

typedef enum {
    LCB_LOCK_EVENT_WAIT_LONG = 1,
    LCB_LOCK_EVENT_DEADLOCK_CYCLE = 2,
    LCB_LOCK_EVENT_ORDER_INVERSION = 3,
    LCB_LOCK_EVENT_MISUSE = 4
} lcb_lock_event_kind_t;

typedef struct {
    const char *file;
    const char *function;
    unsigned int line;
} lcb_lock_site_t;

typedef struct {
    uint64_t thread_id;
    char thread_name[LCB_LOCK_THREAD_NAME_MAX];
    uint64_t lock_id;
    char lock_name[LCB_LOCK_NAME_MAX];
    lcb_lock_kind_t lock_kind;
    lcb_lock_mode_t mode;
    lcb_lock_site_t site;
} lcb_lock_event_step_t;

typedef struct {
    lcb_lock_event_kind_t kind;
    uint64_t sequence;
    uint64_t waited_ms;
    /* chain[0] 是发现事件的线程，后续项是等待环或冲突持有者。 */
    size_t chain_size;
    bool chain_truncated;
    lcb_lock_event_step_t chain[LCB_LOCK_EVENT_CHAIN_MAX];
    size_t backtrace_size;
    void *backtrace[LCB_LOCK_BACKTRACE_MAX];
} lcb_lock_event_t;

typedef void (*lcb_lock_event_callback_t)(const lcb_lock_event_t *event,
                                          void *user_data);

typedef struct {
    /* 设为 0 时关闭长等待事件，但真实等待环检测仍然有效。 */
    uint64_t wait_warning_ms;
    /* 持续等待期间重复报告的间隔；启用长等待事件时必须大于 0。 */
    uint64_t wait_report_interval_ms;
    bool detect_lock_order;
    /* backtrace 只在已经发生锁竞争后采集，无竞争路径不受此项影响。 */
    bool capture_backtrace;
    /* true：新形成等待环的加锁调用返回 EDEADLK；false：只报告。 */
    bool fail_fast_on_deadlock;
    lcb_lock_event_callback_t callback;
    void *callback_user_data;
} lcb_lock_diag_config_t;

typedef struct {
    uint64_t lock_id;
    char lock_name[LCB_LOCK_NAME_MAX];
    lcb_lock_kind_t lock_kind;
    lcb_lock_mode_t mode;
    uint64_t held_ms;
    lcb_lock_site_t acquired_at;
} lcb_lock_held_snapshot_t;

typedef struct {
    uint64_t thread_id;
    char thread_name[LCB_LOCK_THREAD_NAME_MAX];
    /* 线程退出时仍持锁会置位，并保留最后一次获取位置供现场排查。 */
    bool thread_exited;
    bool waiting;
    uint64_t waited_ms;
    uint64_t waiting_lock_id;
    char waiting_lock_name[LCB_LOCK_NAME_MAX];
    lcb_lock_kind_t waiting_lock_kind;
    lcb_lock_mode_t waiting_mode;
    lcb_lock_site_t waiting_at;
    size_t held_count;
    bool held_truncated;
    lcb_lock_held_snapshot_t held[LCB_LOCK_SNAPSHOT_HELD_MAX];
} lcb_lock_thread_snapshot_t;

typedef struct {
    lcb_diag_mutex_t *mutex;
    int error;
    bool owns_lock;
} lcb_lock_guard_t;

/**
 * 填充一组偏保守的默认配置。
 *
 * 默认在等待一秒后报警并检测锁顺序反转；不采集 backtrace，发现真实等待环时
 * 只上报而不改变原程序的阻塞语义。
 */
void lcb_lock_diag_default_config(lcb_lock_diag_config_t *config);

/**
 * 原子替换进程级诊断配置。
 *
 * 回调由发现事件的线程执行，并且执行时不持有库内部注册表锁。失败时返回正的
 * errno 值。
 */
int lcb_lock_diag_configure(const lcb_lock_diag_config_t *config);

/** 同时设置当前线程的 Linux 线程名和诊断显示名。 */
int lcb_lock_diag_set_thread_name(const char *name);

/**
 * 将当前等待/持锁状态复制到调用方提供的数组。
 *
 * threads 为 NULL 且 capacity 为 0 时只查询所需数量。容量不足时仍复制可容纳
 * 的条目，thread_count 返回实际所需数量，函数返回 ENOSPC。
 */
int lcb_lock_diag_snapshot(lcb_lock_thread_snapshot_t *threads, size_t capacity,
                           size_t *thread_count);

/** 默认事件回调：把线程、锁、源码位置和符号信息写入标准错误。 */
void lcb_lock_diag_log_event(const lcb_lock_event_t *event, void *user_data);

/** 创建进程内使用、带错误检查和诊断名称的互斥锁。 */
int lcb_diag_mutex_create(const char *name, lcb_diag_mutex_t **mutex);

/**
 * 在显式源码位置获取互斥锁。
 *
 * timeout_ms 遵循 lcb/wait.h：0 表示非阻塞，LCB_WAIT_FOREVER 表示永久等待。
 * 业务代码应优先使用下方能自动采集调用位置的宏。
 */
int lcb_diag_mutex_lock_at(lcb_diag_mutex_t *mutex, int timeout_ms,
                           lcb_lock_site_t site);
int lcb_diag_mutex_unlock_at(lcb_diag_mutex_t *mutex, lcb_lock_site_t site);
int lcb_diag_mutex_destroy(lcb_diag_mutex_t *mutex);

/** 创建进程内使用的诊断读写锁。 */
int lcb_diag_rwlock_create(const char *name, lcb_diag_rwlock_t **rwlock);
int lcb_diag_rwlock_read_lock_at(lcb_diag_rwlock_t *rwlock, int timeout_ms,
                                 lcb_lock_site_t site);
int lcb_diag_rwlock_write_lock_at(lcb_diag_rwlock_t *rwlock, int timeout_ms,
                                  lcb_lock_site_t site);
int lcb_diag_rwlock_unlock_at(lcb_diag_rwlock_t *rwlock, lcb_lock_site_t site);
int lcb_diag_rwlock_destroy(lcb_diag_rwlock_t *rwlock);

lcb_lock_guard_t lcb_lock_guard_acquire_at(lcb_diag_mutex_t *mutex, int timeout_ms,
                                           lcb_lock_site_t site);
void lcb_lock_guard_cleanup(lcb_lock_guard_t *guard);

/** 采集当前源码位置；其中的字符串指针在诊断元数据使用期间必须保持有效。 */
#ifdef __cplusplus
#define LCB_LOCK_SITE                                                                  \
    (lcb_lock_site_t{__FILE__, __func__, static_cast<unsigned int>(__LINE__)})
#else
#define LCB_LOCK_SITE                                                                  \
    ((lcb_lock_site_t){.file = __FILE__, .function = __func__, .line = __LINE__})
#endif

#define lcb_diag_mutex_lock(mutex, timeout_ms)                                         \
    lcb_diag_mutex_lock_at((mutex), (timeout_ms), LCB_LOCK_SITE)
#define lcb_diag_mutex_unlock(mutex) lcb_diag_mutex_unlock_at((mutex), LCB_LOCK_SITE)
#define lcb_diag_rwlock_read_lock(rwlock, timeout_ms)                                  \
    lcb_diag_rwlock_read_lock_at((rwlock), (timeout_ms), LCB_LOCK_SITE)
#define lcb_diag_rwlock_write_lock(rwlock, timeout_ms)                                 \
    lcb_diag_rwlock_write_lock_at((rwlock), (timeout_ms), LCB_LOCK_SITE)
#define lcb_diag_rwlock_unlock(rwlock)                                                 \
    lcb_diag_rwlock_unlock_at((rwlock), LCB_LOCK_SITE)

#if defined(__GNUC__) || defined(__clang__)
#define LCB_DIAG_MUTEX_GUARD(name, mutex, timeout_ms)                                  \
    lcb_lock_guard_t name __attribute__((cleanup(lcb_lock_guard_cleanup))) =           \
        lcb_lock_guard_acquire_at((mutex), (timeout_ms), LCB_LOCK_SITE)
#endif

#ifdef __cplusplus
}
#endif

#endif
