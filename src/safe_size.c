#include "lcb/safe_size.h"

#include <stdint.h>

bool lcb_size_add(size_t left, size_t right, size_t *result) {
    if (result == NULL || left > SIZE_MAX - right) {
        return false;
    }

    *result = left + right;
    return true;
}

bool lcb_size_multiply(size_t left, size_t right, size_t *result) {
    if (result == NULL || (right != 0U && left > SIZE_MAX / right)) {
        return false;
    }

    *result = left * right;
    return true;
}

bool lcb_size_align_up(size_t value, size_t alignment, size_t *result) {
    size_t mask;

    if (result == NULL || alignment == 0U || (alignment & (alignment - 1U)) != 0U) {
        return false;
    }

    mask = alignment - 1U;
    if (value > SIZE_MAX - mask) {
        return false;
    }

    *result = (value + mask) & ~mask;
    return true;
}
