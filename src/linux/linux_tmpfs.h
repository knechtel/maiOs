#ifndef MAIOS_LINUX_TMPFS_H
#define MAIOS_LINUX_TMPFS_H

#include <stddef.h>
#include <stdint.h>

/* RAM-backed filesystem mounted at /tmp.
 *
 * ext4 writes are synchronous and rewrite whole files, so programs that keep
 * scratch data in /tmp (Firefox's profile, SQLite journals, Wayland lock files)
 * used to saturate the disk and starve every other task. Files under /tmp now
 * live only in memory. They last for one Linux session (the program started
 * from the maiOS shell or desktop, with all of its children): the kernel
 * reclaims that session's memory when it ends.
 *
 * Node handles are positive integers; 0 means "no node". Functions returning
 * int64_t give a node handle or 0 on success and a negative Linux errno on
 * failure. */

#define TMPFS_PATH_CAPACITY 512u
#define TMPFS_NAME_MAX 255u

/* Forgets every file without freeing pages. Called when a Linux session ends,
 * because memory_reset_user() reclaims the whole user page pool, including
 * the pages tmpfs took from it. */
void tmpfs_reset(void);

/* Builds the normalized absolute form of `path` (relative paths start at the
 * current ext4 directory). Returns 1 when it lies inside /tmp, 0 when it
 * belongs to ext4, or a negative errno when the path is invalid. */
int tmpfs_canonical(const char *path, char canonical[TMPFS_PATH_CAPACITY]);

int64_t tmpfs_lookup(const char *canonical, int follow_symlinks);
/* mode com S_IFIFO cria um FIFO. */
int64_t tmpfs_create(const char *canonical, int directory, const char *symlink_target, uint16_t mode);
int64_t tmpfs_unlink(const char *canonical, int directory);
int64_t tmpfs_rename(const char *old_canonical, const char *new_canonical);
int64_t tmpfs_readlink(const char *canonical, char *buffer, size_t capacity);

int tmpfs_is_directory(unsigned int node);
uint32_t tmpfs_size(unsigned int node);
/* Capacity and free space in 4 KiB pages, and node totals, for statfs. */
void tmpfs_space(uint64_t *pages, uint64_t *free_pages, uint64_t *nodes, uint64_t *free_nodes);
uint64_t tmpfs_inode(unsigned int node);
void tmpfs_ref(unsigned int node);
void tmpfs_unref(unsigned int node);

void tmpfs_load(unsigned int node, uint32_t offset, uint8_t *data, size_t size);
int64_t tmpfs_store(unsigned int node, uint32_t offset, const uint8_t *data, size_t size);
int64_t tmpfs_truncate(unsigned int node, uint32_t size);
/* Next child of a directory from *position on ("." and ".." included). The
 * position stays valid when other children are removed. kind: 0 file, 1
 * directory, 2 symlink, 3 FIFO. Returns 1 when there is one, 0 at the end. */
int tmpfs_child(unsigned int directory, uint32_t *position, char name[TMPFS_NAME_MAX + 1], int *kind);

typedef struct {
    uint64_t inode;
    uint32_t size, uid, gid, atime, mtime, ctime;
    uint16_t mode, links; /* mode includes the file type */
} tmpfs_info_t;
int tmpfs_info(unsigned int node, tmpfs_info_t *info);
/* which: EXT4_SET_* (ext4_inode.h). */
int tmpfs_set(unsigned int node, unsigned int which, const tmpfs_info_t *info);

#endif
