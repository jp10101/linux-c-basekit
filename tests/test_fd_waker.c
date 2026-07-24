#include "lcb/fd.h"
#include "lcb/waker.h"

#include "test_support.h"

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <sys/epoll.h>
#include <unistd.h>

static void test_fd_flags(void) {
    int pipe_fds[2] = {-1, -1};

    EXPECT_EQ(0, pipe(pipe_fds));
    EXPECT_EQ(0, lcb_fd_set_nonblocking(pipe_fds[0], true));
    EXPECT_TRUE((fcntl(pipe_fds[0], F_GETFL) & O_NONBLOCK) != 0);
    EXPECT_EQ(0, lcb_fd_set_nonblocking(pipe_fds[0], false));
    EXPECT_TRUE((fcntl(pipe_fds[0], F_GETFL) & O_NONBLOCK) == 0);

    EXPECT_EQ(0, lcb_fd_set_cloexec(pipe_fds[0], true));
    EXPECT_TRUE((fcntl(pipe_fds[0], F_GETFD) & FD_CLOEXEC) != 0);
    EXPECT_EQ(0, lcb_fd_set_cloexec(pipe_fds[0], false));
    EXPECT_TRUE((fcntl(pipe_fds[0], F_GETFD) & FD_CLOEXEC) == 0);

    EXPECT_EQ(EBADF, lcb_fd_set_nonblocking(-1, true));
    EXPECT_EQ(EBADF, lcb_fd_set_cloexec(-1, true));
    close(pipe_fds[0]);
    close(pipe_fds[1]);
}

static void test_epoll_helpers_and_waker(void) {
    lcb_waker_t waker = {.fd = -1};
    struct epoll_event event = {0};
    int epoll_fd = -1;
    uint64_t count = 0U;

    EXPECT_EQ(0, lcb_waker_init(&waker));
    EXPECT_TRUE(lcb_waker_fd(&waker) >= 0);
    EXPECT_TRUE((fcntl(lcb_waker_fd(&waker), F_GETFL) & O_NONBLOCK) != 0);
    EXPECT_TRUE((fcntl(lcb_waker_fd(&waker), F_GETFD) & FD_CLOEXEC) != 0);

    EXPECT_EQ(0, lcb_epoll_create(&epoll_fd));
    EXPECT_TRUE(epoll_fd >= 0);
    EXPECT_TRUE((fcntl(epoll_fd, F_GETFD) & FD_CLOEXEC) != 0);
    EXPECT_EQ(0, lcb_epoll_add(epoll_fd, lcb_waker_fd(&waker), EPOLLIN,
                               UINT64_C(0x12345678)));
    EXPECT_EQ(0, lcb_waker_notify(&waker));
    EXPECT_EQ(0, lcb_waker_notify(&waker));
    EXPECT_EQ(1, epoll_wait(epoll_fd, &event, 1, 100));
    EXPECT_EQ(UINT64_C(0x12345678), event.data.u64);
    EXPECT_TRUE((event.events & EPOLLIN) != 0U);

    EXPECT_EQ(0, lcb_waker_consume(&waker, &count));
    EXPECT_EQ(2U, count);
    EXPECT_EQ(EAGAIN, lcb_waker_consume(&waker, &count));
    EXPECT_EQ(0,
              lcb_epoll_modify(epoll_fd, lcb_waker_fd(&waker), EPOLLIN | EPOLLET, 9U));
    EXPECT_EQ(0, lcb_epoll_remove(epoll_fd, lcb_waker_fd(&waker)));

    lcb_waker_destroy(&waker);
    EXPECT_EQ(-1, waker.fd);
    close(epoll_fd);
}

static void test_validation(void) {
    lcb_waker_t invalid = {.fd = -1};
    int epoll_fd = -1;
    uint64_t count = 0U;

    EXPECT_EQ(EINVAL, lcb_epoll_create(NULL));
    EXPECT_EQ(EBADF, lcb_epoll_add(-1, 1, EPOLLIN, 0U));
    EXPECT_EQ(EINVAL, lcb_waker_init(NULL));
    EXPECT_EQ(EBADF, lcb_waker_notify(&invalid));
    EXPECT_EQ(EBADF, lcb_waker_consume(&invalid, &count));
    EXPECT_EQ(EINVAL, lcb_waker_consume(&invalid, NULL));
    EXPECT_EQ(-1, lcb_waker_fd(NULL));
    EXPECT_EQ(0, lcb_epoll_create(&epoll_fd));
    close(epoll_fd);
}

int main(void) {
    test_fd_flags();
    test_epoll_helpers_and_waker();
    test_validation();
    return test_result();
}
