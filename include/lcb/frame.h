#ifndef LCB_FRAME_H
#define LCB_FRAME_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LCB_FRAME_HEADER_SIZE 12U
#define LCB_FRAME_MAGIC 0x4c434246U
#define LCB_FRAME_VERSION 1U

typedef struct lcb_frame_parser lcb_frame_parser_t;

typedef struct {
    uint8_t type;
    uint16_t flags;
    const uint8_t *payload;
    uint32_t payload_size;
} lcb_frame_view_t;

typedef int (*lcb_frame_handler_fn)(const lcb_frame_view_t *frame, void *context);

int lcb_frame_encode(uint8_t type, uint16_t flags, const void *payload,
                     uint32_t payload_size, void *output, size_t output_capacity,
                     size_t *encoded_size);

int lcb_frame_parser_create(uint32_t max_payload_size, lcb_frame_handler_fn handler,
                            void *context, lcb_frame_parser_t **parser);

int lcb_frame_parser_feed(lcb_frame_parser_t *parser, const void *data,
                          size_t data_size, size_t *consumed_size);

void lcb_frame_parser_reset(lcb_frame_parser_t *parser);
void lcb_frame_parser_destroy(lcb_frame_parser_t *parser);

#ifdef __cplusplus
}
#endif

#endif
