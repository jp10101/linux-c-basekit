#ifndef LCB_NET_H
#define LCB_NET_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

int lcb_send_all(int socket_fd, const void *buffer, size_t size, int flags,
                 size_t *sent_size);

int lcb_socket_get_error(int socket_fd, int *socket_error);

#ifdef __cplusplus
}
#endif

#endif
