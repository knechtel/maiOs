#ifndef MAIOS_LINUX_PTY_H
#define MAIOS_LINUX_PTY_H

#include <stdint.h>

void linux_pty_process_reset(void);
void linux_pty_process_fork(unsigned int parent_task, unsigned int child_task);
void linux_pty_process_exit(unsigned int group, int last_group_reference);
int linux_pty_fd_valid(uint64_t fd);
/* Nome do terminal de um descritor de outro grupo de arquivos, ou 0. */
const char *linux_pty_fd_name(unsigned int group, unsigned int fd);
int linux_pty_read_ready(uint64_t fd);
int linux_pty_write_ready(uint64_t fd);
int64_t linux_pty_open_path(const char *path, uint64_t flags);
int linux_pty_path_is_virtual(uint64_t user_path);
int64_t linux_pty_close(uint64_t fd);
int64_t linux_pty_dup_min(uint64_t fd, uint64_t minimum);
int64_t linux_pty_dup_to(uint64_t fd, uint64_t target);
int64_t linux_pty_read(uint64_t fd, uint64_t buffer, uint64_t count);
int64_t linux_pty_write(uint64_t fd, uint64_t buffer, uint64_t count);
int64_t linux_pty_ioctl(uint64_t fd, uint64_t request, uint64_t argument);
int64_t linux_pty_fstat(uint64_t fd, uint64_t user_stat);

#endif
