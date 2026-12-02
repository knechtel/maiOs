#ifndef MAIOS_LINUX_MEMFD_H
#define MAIOS_LINUX_MEMFD_H

#include <stdint.h>

void linux_memfd_process_reset(void);
int linux_memfd_fd_valid(uint64_t fd);
int64_t linux_memfd_create(uint64_t user_name, uint64_t flags);
int64_t linux_memfd_close(uint64_t fd);
int64_t linux_memfd_ftruncate(uint64_t fd, int64_t length);
int64_t linux_memfd_fstat(uint64_t fd, uint64_t user_stat);
int64_t linux_memfd_read(uint64_t fd, uint64_t buffer, uint64_t count,
                         uint64_t offset, int positional);
int64_t linux_memfd_write(uint64_t fd, uint64_t buffer, uint64_t count,
                          uint64_t offset, int positional);
int64_t linux_memfd_map_shared(uint64_t fd, uint64_t offset,
                               uint64_t address, uint64_t length,
                               int writable);
int linux_memfd_retain(uint64_t fd);

#endif
