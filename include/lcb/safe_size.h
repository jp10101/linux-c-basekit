#ifndef LCB_SAFE_SIZE_H
#define LCB_SAFE_SIZE_H

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

bool lcb_size_add(size_t left, size_t right, size_t *result);
bool lcb_size_multiply(size_t left, size_t right, size_t *result);
bool lcb_size_align_up(size_t value, size_t alignment, size_t *result);

#ifdef __cplusplus
}
#endif

#endif
