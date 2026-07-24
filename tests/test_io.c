#include "lcb/io.h"

#include "test_support.h"

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

typedef enum {
    MOCK_EINTR,
    MOCK_PROGRESS,
    MOCK_ZERO,
    MOCK_ERROR,
    MOCK_EOF
} mock_action_t;

typedef struct {
    mock_action_t action;
    size_t amount;
    int error;
} mock_step_t;

static mock_step_t mock_steps[8];
static size_t mock_step_count;
static size_t mock_step_index;
static const uint8_t *mock_expected_write_pointer;
static off_t mock_expected_offset;
static const uint8_t mock_read_source[] = {0x10U, 0x20U, 0x30U, 0x40U};
static size_t mock_read_offset;

static void set_steps(const mock_step_t *steps, size_t count) {
    memcpy(mock_steps, steps, count * sizeof(steps[0]));
    mock_step_count = count;
    mock_step_index = 0U;
    mock_expected_write_pointer = NULL;
    mock_expected_offset = 0;
    mock_read_offset = 0U;
}

static ssize_t run_mock(void *buffer, size_t size, bool reading) {
    mock_step_t step;

    EXPECT_TRUE(mock_step_index < mock_step_count);
    if (mock_step_index >= mock_step_count) {
        errno = EIO;
        return -1;
    }

    step = mock_steps[mock_step_index++];
    if (step.action == MOCK_EINTR) {
        errno = EINTR;
        return -1;
    }
    if (step.action == MOCK_ERROR) {
        errno = step.error;
        return -1;
    }
    if (step.action == MOCK_ZERO || step.action == MOCK_EOF) {
        return 0;
    }

    EXPECT_TRUE(step.amount <= size);
    if (reading) {
        memcpy(buffer, mock_read_source + mock_read_offset, step.amount);
        mock_read_offset += step.amount;
    }
    return (ssize_t)step.amount;
}

ssize_t __wrap_write(int fd, const void *buffer, size_t size) {
    (void)fd;
    if (mock_expected_write_pointer == NULL) {
        mock_expected_write_pointer = buffer;
    } else {
        EXPECT_TRUE(buffer == mock_expected_write_pointer);
    }

    {
        ssize_t result = run_mock((void *)buffer, size, false);
        if (result > 0) {
            mock_expected_write_pointer += (size_t)result;
        }
        return result;
    }
}

ssize_t __wrap_pwrite(int fd, const void *buffer, size_t size, off_t offset) {
    (void)fd;
    EXPECT_EQ(mock_expected_offset, offset);
    {
        ssize_t result = run_mock((void *)buffer, size, false);
        if (result > 0) {
            mock_expected_offset += result;
        }
        return result;
    }
}

ssize_t __wrap_read(int fd, void *buffer, size_t size) {
    (void)fd;
    return run_mock(buffer, size, true);
}

static void test_write_retries_and_advances(void) {
    const uint8_t data[] = {1U, 2U, 3U, 4U};
    const mock_step_t steps[] = {
        {MOCK_EINTR, 0U, 0},
        {MOCK_PROGRESS, 1U, 0},
        {MOCK_PROGRESS, 3U, 0},
    };
    size_t written = 0U;

    set_steps(steps, 3U);
    EXPECT_EQ(0, lcb_write_all(10, data, sizeof(data), &written));
    EXPECT_EQ(sizeof(data), written);
    EXPECT_EQ(3U, mock_step_index);
}

static void test_write_reports_partial_progress(void) {
    const uint8_t data[] = {1U, 2U, 3U, 4U};
    const mock_step_t steps[] = {
        {MOCK_PROGRESS, 2U, 0},
        {MOCK_ERROR, 0U, ENOSPC},
    };
    size_t written = 0U;

    set_steps(steps, 2U);
    EXPECT_EQ(ENOSPC, lcb_write_all(10, data, sizeof(data), &written));
    EXPECT_EQ(2U, written);
}

static void test_write_zero_is_an_error(void) {
    const uint8_t data = 1U;
    const mock_step_t steps[] = {{MOCK_ZERO, 0U, 0}};
    size_t written = 0U;

    set_steps(steps, 1U);
    EXPECT_EQ(EIO, lcb_write_all(10, &data, 1U, &written));
    EXPECT_EQ(0U, written);
}

static void test_pwrite_advances_offset(void) {
    const uint8_t data[] = {1U, 2U, 3U};
    const mock_step_t steps[] = {
        {MOCK_PROGRESS, 1U, 0},
        {MOCK_PROGRESS, 2U, 0},
    };
    size_t written = 0U;

    set_steps(steps, 2U);
    mock_expected_offset = 4096;
    EXPECT_EQ(0, lcb_pwrite_all(10, data, sizeof(data), 4096, &written));
    EXPECT_EQ(3U, written);
}

static void test_read_exact(void) {
    uint8_t data[4] = {0U};
    const mock_step_t steps[] = {
        {MOCK_EINTR, 0U, 0},
        {MOCK_PROGRESS, 2U, 0},
        {MOCK_PROGRESS, 2U, 0},
    };
    size_t read_size = 0U;

    set_steps(steps, 3U);
    EXPECT_EQ(0, lcb_read_exact(10, data, sizeof(data), &read_size));
    EXPECT_EQ(sizeof(data), read_size);
    EXPECT_MEMORY_EQ(mock_read_source, data, sizeof(data));
}

static void test_read_eof_reports_progress(void) {
    uint8_t data[4] = {0U};
    const mock_step_t steps[] = {
        {MOCK_PROGRESS, 2U, 0},
        {MOCK_EOF, 0U, 0},
    };
    size_t read_size = 0U;

    set_steps(steps, 2U);
    EXPECT_EQ(ENODATA, lcb_read_exact(10, data, sizeof(data), &read_size));
    EXPECT_EQ(2U, read_size);
}

static void test_validation_and_empty_io(void) {
    uint8_t data = 0U;
    size_t progress = 88U;

    EXPECT_EQ(EINVAL, lcb_write_all(-1, &data, 1U, &progress));
    EXPECT_EQ(0U, progress);
    EXPECT_EQ(EINVAL, lcb_write_all(1, NULL, 1U, &progress));
    EXPECT_EQ(EINVAL, lcb_write_all(1, &data, 1U, NULL));
    EXPECT_EQ(0, lcb_write_all(1, NULL, 0U, &progress));
    EXPECT_EQ(0U, progress);
    EXPECT_EQ(EINVAL, lcb_pwrite_all(1, &data, 1U, -1, &progress));
    EXPECT_EQ(EINVAL, lcb_read_exact(1, NULL, 1U, &progress));
}

int main(void) {
    test_write_retries_and_advances();
    test_write_reports_partial_progress();
    test_write_zero_is_an_error();
    test_pwrite_advances_offset();
    test_read_exact();
    test_read_eof_reports_progress();
    test_validation_and_empty_io();
    return test_result();
}
