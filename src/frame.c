#include "lcb/frame.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

struct lcb_frame_parser {
    uint32_t max_payload_size;
    lcb_frame_handler_fn handler;
    void *context;
    uint8_t header[LCB_FRAME_HEADER_SIZE];
    size_t header_size;
    uint8_t type;
    uint16_t flags;
    uint8_t *payload;
    uint32_t payload_size;
    size_t payload_received;
};

static uint16_t load_u16_be(const uint8_t *bytes) {
    return (uint16_t)(((uint16_t)bytes[0] << 8U) | (uint16_t)bytes[1]);
}

static uint32_t load_u32_be(const uint8_t *bytes) {
    return ((uint32_t)bytes[0] << 24U) | ((uint32_t)bytes[1] << 16U) |
           ((uint32_t)bytes[2] << 8U) | (uint32_t)bytes[3];
}

static void store_u16_be(uint8_t *bytes, uint16_t value) {
    bytes[0] = (uint8_t)(value >> 8U);
    bytes[1] = (uint8_t)value;
}

static void store_u32_be(uint8_t *bytes, uint32_t value) {
    bytes[0] = (uint8_t)(value >> 24U);
    bytes[1] = (uint8_t)(value >> 16U);
    bytes[2] = (uint8_t)(value >> 8U);
    bytes[3] = (uint8_t)value;
}

static void clear_current_frame(lcb_frame_parser_t *parser) {
    free(parser->payload);
    parser->payload = NULL;
    parser->header_size = 0U;
    parser->type = 0U;
    parser->flags = 0U;
    parser->payload_size = 0U;
    parser->payload_received = 0U;
}

int lcb_frame_encode(uint8_t type, uint16_t flags, const void *payload,
                     uint32_t payload_size, void *output, size_t output_capacity,
                     size_t *encoded_size) {
    uint8_t *bytes = output;
    size_t required_size = LCB_FRAME_HEADER_SIZE + (size_t)payload_size;

    if (encoded_size == NULL) {
        return EINVAL;
    }
    *encoded_size = 0U;
    if (output == NULL || (payload == NULL && payload_size != 0U)) {
        return EINVAL;
    }
    if (output_capacity < required_size) {
        return EMSGSIZE;
    }

    store_u32_be(bytes, LCB_FRAME_MAGIC);
    bytes[4] = LCB_FRAME_VERSION;
    bytes[5] = type;
    store_u16_be(bytes + 6U, flags);
    store_u32_be(bytes + 8U, payload_size);
    if (payload_size != 0U) {
        memmove(bytes + LCB_FRAME_HEADER_SIZE, payload, payload_size);
    }
    *encoded_size = required_size;
    return 0;
}

int lcb_frame_parser_create(uint32_t max_payload_size, lcb_frame_handler_fn handler,
                            void *context, lcb_frame_parser_t **parser) {
    lcb_frame_parser_t *created_parser;

    if (parser == NULL) {
        return EINVAL;
    }
    *parser = NULL;
    if (max_payload_size == 0U || handler == NULL) {
        return EINVAL;
    }

    created_parser = calloc(1U, sizeof(*created_parser));
    if (created_parser == NULL) {
        return ENOMEM;
    }
    created_parser->max_payload_size = max_payload_size;
    created_parser->handler = handler;
    created_parser->context = context;
    *parser = created_parser;
    return 0;
}

static int parse_header(lcb_frame_parser_t *parser) {
    uint32_t magic = load_u32_be(parser->header);

    if (magic != LCB_FRAME_MAGIC) {
        clear_current_frame(parser);
        return EPROTO;
    }
    if (parser->header[4] != LCB_FRAME_VERSION) {
        clear_current_frame(parser);
        return EPROTONOSUPPORT;
    }

    parser->type = parser->header[5];
    parser->flags = load_u16_be(parser->header + 6U);
    parser->payload_size = load_u32_be(parser->header + 8U);
    if (parser->payload_size > parser->max_payload_size) {
        clear_current_frame(parser);
        return EMSGSIZE;
    }
    if (parser->payload_size != 0U) {
        parser->payload = malloc(parser->payload_size);
        if (parser->payload == NULL) {
            clear_current_frame(parser);
            return ENOMEM;
        }
    }
    return 0;
}

static int deliver_frame(lcb_frame_parser_t *parser) {
    lcb_frame_view_t frame = {
        .type = parser->type,
        .flags = parser->flags,
        .payload = parser->payload,
        .payload_size = parser->payload_size,
    };
    uint8_t *payload = parser->payload;
    int handler_result;

    parser->payload = NULL;
    parser->header_size = 0U;
    parser->type = 0U;
    parser->flags = 0U;
    parser->payload_size = 0U;
    parser->payload_received = 0U;

    handler_result = parser->handler(&frame, parser->context);
    free(payload);
    return handler_result;
}

int lcb_frame_parser_feed(lcb_frame_parser_t *parser, const void *data,
                          size_t data_size, size_t *consumed_size) {
    const uint8_t *bytes = data;

    if (consumed_size == NULL) {
        return EINVAL;
    }
    *consumed_size = 0U;
    if (parser == NULL || (data == NULL && data_size != 0U)) {
        return EINVAL;
    }

    while (*consumed_size < data_size) {
        if (parser->header_size < LCB_FRAME_HEADER_SIZE) {
            size_t remaining_header = LCB_FRAME_HEADER_SIZE - parser->header_size;
            size_t available = data_size - *consumed_size;
            size_t copy_size =
                remaining_header < available ? remaining_header : available;

            memcpy(parser->header + parser->header_size, bytes + *consumed_size,
                   copy_size);
            parser->header_size += copy_size;
            *consumed_size += copy_size;
            if (parser->header_size != LCB_FRAME_HEADER_SIZE) {
                continue;
            }

            {
                int header_result = parse_header(parser);
                if (header_result != 0) {
                    return header_result;
                }
            }
            if (parser->payload_size == 0U) {
                int handler_result = deliver_frame(parser);
                if (handler_result != 0) {
                    return handler_result;
                }
            }
            continue;
        }

        {
            size_t remaining_payload =
                (size_t)parser->payload_size - parser->payload_received;
            size_t available = data_size - *consumed_size;
            size_t copy_size =
                remaining_payload < available ? remaining_payload : available;

            memcpy(parser->payload + parser->payload_received, bytes + *consumed_size,
                   copy_size);
            parser->payload_received += copy_size;
            *consumed_size += copy_size;
        }

        if (parser->payload_received == parser->payload_size) {
            int handler_result = deliver_frame(parser);
            if (handler_result != 0) {
                return handler_result;
            }
        }
    }
    return 0;
}

void lcb_frame_parser_reset(lcb_frame_parser_t *parser) {
    if (parser != NULL) {
        clear_current_frame(parser);
    }
}

void lcb_frame_parser_destroy(lcb_frame_parser_t *parser) {
    if (parser != NULL) {
        clear_current_frame(parser);
        free(parser);
    }
}
