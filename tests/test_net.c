#include "lcb/net.h"

#include "test_support.h"

#include <errno.h>
#include <stdint.h>
#include <sys/socket.h>
#include <unistd.h>

typedef struct {
    ssize_t result;
    int error;
} send_step_t;

static send_step_t steps[4];
static size_t step_count;
static size_t step_index;
static const uint8_t *expected_pointer;
static int expected_caller_flags;

static void set_steps(const send_step_t *new_steps, size_t count, int caller_flags) {
    size_t index;

    for (index = 0U; index < count; index++) {
        steps[index] = new_steps[index];
    }
    step_count = count;
    step_index = 0U;
    expected_pointer = NULL;
    expected_caller_flags = caller_flags;
}

ssize_t __wrap_send(int fd, const void *buffer, size_t size, int flags) {
    send_step_t step;

    (void)fd;
    EXPECT_TRUE((flags & MSG_NOSIGNAL) != 0);
    EXPECT_EQ(expected_caller_flags, flags & ~MSG_NOSIGNAL);
    EXPECT_TRUE(step_index < step_count);
    if (step_index >= step_count) {
        errno = EIO;
        return -1;
    }
    if (expected_pointer == NULL) {
        expected_pointer = buffer;
    } else {
        EXPECT_TRUE(expected_pointer == buffer);
    }

    step = steps[step_index++];
    if (step.result > 0) {
        EXPECT_TRUE((size_t)step.result <= size);
        expected_pointer += (size_t)step.result;
        return step.result;
    }
    if (step.result == -1) {
        errno = step.error;
    }
    return step.result;
}

static void test_send_retries_eintr_and_handles_short_send(void) {
    const uint8_t payload[] = {1U, 2U, 3U, 4U};
    const send_step_t send_steps[] = {
        {-1, EINTR},
        {1, 0},
        {3, 0},
    };
    size_t sent_size = 0U;

    set_steps(send_steps, 3U, MSG_DONTWAIT);
    EXPECT_EQ(0, lcb_send_all(10, payload, sizeof(payload), MSG_DONTWAIT, &sent_size));
    EXPECT_EQ(sizeof(payload), sent_size);
}

static void test_send_reports_partial_progress(void) {
    const uint8_t payload[] = {1U, 2U, 3U};
    const send_step_t send_steps[] = {
        {1, 0},
        {-1, EAGAIN},
    };
    size_t sent_size = 0U;

    set_steps(send_steps, 2U, 0);
    EXPECT_EQ(EAGAIN, lcb_send_all(10, payload, sizeof(payload), 0, &sent_size));
    EXPECT_EQ(1U, sent_size);
}

static void test_zero_send_is_broken_connection(void) {
    const uint8_t payload = 1U;
    const send_step_t send_steps[] = {{0, 0}};
    size_t sent_size = 0U;

    set_steps(send_steps, 1U, 0);
    EXPECT_EQ(EPIPE, lcb_send_all(10, &payload, 1U, 0, &sent_size));
    EXPECT_EQ(0U, sent_size);
}

static void test_socket_error_and_validation(void) {
    int socket_fds[2] = {-1, -1};
    int socket_error = 99;
    uint8_t payload = 0U;
    size_t sent_size = 99U;

    EXPECT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, socket_fds));
    EXPECT_EQ(0, lcb_socket_get_error(socket_fds[0], &socket_error));
    EXPECT_EQ(0, socket_error);
    EXPECT_EQ(EBADF, lcb_socket_get_error(-1, &socket_error));
    EXPECT_EQ(EINVAL, lcb_socket_get_error(socket_fds[0], NULL));

    EXPECT_EQ(EINVAL, lcb_send_all(-1, &payload, 1U, 0, &sent_size));
    EXPECT_EQ(0U, sent_size);
    EXPECT_EQ(EINVAL, lcb_send_all(1, NULL, 1U, 0, &sent_size));
    EXPECT_EQ(EINVAL, lcb_send_all(1, &payload, 1U, 0, NULL));
    EXPECT_EQ(0, lcb_send_all(1, NULL, 0U, 0, &sent_size));
    EXPECT_EQ(0U, sent_size);

    close(socket_fds[0]);
    close(socket_fds[1]);
}

int main(void) {
    test_send_retries_eintr_and_handles_short_send();
    test_send_reports_partial_progress();
    test_zero_send_is_broken_connection();
    test_socket_error_and_validation();
    return test_result();
}
