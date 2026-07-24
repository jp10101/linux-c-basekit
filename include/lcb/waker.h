#ifndef LCB_WAKER_H
#define LCB_WAKER_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int fd;
} lcb_waker_t;

int lcb_waker_init(lcb_waker_t *waker);
int lcb_waker_notify(lcb_waker_t *waker);
int lcb_waker_consume(lcb_waker_t *waker, uint64_t *notification_count);
int lcb_waker_fd(const lcb_waker_t *waker);
void lcb_waker_destroy(lcb_waker_t *waker);

#ifdef __cplusplus
}
#endif

#endif
