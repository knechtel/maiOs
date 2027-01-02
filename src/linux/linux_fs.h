#ifndef MAIOS_LINUX_FS_H
#define MAIOS_LINUX_FS_H

#include <stdint.h>
#include "ext4_inode.h"

/* Arquivo a executar: inode do ext4 ou nó do tmpfs (node != 0). */
typedef struct { uint32_t inode, node; } linux_exec_file_t;
/* Acha um executável pelo caminho (relativo ao diretório do processo) e confere
 * a permissão de execução, a menos que any_mode. 0 ou -errno. */
int linux_fs_exec_lookup(const char *path, int any_mode, linux_exec_file_t *file);

void linux_fs_init(void);
/* Programa iniciado pelo kernel. */
void linux_fs_process_start(unsigned int task, const char *path, const char *directory);
void linux_fs_process_fork(unsigned int parent, unsigned int child);
void linux_fs_process_exit(unsigned int group, int last_group_reference);
void linux_fs_set_executable_path(const char *path);
/* mknod: arquivos comuns e FIFOs. */
int64_t linux_fs_mknod(uint64_t dirfd, uint64_t user_path, uint64_t mode);
/* O inode que o inotify vai vigiar; 0 ou -errno. */
int64_t linux_fs_watch_key(uint64_t user_path, int follow, int only_directory, uint64_t *key);
int64_t linux_fs_open(uint64_t user_path, uint64_t flags, uint64_t mode);
int64_t linux_fs_openat(uint64_t dirfd, uint64_t user_path,
                        uint64_t flags, uint64_t mode);
int64_t linux_fs_close(uint64_t fd);
int linux_fs_fd_valid(uint64_t fd);
int linux_fs_fd_redirected(uint64_t fd);
/* O descritor é o console (0-2 sem redirecionamento, dup deles ou /dev/tty)?
 * Só vale para quem já descartou sockets, ptys e memfds. */
int linux_fs_fd_console(uint64_t fd);
int64_t linux_fs_dup_to(uint64_t source, uint64_t target);
int64_t linux_fs_read(uint64_t fd, uint64_t user_buffer, uint64_t count,
                      uint64_t offset, int positional);
int64_t linux_fs_write(uint64_t fd, uint64_t user_buffer, uint64_t count,
                       uint64_t offset, int positional);
int64_t linux_fs_seek(uint64_t fd, int64_t offset, uint64_t whence);
int64_t linux_fs_fstat(uint64_t fd, uint64_t user_stat);
/* statfs (is_fd 0, target is a user path) and fstatfs (is_fd 1). */
int64_t linux_fs_statfs(uint64_t target, int is_fd, uint64_t user_buffer);
int64_t linux_fs_getdents64(uint64_t fd, uint64_t user_buffer, uint64_t count);
/* dirfd: AT_FDCWD (-100) ou um diretório aberto. Dispositivos e arquivos de rede
 * gerados devolvem -38: abra-os e use fstat. */
int64_t linux_fs_stat_path(uint64_t dirfd, uint64_t user_path, int follow, uint64_t user_stat);
int64_t linux_fs_access(uint64_t dirfd, uint64_t user_path, uint64_t mode, int follow);
/* Converte, no próprio buffer do usuário (256 bytes), um struct stat em statx. */
int64_t linux_fs_stat_to_statx(uint64_t user_buffer);
/* chmod, chown e utimens: campos de info em which (EXT4_SET_*). user_path 0 age
 * no descritor dirfd. */
int64_t linux_fs_set_attributes(uint64_t dirfd, uint64_t user_path, int follow, unsigned int which,
                                const ext4_info_t *info);
int64_t linux_fs_umask(uint64_t mask);
/* Para /proc: o cache de arquivos, o executável ou o diretório atual de um grupo de
 * arquivos (caminho de até 512 bytes) e o que um descritor dele abriu. */
uint64_t linux_fs_cached_pages(void);
int linux_fs_group_path(unsigned int group, int executable, char *path, size_t capacity);
int linux_fs_fd_path(unsigned int group, unsigned int fd, char *text, size_t capacity);
/* Põe o diretório do processo como diretório atual do ext4 (para o kernel). */
void linux_fs_export_directory(void);
int64_t linux_fs_fcntl(uint64_t fd, uint64_t command, uint64_t argument);
int64_t linux_fs_fsync(uint64_t fd);
/* Grava todos os arquivos abertos e torna o disco durável; 0 se algo falhou. */
int linux_fs_sync(void);
/* Marks a file descriptor close-on-exec (close_range CLOSE_RANGE_CLOEXEC). */
void linux_fs_set_cloexec(uint64_t fd);
/* Closes the calling process's FD_CLOEXEC file descriptors after execve. */
void linux_fs_exec_close(void);
int64_t linux_fs_ftruncate(uint64_t fd, int64_t length);
int64_t linux_fs_map_file(uint64_t fd, uint64_t file_offset,
                          uint64_t user_address, uint64_t length);
/* Maps a read-only cached file copy-on-write into fresh (unmapped) pages.
 * Returns 1 when mapped, 0 when the descriptor is not cached (use the copying
 * path), or a negative errno. */
int64_t linux_fs_map_file_cow(uint64_t fd, uint64_t file_offset, uint64_t user_address,
                              uint64_t length, int writable);
int64_t linux_fs_unlink(uint64_t dirfd, uint64_t user_path, int directory);
int64_t linux_fs_mkdir(uint64_t dirfd, uint64_t user_path, uint64_t mode);
int64_t linux_fs_symlink(uint64_t user_target, uint64_t dirfd, uint64_t user_path);
int64_t linux_fs_link(uint64_t old_dirfd, uint64_t old_path, uint64_t new_dirfd, uint64_t new_path,
                      int follow);
int64_t linux_fs_rename(uint64_t old_dirfd, uint64_t old_path, uint64_t new_dirfd, uint64_t new_path,
                        uint64_t flags);
int64_t linux_fs_readlink(uint64_t dirfd, uint64_t user_path, uint64_t user_buffer, uint64_t count);
/* user_path 0: fchdir(dirfd). */
int64_t linux_fs_chdir(uint64_t dirfd, uint64_t user_path);
int64_t linux_fs_getcwd(uint64_t user_buffer, uint64_t size);

#endif
