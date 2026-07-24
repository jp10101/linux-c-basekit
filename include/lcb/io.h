#ifndef LCB_IO_H
#define LCB_IO_H

#include <stddef.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

int lcb_write_all(int fd, const void *buffer, size_t size, size_t *written_size);
int lcb_pwrite_all(int fd, const void *buffer, size_t size, off_t offset,
                   size_t *written_size);
int lcb_read_exact(int fd, void *buffer, size_t size, size_t *read_size);

#ifdef __cplusplus
}
#endif

#endif
