#include "lcb/frame.h"

#include "test_support.h"

#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    unsigned int call_count;
    uint8_t types[4];
    uint16_t flags[4];
    uint32_t sizes[4];
    uint8_t payloads[4][32];
    int return_code;
} capture_t;

static int capture_frame(const lcb_frame_view_t *frame, void *context) {
    capture_t *capture = context;
    unsigned int index = capture->call_count;

    EXPECT_TRUE(index < 4U);
    if (index >= 4U) {
        return EOVERFLOW;
    }

    capture->types[index] = frame->type;
    capture->flags[index] = frame->flags;
    capture->sizes[index] = frame->payload_size;
    EXPECT_TRUE(frame->payload_size <= sizeof(capture->payloads[index]));
    if (frame->payload_size > 0U) {
        memcpy(capture->payloads[index], frame->payload, frame->payload_size);
    }
    capture->call_count++;
    return capture->return_code;
}

static size_t make_frame(uint8_t type, uint16_t flags, const void *payload,
                         uint32_t payload_size, uint8_t *output, size_t capacity) {
    size_t encoded_size = 0U;

    EXPECT_EQ(0, lcb_frame_encode(type, flags, payload, payload_size, output, capacity,
                                  &encoded_size));
    return encoded_size;
}

static void test_encoding_is_network_byte_order(void) {
    const uint8_t payload[] = {0xaaU, 0xbbU, 0xccU};
    const uint8_t expected[] = {
        0x4cU, 0x43U, 0x42U, 0x46U, 0x01U, 0x7fU, 0x12U, 0x34U,
        0x00U, 0x00U, 0x00U, 0x03U, 0xaaU, 0xbbU, 0xccU,
    };
    uint8_t output[sizeof(expected)] = {0U};
    size_t encoded_size = 0U;

    EXPECT_EQ(0, lcb_frame_encode(0x7fU, 0x1234U, payload, sizeof(payload), output,
                                  sizeof(output), &encoded_size));
    EXPECT_EQ(sizeof(expected), encoded_size);
    EXPECT_MEMORY_EQ(expected, output, sizeof(expected));

    EXPECT_EQ(EMSGSIZE, lcb_frame_encode(1U, 0U, payload, sizeof(payload), output,
                                         sizeof(output) - 1U, &encoded_size));
}

static void test_fragmented_frame(void) {
    const uint8_t payload[] = "fragmented";
    uint8_t wire[64];
    size_t wire_size;
    size_t index;
    capture_t capture = {0};
    lcb_frame_parser_t *parser = NULL;

    wire_size = make_frame(3U, 0x0020U, payload, (uint32_t)(sizeof(payload) - 1U), wire,
                           sizeof(wire));
    EXPECT_EQ(0, lcb_frame_parser_create(32U, capture_frame, &capture, &parser));

    for (index = 0U; index < wire_size; index++) {
        size_t consumed = 0U;
        EXPECT_EQ(0, lcb_frame_parser_feed(parser, wire + index, 1U, &consumed));
        EXPECT_EQ(1U, consumed);
    }

    EXPECT_EQ(1U, capture.call_count);
    EXPECT_EQ(3U, capture.types[0]);
    EXPECT_EQ(0x0020U, capture.flags[0]);
    EXPECT_EQ(sizeof(payload) - 1U, capture.sizes[0]);
    EXPECT_MEMORY_EQ(payload, capture.payloads[0], sizeof(payload) - 1U);
    lcb_frame_parser_destroy(parser);
}

static void test_sticky_frames_and_empty_payload(void) {
    const uint8_t payload[] = {1U, 2U, 3U};
    uint8_t wire[64];
    size_t first_size;
    size_t second_size;
    size_t consumed = 0U;
    capture_t capture = {0};
    lcb_frame_parser_t *parser = NULL;

    first_size = make_frame(1U, 2U, payload, sizeof(payload), wire, sizeof(wire));
    second_size =
        make_frame(9U, 10U, NULL, 0U, wire + first_size, sizeof(wire) - first_size);

    EXPECT_EQ(0, lcb_frame_parser_create(32U, capture_frame, &capture, &parser));
    EXPECT_EQ(0,
              lcb_frame_parser_feed(parser, wire, first_size + second_size, &consumed));
    EXPECT_EQ(first_size + second_size, consumed);
    EXPECT_EQ(2U, capture.call_count);
    EXPECT_EQ(1U, capture.types[0]);
    EXPECT_EQ(9U, capture.types[1]);
    EXPECT_EQ(0U, capture.sizes[1]);
    lcb_frame_parser_destroy(parser);
}

