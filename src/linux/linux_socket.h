#ifndef MAIOS_LINUX_SOCKET_H
#define MAIOS_LINUX_SOCKET_H

#include <stdint.h>
#include "linux_object.h"

void linux_socket_process_reset(void);
void linux_socket_process_fork(unsigned int parent_task, unsigned int child_task);
void linux_socket_process_exit(unsigned int group, int last_group_reference);
int linux_socket_fd_valid(uint64_t fd);
int linux_socket_cloexec(uint64_t fd);
void linux_socket_set_cloexec(uint64_t fd, int enabled);
/* Fecha os descritores FD_CLOEXEC do processo depois do execve. */
void linux_socket_exec_close(void);
void linux_socket_mark_pipe(uint64_t fd);
int linux_socket_is_pipe(uint64_t fd);
uint64_t linux_socket_inode(uint64_t fd);
/* Um descritor de outro grupo de arquivos: o que ele é (como em /proc/PID/fd) e
 * o inode, que é 0 se o nome já basta. 0: não é daqui. */
const char *linux_socket_fd_kind(unsigned int group, unsigned int fd, uint64_t *inode);
/* Descritor novo para um objeto de linux_object.h (O_NONBLOCK e O_CLOEXEC em
 * flags). Sem descritor livre, solta o objeto e devolve -EMFILE. */
int64_t linux_socket_install_object(unsigned int handle, uint64_t flags);
unsigned int linux_socket_object(uint64_t fd); /* 0: não é um deles */
/* open() de um FIFO: pode dormir até a outra ponta ser aberta. */
int64_t linux_socket_open_fifo(const linux_object_stat_t *file, uint64_t flags);
int linux_socket_read_ready(uint64_t fd);
int linux_socket_write_ready(uint64_t fd);
/* Linux poll bits (POLLIN, POLLOUT, POLLERR, POLLHUP, POLLRDHUP) for a socket. */
uint32_t linux_socket_poll(uint64_t fd);
/* 0 para os sockets TCP da pilha antiga, cujo poll não reflete os dados. */
int linux_socket_poll_supported(uint64_t fd);
int64_t linux_socket_ioctl(uint64_t fd, uint64_t request, uint64_t argument);
int64_t linux_socket_close(uint64_t fd);
int64_t linux_socket_dup_min(uint64_t fd, uint64_t minimum);
int64_t linux_socket_dup_to(uint64_t fd, uint64_t target);
int64_t linux_socket_getfl(uint64_t fd);
int64_t linux_socket_setfl(uint64_t fd, uint64_t flags);
int64_t linux_socket_read(uint64_t fd, uint64_t buffer, uint64_t count);
int64_t linux_socket_write(uint64_t fd, uint64_t buffer, uint64_t count);
int64_t linux_socket_syscall(uint64_t number, uint64_t a1, uint64_t a2,
                             uint64_t a3, uint64_t a4, uint64_t a5,
                             uint64_t a6);

#endif
