#include "lcb/fd.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/epoll.h>
#include <unistd.h>

static int set_flag(int fd, int get_command, int set_command, int flag, bool enabled) {
    int flags = fcntl(fd, get_command);

    if (flags == -1) {
        return errno;
    }
    if (enabled) {
        flags |= flag;
    } else {
        flags &= ~flag;
    }
    if (fcntl(fd, set_command, flags) == -1) {
        return errno;
    }
    return 0;
}

int lcb_fd_set_nonblocking(int fd, bool enabled) {
    return set_flag(fd, F_GETFL, F_SETFL, O_NONBLOCK, enabled);
}

int lcb_fd_set_cloexec(int fd, bool enabled) {
    return set_flag(fd, F_GETFD, F_SETFD, FD_CLOEXEC, enabled);
}

int lcb_epoll_create(int *epoll_fd) {
    int fd;

    if (epoll_fd == NULL) {
        return EINVAL;
    }

    *epoll_fd = -1;
    fd = epoll_create1(EPOLL_CLOEXEC);
    if (fd == -1) {
        return errno;
    }
    *epoll_fd = fd;
    return 0;
}

static int epoll_control(int epoll_fd, int operation, int fd, uint32_t events,
                         uint64_t user_data) {
    struct epoll_event event;
    struct epoll_event *event_pointer = &event;

    memset(&event, 0, sizeof(event));
    event.events = events;
    event.data.u64 = user_data;
    if (operation == EPOLL_CTL_DEL) {
        event_pointer = NULL;
    }

    if (epoll_ctl(epoll_fd, operation, fd, event_pointer) == -1) {
        return errno;
    }
    return 0;
}

int lcb_epoll_add(int epoll_fd, int fd, uint32_t events, uint64_t user_data) {
    return epoll_control(epoll_fd, EPOLL_CTL_ADD, fd, events, user_data);
}

int lcb_epoll_modify(int epoll_fd, int fd, uint32_t events, uint64_t user_data) {
    return epoll_control(epoll_fd, EPOLL_CTL_MOD, fd, events, user_data);
}

int lcb_epoll_remove(int epoll_fd, int fd) {
    return epoll_control(epoll_fd, EPOLL_CTL_DEL, fd, 0U, 0U);
}