static void test_rejects_invalid_and_oversized_headers(void) {
    uint8_t wire[LCB_FRAME_HEADER_SIZE] = {
        0x4cU, 0x43U, 0x42U, 0x46U, 0x01U, 0x01U,
        0x00U, 0x00U, 0x00U, 0x00U, 0x10U, 0x00U,
    };
    size_t consumed = 0U;
    capture_t capture = {0};
    lcb_frame_parser_t *parser = NULL;

    EXPECT_EQ(0, lcb_frame_parser_create(1024U, capture_frame, &capture, &parser));
    EXPECT_EQ(EMSGSIZE, lcb_frame_parser_feed(parser, wire, sizeof(wire), &consumed));
    EXPECT_EQ(sizeof(wire), consumed);
    EXPECT_EQ(0U, capture.call_count);

    wire[0] = 0U;
    consumed = 0U;
    EXPECT_EQ(EPROTO, lcb_frame_parser_feed(parser, wire, sizeof(wire), &consumed));
    EXPECT_EQ(sizeof(wire), consumed);

    wire[0] = 0x4cU;
    wire[4] = 2U;
    consumed = 0U;
    EXPECT_EQ(EPROTONOSUPPORT,
              lcb_frame_parser_feed(parser, wire, sizeof(wire), &consumed));
    lcb_frame_parser_destroy(parser);
}

static void test_callback_error_is_propagated_and_parser_recovers(void) {
    const uint8_t payload = 5U;
    uint8_t wire[32];
    size_t wire_size;
    size_t consumed = 0U;
    capture_t capture = {.return_code = ECANCELED};
    lcb_frame_parser_t *parser = NULL;

    wire_size = make_frame(1U, 0U, &payload, 1U, wire, sizeof(wire));
    EXPECT_EQ(0, lcb_frame_parser_create(8U, capture_frame, &capture, &parser));
    EXPECT_EQ(ECANCELED, lcb_frame_parser_feed(parser, wire, wire_size, &consumed));
    EXPECT_EQ(wire_size, consumed);

    capture.return_code = 0;
    consumed = 0U;
    EXPECT_EQ(0, lcb_frame_parser_feed(parser, wire, wire_size, &consumed));
    EXPECT_EQ(2U, capture.call_count);
    lcb_frame_parser_destroy(parser);
}

static void test_validation(void) {
    uint8_t output[LCB_FRAME_HEADER_SIZE];
    size_t size = 0U;
    size_t consumed = 0U;
    capture_t capture = {0};
    lcb_frame_parser_t *parser = NULL;

    EXPECT_EQ(EINVAL,
              lcb_frame_encode(1U, 0U, NULL, 1U, output, sizeof(output), &size));
    EXPECT_EQ(EINVAL, lcb_frame_encode(1U, 0U, NULL, 0U, NULL, sizeof(output), &size));
    EXPECT_EQ(EINVAL, lcb_frame_parser_create(0U, capture_frame, &capture, &parser));
    EXPECT_EQ(EINVAL, lcb_frame_parser_create(8U, NULL, &capture, &parser));
    EXPECT_EQ(EINVAL, lcb_frame_parser_create(8U, capture_frame, &capture, NULL));
    EXPECT_EQ(0, lcb_frame_parser_create(8U, capture_frame, &capture, &parser));
    EXPECT_EQ(EINVAL, lcb_frame_parser_feed(NULL, output, 1U, &consumed));
    EXPECT_EQ(EINVAL, lcb_frame_parser_feed(parser, NULL, 1U, &consumed));
    EXPECT_EQ(EINVAL, lcb_frame_parser_feed(parser, output, 1U, NULL));
    EXPECT_EQ(0, lcb_frame_parser_feed(parser, NULL, 0U, &consumed));
    lcb_frame_parser_destroy(parser);
}

int main(void) {
    test_encoding_is_network_byte_order();
    test_fragmented_frame();
    test_sticky_frames_and_empty_payload();
    test_rejects_invalid_and_oversized_headers();
    test_callback_error_is_propagated_and_parser_recovers();
    test_validation();
    return test_result();
}
