#include "lcb/net.h"

#include <errno.h>
#include <limits.h>
#include <sys/socket.h>

int lcb_send_all(int socket_fd, const void *buffer, size_t size, int flags,
                 size_t *sent_size) {
    const unsigned char *bytes = buffer;

    if (sent_size == NULL) {
        return EINVAL;
    }
    *sent_size = 0U;
    if (socket_fd < 0 || (buffer == NULL && size != 0U)) {
        return EINVAL;
    }
    if (size > (size_t)SSIZE_MAX) {
        return EOVERFLOW;
    }

    while (*sent_size < size) {
        ssize_t result = send(socket_fd, bytes + *sent_size, size - *sent_size,
                              flags | MSG_NOSIGNAL);

        if (result > 0) {
            *sent_size += (size_t)result;
            continue;
        }
        if (result == 0) {
            return EPIPE;
        }
        if (errno == EINTR) {
            continue;
        }
        return errno != 0 ? errno : EIO;
    }
    return 0;
}

int lcb_socket_get_error(int socket_fd, int *socket_error) {
    socklen_t option_size = sizeof(*socket_error);

    if (socket_error == NULL) {
        return EINVAL;
    }
    *socket_error = 0;
    if (getsockopt(socket_fd, SOL_SOCKET, SO_ERROR, socket_error, &option_size) == -1) {
        return errno;
    }
    if (option_size != sizeof(*socket_error)) {
        *socket_error = 0;
        return EIO;
    }
    return 0;
}
