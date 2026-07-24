#include "lcb/io.h"

#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <unistd.h>

static int validate_transfer(int fd, const void *buffer, size_t size,
                             size_t *progress) {
    if (progress == NULL) {
        return EINVAL;
    }

    *progress = 0U;
    if (fd < 0 || (buffer == NULL && size != 0U)) {
        return EINVAL;
    }
    if (size > (size_t)SSIZE_MAX) {
        return EOVERFLOW;
    }
    return 0;
}

int lcb_write_all(int fd, const void *buffer, size_t size, size_t *written_size) {
    const unsigned char *bytes = buffer;
    int validation_result = validate_transfer(fd, buffer, size, written_size);

    if (validation_result != 0) {
        return validation_result;
    }

    while (*written_size < size) {
        ssize_t result = write(fd, bytes + *written_size, size - *written_size);

        if (result > 0) {
            *written_size += (size_t)result;
            continue;
        }
        if (result == 0) {
            return EIO;
        }
        if (errno == EINTR) {
            continue;
        }
        return errno != 0 ? errno : EIO;
    }
    return 0;
}

int lcb_pwrite_all(int fd, const void *buffer, size_t size, off_t offset,
                   size_t *written_size) {
    const unsigned char *bytes = buffer;
    int validation_result = validate_transfer(fd, buffer, size, written_size);

    if (validation_result != 0) {
        return validation_result;
    }
    if (offset < 0) {
        return EINVAL;
    }
    if (size > (size_t)INT64_MAX || (int64_t)offset > INT64_MAX - (int64_t)size) {
        return EOVERFLOW;
    }

    while (*written_size < size) {
        off_t current_offset = offset + (off_t)*written_size;
        ssize_t result =
            pwrite(fd, bytes + *written_size, size - *written_size, current_offset);

        if (result > 0) {
            *written_size += (size_t)result;
            continue;
        }
        if (result == 0) {
            return EIO;
        }
        if (errno == EINTR) {
            continue;
        }
        return errno != 0 ? errno : EIO;
    }
    return 0;
}

int lcb_read_exact(int fd, void *buffer, size_t size, size_t *read_size) {
    unsigned char *bytes = buffer;
    int validation_result = validate_transfer(fd, buffer, size, read_size);

    if (validation_result != 0) {
        return validation_result;
    }

    while (*read_size < size) {
        ssize_t result = read(fd, bytes + *read_size, size - *read_size);

        if (result > 0) {
            *read_size += (size_t)result;
            continue;
        }
        if (result == 0) {
            return ENODATA;
        }
        if (errno == EINTR) {
            continue;
        }
        return errno != 0 ? errno : EIO;
    }
    return 0;
}
