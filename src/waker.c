#include "lcb/waker.h"

#include <errno.h>
#include <stddef.h>
#include <sys/eventfd.h>
#include <unistd.h>

int lcb_waker_init(lcb_waker_t *waker) {
    int fd;

    if (waker == NULL) {
        return EINVAL;
    }

    waker->fd = -1;
    fd = eventfd(0U, EFD_NONBLOCK | EFD_CLOEXEC);
    if (fd == -1) {
        return errno;
    }
    waker->fd = fd;
    return 0;
}

int lcb_waker_notify(lcb_waker_t *waker) {
    const uint64_t increment = 1U;
    ssize_t result;

    if (waker == NULL || waker->fd < 0) {
        return EBADF;
    }

    do {
        result = write(waker->fd, &increment, sizeof(increment));
    } while (result == -1 && errno == EINTR);

    if (result == (ssize_t)sizeof(increment)) {
        return 0;
    }
    return result == -1 ? errno : EIO;
}

int lcb_waker_consume(lcb_waker_t *waker, uint64_t *notification_count) {
    ssize_t result;

    if (notification_count == NULL) {
        return EINVAL;
    }
    *notification_count = 0U;
    if (waker == NULL || waker->fd < 0) {
        return EBADF;
    }

    do {
        result = read(waker->fd, notification_count, sizeof(*notification_count));
    } while (result == -1 && errno == EINTR);

    if (result == (ssize_t)sizeof(*notification_count)) {
        return 0;
    }
    *notification_count = 0U;
    return result == -1 ? errno : EIO;
}

int lcb_waker_fd(const lcb_waker_t *waker) {
    return waker == NULL ? -1 : waker->fd;
}

void lcb_waker_destroy(lcb_waker_t *waker) {
    if (waker == NULL) {
        return;
    }
    if (waker->fd >= 0) {
        (void)close(waker->fd);
        waker->fd = -1;
    }
}
