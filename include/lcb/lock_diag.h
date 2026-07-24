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
    size_t chain_size;
    bool chain_truncated;
    lcb_lock_event_step_t chain[LCB_LOCK_EVENT_CHAIN_MAX];
    size_t backtrace_size;
    void *backtrace[LCB_LOCK_BACKTRACE_MAX];
} lcb_lock_event_t;

typedef void (*lcb_lock_event_callback_t)(const lcb_lock_event_t *event,
                                          void *user_data);

typedef struct {
    uint64_t wait_warning_ms;
    uint64_t wait_report_interval_ms;
    bool detect_lock_order;
    bool capture_backtrace;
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
 * Fills a configuration with conservative production defaults.
 *
 * The default reports waits after one second, detects order inversions, does
 * not capture a backtrace, and reports rather than aborting a deadlock cycle.
 */
void lcb_lock_diag_default_config(lcb_lock_diag_config_t *config);

/**
 * Atomically replaces the process-wide diagnostic configuration.
 *
 * The callback runs on the thread that discovers the event and outside the
 * library's registry lock. Returns a positive errno value on failure.
 */
int lcb_lock_diag_configure(const lcb_lock_diag_config_t *config);

/** Sets the current thread's Linux name and diagnostic display name. */
int lcb_lock_diag_set_thread_name(const char *name);

/**
 * Copies active wait/ownership state into a caller-owned array.
 *
 * Passing NULL with capacity zero queries the required count. If capacity is
 * too small, available entries are copied, thread_count receives the required
 * count, and ENOSPC is returned.
 */
int lcb_lock_diag_snapshot(lcb_lock_thread_snapshot_t *threads, size_t capacity,
                           size_t *thread_count);

/** Default event callback that writes context and symbols to standard error. */
void lcb_lock_diag_log_event(const lcb_lock_event_t *event, void *user_data);

/** Creates a process-private error-checking mutex with a diagnostic name. */
int lcb_diag_mutex_create(const char *name, lcb_diag_mutex_t **mutex);

/**
 * Acquires a mutex at an explicit source site.
 *
 * timeout_ms follows lcb/wait.h: zero is non-blocking and
 * LCB_WAIT_FOREVER waits indefinitely. Prefer the source-capturing macro below.
 */
int lcb_diag_mutex_lock_at(lcb_diag_mutex_t *mutex, int timeout_ms,
                           lcb_lock_site_t site);
int lcb_diag_mutex_unlock_at(lcb_diag_mutex_t *mutex, lcb_lock_site_t site);
int lcb_diag_mutex_destroy(lcb_diag_mutex_t *mutex);

/** Creates a process-private diagnostic reader/writer lock. */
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

/** Captures the current source location; string pointers must remain valid. */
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
