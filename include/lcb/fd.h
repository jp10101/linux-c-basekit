#ifndef LCB_FD_H
#define LCB_FD_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

int lcb_fd_set_nonblocking(int fd, bool enabled);
int lcb_fd_set_cloexec(int fd, bool enabled);

int lcb_epoll_create(int *epoll_fd);
int lcb_epoll_add(int epoll_fd, int fd, uint32_t events, uint64_t user_data);
int lcb_epoll_modify(int epoll_fd, int fd, uint32_t events, uint64_t user_data);
int lcb_epoll_remove(int epoll_fd, int fd);

#ifdef __cplusplus
}
#endif

#endif
