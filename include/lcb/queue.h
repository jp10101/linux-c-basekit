#ifndef LCB_QUEUE_H
#define LCB_QUEUE_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LCB_WAIT_FOREVER (-1)

typedef struct lcb_queue lcb_queue_t;

int lcb_queue_create(size_t capacity, size_t element_size, lcb_queue_t **queue);
int lcb_queue_push(lcb_queue_t *queue, const void *element, int timeout_ms);
int lcb_queue_pop(lcb_queue_t *queue, void *element, int timeout_ms);
int lcb_queue_close(lcb_queue_t *queue);
size_t lcb_queue_size(lcb_queue_t *queue);
size_t lcb_queue_capacity(const lcb_queue_t *queue);
void lcb_queue_destroy(lcb_queue_t *queue);

#ifdef __cplusplus
}
#endif

#endif
