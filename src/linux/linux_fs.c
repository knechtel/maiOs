#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "ext4.h"
#include "linux_compat.h"
#include "linux_elf.h"
#include "linux_fs.h"
#include "linux_memfd.h"
#include "linux_pty.h"
#include "linux_job.h"
#include "linux_socket.h"
#include "linux_tmpfs.h"
#include "net.h"
#include "scheduler.h"
#include "fslock.h"
#include "memory.h"

#define LINUX_EBADF 9
#define LINUX_EFAULT 14
#define LINUX_EINVAL 22
#define LINUX_ENOENT 2
#define LINUX_ENOMEM 12
#define LINUX_ENAMETOOLONG 36
#define LINUX_ERANGE 34
#define LINUX_EIO 5
#define LINUX_EISDIR 21
#define LINUX_ENOTDIR 20
/* File descriptors live in two ranges: 3-34 and 408-511. The numbers between
 * belong to ptys (35-63), sockets (64-127), eventfd/epoll (128-143) and memfd
 * (152-407); /dev/null uses 512+. FD_LIMIT bounds the per-process table. */
#define FD_FIRST 3
#define FD_LOW_END 35
#define FD_HIGH_FIRST 408
#define FD_LIMIT 512
#define FD_COUNT ((FD_LOW_END - FD_FIRST) + (FD_LIMIT - FD_HIGH_FIRST))
/* Open file objects shared by all processes (descriptor entries are uint8_t,
 * with the two highest values reserved). Firefox and its child processes
 * together keep far more than one process's 32 descriptors open. */
#define FILE_OBJECT_COUNT 192u
/* Caminhos de até 511 bytes, como o ext4 aceita (o Linux vai a 4095). Com 128,
 * o gem install rails falhava com ENAMETOOLONG nos arquivos dos gems. */
#define LINUX_PATH_MAX 512u
/* Entradas por diretório que o getdents enxerga, e o maior registro dirent64
 * (cabeçalho de 19 bytes + nome de 255 + NUL, alinhado a 8). */
#define GETDENTS_ENTRIES 1024u
#define DIRENT_RECORD_MAX 280u
#define FD_DEVNULL UINT8_MAX
/* O console num descritor que não é 0-2 (dup, /dev/tty). Em 0-2 ele é a
 * entrada vazia. */
#define FD_CONSOLE (UINT8_MAX - 1u)
_Static_assert(FILE_OBJECT_COUNT < FD_CONSOLE, "entradas reservadas");
#define FILE_PAGE_COUNT 65536u
#define FILE_MAX_SIZE (FILE_PAGE_COUNT * 4096u)
#define FILE_INDEX_SLOTS 512u /* page addresses per index page */
#define FILE_INDEX_PAGES (FILE_PAGE_COUNT / FILE_INDEX_SLOTS)
#define FILE_BLOCK_SIZE 1024u
#define DEVNULL_FIRST 512u
#define DEVNULL_COUNT 8u
#define O_ACCMODE 3u
#define O_WRONLY 1u
#define O_RDWR 2u
#define O_CREAT 0x40u
#define O_EXCL 0x80u
#define O_TRUNC 0x200u
#define O_APPEND 0x400u
#define O_DIRECTORY 0x10000u

typedef struct {
    uint8_t used, readable, writable, modified, directory;
    uint8_t random_device; /* /dev/urandom or /dev/random */
    uint8_t cache;         /* page cache entry plus one for read-only ext4 files */
    uint32_t flags;
    uint32_t size, position, page_count, inode;
    /* Bytes alterados desde a última gravação no ext4 ([start, end)); só os
     * blocos desse trecho são regravados. Sem isso, cada fsync regravava o
     * arquivo inteiro, e um download com fsync frequente ficava quadrático. */
    uint32_t dirty_start, dirty_end;
    uint32_t write_errors; /* falhas de gravação já relatadas (ext4_sync) */
    uint32_t tmpfs; /* tmpfs node handle; data lives in the node, not in pages[] */
    /* Two-level page table, allocated on demand: index page -> data pages. */
    uint64_t index_pages[FILE_INDEX_PAGES];
    char path[LINUX_PATH_MAX];
} linux_file_t;

typedef struct {
    uint64_t st_dev, st_ino, st_nlink;
    uint32_t st_mode, st_uid, st_gid, pad0;
    uint64_t st_rdev, st_size, st_blksize, st_blocks;
    int64_t atime_sec, atime_nsec, mtime_sec, mtime_nsec;
    int64_t ctime_sec, ctime_nsec, reserved[3];
} linux_stat_t;

typedef struct {
    uint32_t mask, blksize;
    uint64_t attributes;
    uint32_t nlink, uid, gid;
    uint16_t mode, spare0;
    uint64_t ino, size, blocks, attributes_mask;
    struct { int64_t seconds; uint32_t nanoseconds, reserved; } atime, btime, mtime, ctime;
    uint32_t rdev_major, rdev_minor, dev_major, dev_minor;
    uint64_t mount_id;
    uint32_t dio_mem_align, dio_offset_align;
    uint64_t spare[12];
} linux_statx_t;

_Static_assert(sizeof(linux_statx_t) == 256, "Linux statx ABI must be 256 bytes");

/* Page cache for ext4 files opened read-only.
 *
 * Every process of a browser opens and maps the same large files (libxul.so,
 * omni.ja). Copying them per open and again per mmap exhausted the user page
 * pool, and reread them from disk each time. Cached pages are loaded once per
 * Linux session and mapped copy-on-write: the cache holds one reference on
 * each page, so a process's first write gets a private copy and the cached
 * contents never change. */
#define CACHE_COUNT 64u
#define CACHE_PAGE_BUDGET 262144u /* 1 GiB of file data */

typedef struct {
    uint8_t used;
    uint16_t opens;
    uint32_t inode, size, page_count;
    uint64_t last_use;
    uint64_t index_pages[FILE_INDEX_PAGES];
} file_cache_t;

static file_cache_t caches[CACHE_COUNT];
static uint32_t cache_pages;

static linux_file_t files[FILE_OBJECT_COUNT];
static uint16_t file_refs[FILE_OBJECT_COUNT];
static uint8_t file_fds[MAIOS_TASK_LIMIT][FD_LIMIT];
static uint8_t devnull_fds[MAIOS_TASK_LIMIT][DEVNULL_COUNT];
static uint8_t file_cloexec[MAIOS_TASK_LIMIT][FD_LIMIT]; /* FD_CLOEXEC per descriptor */
static char executable_paths[MAIOS_TASK_LIMIT][128];

static unsigned int files_group(void)
{
    return task_linux_files_group(task_current_id());
}

static void linux_fs_set_executable_path_unlocked(const char *path)
{
    unsigned int group = files_group();
    if (group >= MAIOS_TASK_LIMIT) return;
    char *destination = executable_paths[group];
    size_t i = 0;
    if (path && *path) {
        /* /proc/self/exe é sempre absoluto; a glibc aborta se não for. */
        if (*path != '/') {
            char directory[LINUX_PATH_MAX];
            if (ext4_pwd(directory, sizeof(directory)))
                while (directory[i] && i + 2 < sizeof(executable_paths[0])) {
                    destination[i] = directory[i];
                    ++i;
                }
            if (!i || destination[i - 1] != '/') destination[i++] = '/';
            while (path[0] == '.' && path[1] == '/') path += 2;
        }
        while (*path && i + 1 < sizeof(executable_paths[0])) destination[i++] = *path++;
    }
    destination[i] = 0;
}

/* A entrada aponta para files[]? */
static int entry_is_file(uint8_t entry) { return entry && entry < FD_CONSOLE; }

static int is_console(unsigned int group, uint64_t fd)
{
    return group < MAIOS_TASK_LIMIT && fd < FD_LIMIT &&
           (file_fds[group][fd] == FD_CONSOLE || (fd < 3 && !file_fds[group][fd]));
}

static int is_devnull(unsigned int group, uint64_t fd)
{
    if (group >= MAIOS_TASK_LIMIT) return 0;
    if (fd < FD_LIMIT) return file_fds[group][fd] == FD_DEVNULL;
    return fd >= DEVNULL_FIRST && fd < DEVNULL_FIRST + DEVNULL_COUNT &&
           devnull_fds[group][fd - DEVNULL_FIRST];
}

static int linux_fs_fd_redirected_unlocked(uint64_t fd)
{
    unsigned int group = files_group();
    return group < MAIOS_TASK_LIMIT && fd < FD_LIMIT && file_fds[group][fd] != 0 &&
           file_fds[group][fd] != FD_CONSOLE;
}

static int copy_user_string(uint64_t source, char *destination, size_t capacity)
{
    for (size_t i = 0; i < capacity; ++i) {
        if (!memory_copy_from_user(&destination[i], source + i, 1)) return -LINUX_EFAULT;
        if (!destination[i]) return 0;
    }
    return -LINUX_ENAMETOOLONG;
}

static int split_parent(const char *path, char *parent, char *leaf)
{
    char work[LINUX_PATH_MAX];
    size_t length = 0;
    while (path[length] && length < sizeof(work) - 1) { work[length] = path[length]; ++length; }
    if (!length || path[length]) return 0;
    work[length] = 0;
    char *slash = 0;
    for (size_t i = 0; i < length; ++i) if (work[i] == '/') slash = &work[i];
    char *name = slash ? slash + 1 : work;
    size_t name_length = 0;
    while (name[name_length]) ++name_length;
    if (!name_length || name_length > EXT4_NAME_MAX || (name_length == 1 && name[0] == '.') ||
        (name_length == 2 && name[0] == '.' && name[1] == '.')) return 0;
    for (size_t i = 0; i <= name_length; ++i) leaf[i] = name[i];
    if (slash) {
        size_t parent_length = slash == work ? 1 : (size_t)(slash - work);
        if (parent_length == 1 && slash == work) parent[0] = '/';
        else for (size_t i = 0; i < parent_length; ++i) parent[i] = work[i];
        parent[parent_length] = 0;
    } else {
        if (!ext4_pwd(parent, LINUX_PATH_MAX)) return 0;
    }
    return 1;
}

static int path_enter(const char *path, char *old_directory, char *basename)
{
    if (!path || !*path || !ext4_pwd(old_directory, LINUX_PATH_MAX)) return 0;
    size_t length = 0;
    while (path[length] && length < LINUX_PATH_MAX - 1) ++length;
    if (!length || path[length]) return 0;
    char work[LINUX_PATH_MAX];
    for (size_t i = 0; i <= length; ++i) work[i] = path[i];
    char *slash = 0;
    for (size_t i = 0; i < length; ++i) if (work[i] == '/') slash = &work[i];
    char *leaf = slash ? slash + 1 : work;
    if (!*leaf || (*leaf == '.' && !leaf[1]) ||
        (*leaf == '.' && leaf[1] == '.' && !leaf[2])) return 0;
    size_t leaf_length = 0;
    while (leaf[leaf_length]) ++leaf_length;
    if (leaf_length > EXT4_NAME_MAX) return 0;
    for (size_t i = 0; i <= leaf_length; ++i) basename[i] = leaf[i];
    if (slash) {
        if (slash == work) slash[1] = 0;
        else *slash = 0;
        if (!ext4_chdir(work)) return 0;
    }
    return 1;
}

static void path_leave(const char *old_directory)
{
    ext4_chdir(old_directory);
}

static uint64_t *page_slot(linux_file_t *file, uint32_t index, int allocate)
{
    uint32_t outer = index / FILE_INDEX_SLOTS;
    if (outer >= FILE_INDEX_PAGES) return 0;
    if (!file->index_pages[outer]) {
        if (!allocate) return 0;
        file->index_pages[outer] = memory_alloc_page(); /* zero-filled */
        if (!file->index_pages[outer]) return 0;
    }
    return (uint64_t *)(uintptr_t)file->index_pages[outer] + index % FILE_INDEX_SLOTS;
}

static uint64_t cache_page(const file_cache_t *entry, uint32_t index)
{
    uint32_t outer = index / FILE_INDEX_SLOTS;
    if (index >= entry->page_count || !entry->index_pages[outer]) return 0;
    return ((const uint64_t *)(uintptr_t)entry->index_pages[outer])[index % FILE_INDEX_SLOTS];
}

static uint8_t *file_page(linux_file_t *file, uint32_t index)
{
    if (file->cache) return (uint8_t *)(uintptr_t)cache_page(&caches[file->cache - 1u], index);
    uint64_t *slot = page_slot(file, index, 0);
    return (uint8_t *)(uintptr_t)(slot ? *slot : 0);
}

static void cache_drop(file_cache_t *entry)
{
    for (uint32_t i = 0; i < entry->page_count; ++i) {
        uint64_t page = cache_page(entry, i);
        if (page) memory_page_unref(page); /* freed once no mapping uses it */
    }
    for (uint32_t i = 0; i < FILE_INDEX_PAGES; ++i)
        if (entry->index_pages[i]) memory_free_page(entry->index_pages[i]);
    cache_pages -= entry->page_count;
    memset(entry, 0, sizeof(*entry));
}

static void cache_invalidate(uint32_t inode)
{
    if (!inode) return;
    for (unsigned int i = 0; i < CACHE_COUNT; ++i)
        if (caches[i].used && caches[i].inode == inode) {
            if (caches[i].opens) caches[i].inode = 0; /* keep for current readers only */
            else cache_drop(&caches[i]);
        }
}

/* Finds or loads the cache entry for a file in the current ext4 directory.
 * Returns its index, or a negative errno (-ENOMEM: caller should fall back
 * to a private copy). */
static int cache_acquire(const char *path, const char *basename, uint32_t size)
{
    uint32_t inode;
    if (!ext4_inode_number(path, &inode) || !inode) return -LINUX_ENOMEM;
    uint64_t now = scheduler_ticks();
    for (unsigned int i = 0; i < CACHE_COUNT; ++i)
        if (caches[i].used && caches[i].inode == inode && caches[i].size == size) {
            ++caches[i].opens;
            caches[i].last_use = now;
            return (int)i;
        }
    uint32_t pages = (size + 4095u) / 4096u;
    if (pages > FILE_PAGE_COUNT) return -LINUX_ENOMEM;
    /* Evict least recently used, unopened entries to stay within budget. */
    while (cache_pages + pages > CACHE_PAGE_BUDGET) {
        file_cache_t *victim = 0;
        for (unsigned int i = 0; i < CACHE_COUNT; ++i)
            if (caches[i].used && !caches[i].opens &&
                (!victim || caches[i].last_use < victim->last_use)) victim = &caches[i];
        if (!victim) break;
        cache_drop(victim);
    }
    file_cache_t *entry = 0;
    for (unsigned int i = 0; i < CACHE_COUNT && !entry; ++i)
        if (!caches[i].used) entry = &caches[i];
    if (!entry) {
        for (unsigned int i = 0; i < CACHE_COUNT; ++i)
            if (!caches[i].opens && (!entry || caches[i].last_use < entry->last_use)) entry = &caches[i];
        if (!entry) return -LINUX_ENOMEM;
        cache_drop(entry);
    }
    entry->used = 1;
    entry->inode = inode;
    entry->size = size;
    uint32_t file_size = 0;
    int started = ext4_read_start(basename, &file_size);
    if (!started || file_size != size) {
        if (started) ext4_read_end();
        memset(entry, 0, sizeof(*entry));
        return -LINUX_EIO;
    }
    uint8_t block[FILE_BLOCK_SIZE];
    uint32_t offset = 0;
    int result = 0;
    while (offset < size) {
        uint32_t index = offset / 4096u;
        if (!(offset & 4095u)) {
            uint32_t outer = index / FILE_INDEX_SLOTS;
            if (!entry->index_pages[outer] && !(entry->index_pages[outer] = memory_alloc_page())) {
                result = -LINUX_ENOMEM; break;
            }
            uint64_t page = memory_alloc_page();
            if (!page) { result = -LINUX_ENOMEM; break; }
            (void)memory_page_ref(page); /* the cache's own reference */
            ((uint64_t *)(uintptr_t)entry->index_pages[outer])[index % FILE_INDEX_SLOTS] = page;
            entry->page_count = index + 1u;
            ++cache_pages;
        }
        if (!ext4_read_block(offset / FILE_BLOCK_SIZE, block)) { result = -LINUX_EIO; break; }
        uint32_t count = size - offset < FILE_BLOCK_SIZE ? size - offset : FILE_BLOCK_SIZE;
        memcpy((uint8_t *)(uintptr_t)cache_page(entry, index) + (offset & 4095u), block, count);
        offset += count;
    }
    ext4_read_end();
    if (result) { cache_drop(entry); return result; }
    entry->opens = 1;
    entry->last_use = now;
    return (int)(entry - caches);
}

static int reserve_pages(linux_file_t *file, uint32_t required)
{
    if (required > FILE_PAGE_COUNT) return 0;
    while (file->page_count < required) {
        uint64_t *slot = page_slot(file, file->page_count, 1);
        if (!slot) return 0;
        uint64_t page = memory_alloc_page();
        if (!page) return 0;
        *slot = page;
        ++file->page_count;
    }
    return 1;
}

static void free_pages_from(linux_file_t *file, uint32_t first)
{
    for (uint32_t i = first; i < file->page_count; ++i) {
        uint64_t *slot = page_slot(file, i, 0);
        if (slot && *slot) { memory_free_page(*slot); *slot = 0; }
    }
    if (first < file->page_count) file->page_count = first;
}

static void release_file_pages(linux_file_t *file)
{
    free_pages_from(file, 0);
    for (uint32_t i = 0; i < FILE_INDEX_PAGES; ++i)
        if (file->index_pages[i]) { memory_free_page(file->index_pages[i]); file->index_pages[i] = 0; }
}

static void discard_file(linux_file_t *file)
{
    if (file->tmpfs) tmpfs_unref(file->tmpfs);
    if (file->cache && caches[file->cache - 1u].opens) --caches[file->cache - 1u].opens;
    release_file_pages(file);
    for (size_t i = 0; i < sizeof(*file); ++i) ((uint8_t *)file)[i] = 0;
}

static void file_store(linux_file_t *file, uint32_t offset, const uint8_t *data, size_t size)
{
    while (size) {
        uint32_t page_index = offset / 4096u;
        size_t page_offset = offset & 4095u;
        size_t count = 4096u - page_offset;
        if (count > size) count = size;
        uint8_t *destination = file_page(file, page_index) + page_offset;
        for (size_t i = 0; i < count; ++i) destination[i] = data[i];
        offset += (uint32_t)count; data += count; size -= count;
    }
}

static void file_load(linux_file_t *file, uint32_t offset, uint8_t *data, size_t size)
{
    while (size) {
        uint32_t page_index = offset / 4096u;
        size_t page_offset = offset & 4095u;
        size_t count = 4096u - page_offset;
        if (count > size) count = size;
        const uint8_t *source = file_page(file, page_index) + page_offset;
        for (size_t i = 0; i < count; ++i) data[i] = source[i];
        offset += (uint32_t)count; data += count; size -= count;
    }
}

static void mark_dirty(linux_file_t *file, uint32_t start, uint32_t end)
{
    if (start >= end) return;
    if (file->dirty_start >= file->dirty_end) {
        file->dirty_start = start;
        file->dirty_end = end;
        return;
    }
    if (start < file->dirty_start) file->dirty_start = start;
    if (end > file->dirty_end) file->dirty_end = end;
}

static int flush_file(linux_file_t *file)
{
    if (!file->used || !file->modified || file->tmpfs) return 1;
    char old_directory[LINUX_PATH_MAX], basename[EXT4_NAME_MAX + 1];
    if (!path_enter(file->path, old_directory, basename)) return 0;
    if (!ext4_write_begin(basename)) { path_leave(old_directory); return 0; }
    uint8_t block[FILE_BLOCK_SIZE];
    int ok = 1;
    uint32_t blocks = (file->size + FILE_BLOCK_SIZE - 1) / FILE_BLOCK_SIZE;
    uint32_t first = file->dirty_start / FILE_BLOCK_SIZE;
    uint32_t last = (file->dirty_end + FILE_BLOCK_SIZE - 1) / FILE_BLOCK_SIZE;
    if (file->dirty_start >= file->dirty_end) first = last = 0;
    if (last > blocks) last = blocks;
    for (uint32_t i = first; i < last; ++i) {
        size_t count = file->size - i * FILE_BLOCK_SIZE;
        if (count > sizeof(block)) count = sizeof(block);
        file_load(file, i * FILE_BLOCK_SIZE, block, count);
        if (!ext4_write_block(i, block, count)) { ok = 0; break; }
    }
    /* O tamanho vai para o inode mesmo sem blocos alterados (O_TRUNC); se um
     * bloco falhou, ele fica com o conteúdo antigo e a chamada dá EIO. */
    ok = ext4_write_finish(file->size) && ok;
    path_leave(old_directory);
    cache_invalidate(file->inode);
    if (ok) {
        file->modified = 0;
        file->dirty_start = file->dirty_end = 0;
    }
    return ok;
}

static int release_file(unsigned int index)
{
    if (--file_refs[index]) return 1;
    int ok = flush_file(&files[index]);
    discard_file(&files[index]);
    return ok;
}

static void linux_fs_process_reset_unlocked(void)
{
    memset(file_fds, 0, sizeof(file_fds));
    memset(file_cloexec, 0, sizeof(file_cloexec));
    memset(file_refs, 0, sizeof(file_refs));
    memset(devnull_fds, 0, sizeof(devnull_fds));
    memset(executable_paths, 0, sizeof(executable_paths));
    for (size_t i = 0; i < FILE_OBJECT_COUNT; ++i) {
        if (files[i].used) flush_file(&files[i]);
        discard_file(&files[i]);
    }
    /* Called when a Linux session starts or ends; memory_reset_user() then
     * reclaims every user page, including cached and tmpfs ones. */
    memset(caches, 0, sizeof(caches));
    cache_pages = 0;
    tmpfs_reset();
}

static void linux_fs_process_fork_unlocked(unsigned int parent, unsigned int child)
{
    unsigned int source = task_linux_files_group(parent);
    unsigned int target = task_linux_files_group(child);
    if (source >= MAIOS_TASK_LIMIT || target >= MAIOS_TASK_LIMIT || source == target) return;
    for (unsigned int i = 0; i < FD_LIMIT; ++i) {
        uint8_t entry = file_fds[source][i];
        file_fds[target][i] = entry;
        file_cloexec[target][i] = file_cloexec[source][i];
        if (entry_is_file(entry)) ++file_refs[entry - 1u];
    }
    memcpy(devnull_fds[target], devnull_fds[source], sizeof(devnull_fds[0]));
    memcpy(executable_paths[target], executable_paths[source], sizeof(executable_paths[0]));
}

static void linux_fs_process_exit_unlocked(unsigned int group, int last_group_reference)
{
    if (group >= MAIOS_TASK_LIMIT || !last_group_reference) return;
    for (unsigned int i = 0; i < FD_LIMIT; ++i) {
        uint8_t entry = file_fds[group][i];
        if (!entry) continue;
        file_fds[group][i] = 0;
        if (entry_is_file(entry)) (void)release_file(entry - 1u);
    }
    memset(devnull_fds[group], 0, sizeof(devnull_fds[0]));
    executable_paths[group][0] = 0;
}

/* Menor descritor livre a partir de minimum, ou -1. */
static int find_descriptor(unsigned int group, uint64_t minimum)
{
    for (uint64_t fd = minimum < FD_FIRST ? FD_FIRST : minimum; fd < FD_LIMIT; ++fd) {
        if (fd >= FD_LOW_END && fd < FD_HIGH_FIRST) fd = FD_HIGH_FIRST;
        if (!file_fds[group][fd] && !linux_socket_fd_valid(fd) && !linux_memfd_fd_valid(fd))
            return (int)fd;
    }
    return -1;
}

static int find_file_slot(unsigned int group, unsigned int *descriptor)
{
    static unsigned int fd_reported, object_reported;
    if (group >= MAIOS_TASK_LIMIT) return -1;
    unsigned int fd = FD_FIRST;
    while (fd < FD_LIMIT &&
           (file_fds[group][fd] || linux_socket_fd_valid(fd) || linux_memfd_fd_valid(fd)))
        fd = fd + 1 == FD_LOW_END ? FD_HIGH_FIRST : fd + 1;
    if (fd == FD_LIMIT) {
        if (!fd_reported) { /* show what the process holds, once */
            extern void maios_linux_console_write(const char *text, size_t length);
            unsigned int counts[4] = {0}; /* file, /dev/null, socket, memfd */
            for (unsigned int i = FD_FIRST; i < FD_LIMIT; i = i + 1 == FD_LOW_END ? FD_HIGH_FIRST : i + 1) {
                uint8_t entry = file_fds[group][i];
                if (entry == FD_DEVNULL) ++counts[1];
                else if (entry) ++counts[0];
                else if (linux_socket_fd_valid(i)) ++counts[2];
                else if (linux_memfd_fd_valid(i)) ++counts[3];
            }
            char line[96];
            size_t n = 0;
            const char *labels[4] = {" arquivos=", " devnull=", " sockets=", " memfd="};
            for (unsigned int k = 0; k < 4; ++k) {
                for (const char *c = labels[k]; *c; ++c) line[n++] = *c;
                char digits[8]; int d = 0; unsigned int v = counts[k];
                do { digits[d++] = (char)('0' + v % 10); v /= 10; } while (v);
                while (d) line[n++] = digits[--d];
            }
            line[n++] = '\n';
            maios_linux_console_write("  ocupacao:", 11);
            maios_linux_console_write(line, n);
        }
        linux_report_limit("descritores de arquivo do processo (FD_COUNT)", &fd_reported);
        return -1;
    }
    for (unsigned int index = 0; index < FILE_OBJECT_COUNT; ++index) {
        if (files[index].used) continue;
        *descriptor = fd;
        return (int)index;
    }
    linux_report_limit("arquivos abertos no sistema (FILE_OBJECT_COUNT)", &object_reported);
    return -1;
}

static int publish_file(unsigned int group, unsigned int descriptor, unsigned int index)
{
    file_fds[group][descriptor] = (uint8_t)(index + 1u);
    file_cloexec[group][descriptor] = (files[index].flags & 0x80000u) != 0; /* O_CLOEXEC */
    file_refs[index] = 1;
    return (int)descriptor;
}

/* Read-only in-memory file with generated contents. */
static int64_t open_generated(uint64_t flags, const uint8_t *contents, uint32_t size)
{
    if (flags & (O_ACCMODE | O_CREAT | O_TRUNC)) return -13;
    if (flags & O_DIRECTORY) return -LINUX_ENOTDIR;
    unsigned int group = files_group(), descriptor;
    int index = find_file_slot(group, &descriptor);
    if (index < 0) return -24;
    linux_file_t *file = &files[index];
    if (size > 4096u || !reserve_pages(file, 1)) return -LINUX_ENOMEM;
    file_store(file, 0, contents, size);
    file->size = size;
    file->used = file->readable = 1;
    file->flags = (uint32_t)flags;
    file->inode = 0x7fff0000u + (uint32_t)index;
    return publish_file(group, descriptor, (unsigned int)index);
}

/* glibc's resolver reads these; the disk image has neither, and the DNS server
 * comes from the kernel's network configuration (DHCP or QEMU's 10.0.2.3). */
static int64_t open_network_config(const char *path, uint64_t flags)
{
    char text[128];
    size_t length = 0;
    if (strcmp(path, "/etc/hosts") == 0) {
        static const char hosts[] = "127.0.0.1 localhost\n::1 localhost\n";
        return open_generated(flags, (const uint8_t *)hosts, sizeof(hosts) - 1);
    }
    if (strcmp(path, "/etc/resolv.conf") != 0) return -38;
    static const char prefix[] = "nameserver ";
    memcpy(text, prefix, sizeof(prefix) - 1);
    length = sizeof(prefix) - 1;
    uint32_t dns = net_get_dns();
    for (int shift = 24; shift >= 0; shift -= 8) {
        unsigned int octet = (dns >> shift) & 0xffu;
        if (octet >= 100) text[length++] = (char)('0' + octet / 100);
        if (octet >= 10) text[length++] = (char)('0' + octet / 10 % 10);
        text[length++] = (char)('0' + octet % 10);
        text[length++] = shift ? '.' : '\n';
    }
    static const char options[] = "options timeout:2 attempts:3\n";
    memcpy(text + length, options, sizeof(options) - 1);
    length += sizeof(options) - 1;
    return open_generated(flags, (const uint8_t *)text, (uint32_t)length);
}

static int64_t open_stack_map(uint64_t flags)
{
    if (flags & (O_ACCMODE | O_CREAT | O_TRUNC)) return -13;
    if (flags & O_DIRECTORY) return -LINUX_ENOTDIR;
    unsigned int group = files_group(), descriptor;
    int index = find_file_slot(group, &descriptor);
    if (index < 0) return -24;

    uint8_t line[] = "0000000000000000-0000000000000000 rw-p 00000000 00:00 0 [stack]\n";
    const char hex[] = "0123456789abcdef";
    for (unsigned int i = 0; i < 16; ++i) {
        unsigned int shift = (15u - i) * 4u;
        line[i] = hex[((LINUX_ELF_STACK_TOP - LINUX_ELF_STACK_SIZE) >> shift) & 15u];
        line[17u + i] = hex[(LINUX_ELF_STACK_TOP >> shift) & 15u];
    }
    linux_file_t *file = &files[index];
    if (!reserve_pages(file, 1)) return -LINUX_ENOMEM;
    file_store(file, 0, line, sizeof(line) - 1);
    file->size = sizeof(line) - 1;
    file->used = file->readable = 1;
    file->flags = (uint32_t)flags;
    return publish_file(group, descriptor, (unsigned int)index);
}

static int64_t open_tmpfs(unsigned int group, const char *canonical, uint64_t flags)
{
    int writable = (flags & O_ACCMODE) != 0;
    int64_t node = tmpfs_lookup(canonical, 1);
    if (node > 0 && (flags & O_CREAT) && (flags & O_EXCL)) return -17;
    if (node == -LINUX_ENOENT && (flags & O_CREAT)) {
        /* A dangling symlink is not followed when creating; create the name itself. */
        node = tmpfs_create(canonical, 0, 0);
        if (node == -17) return -17;
    }
    if (node < 0) return node;
    int directory = tmpfs_is_directory((unsigned int)node);
    if (directory && (writable || (flags & (O_CREAT | O_TRUNC)))) return -LINUX_EISDIR;
    if (!directory && (flags & O_DIRECTORY)) return -LINUX_ENOTDIR;
    unsigned int descriptor;
    int index = find_file_slot(group, &descriptor);
    if (index < 0) return -24;
    if (!directory && writable && (flags & O_TRUNC)) {
        int64_t truncated = tmpfs_truncate((unsigned int)node, 0);
        if (truncated < 0) return truncated;
    }
    linux_file_t *file = &files[index];
    for (size_t i = 0; i < sizeof(*file); ++i) ((uint8_t *)file)[i] = 0;
    tmpfs_ref((unsigned int)node);
    file->tmpfs = (uint32_t)node;
    file->used = 1;
    file->directory = (uint8_t)directory;
    file->readable = (flags & O_ACCMODE) != O_WRONLY;
    file->writable = (uint8_t)(writable && !directory);
    file->flags = (uint32_t)flags;
    file->inode = (uint32_t)tmpfs_inode((unsigned int)node);
    if (flags & O_APPEND) file->position = tmpfs_size((unsigned int)node);
    size_t n = 0;
    while (canonical[n] && n + 1 < sizeof(file->path)) { file->path[n] = canonical[n]; ++n; }
    file->path[n] = 0;
    return publish_file(group, descriptor, (unsigned int)index);
}

/* Returns 1 and the canonical path when user_path is inside /tmp, 0 for ext4
 * paths, or a negative errno. */
static int tmpfs_user_path(uint64_t user_path, char canonical[LINUX_PATH_MAX])
{
    char path[LINUX_PATH_MAX];
    int copied = copy_user_string(user_path, path, sizeof(path));
    if (copied) return copied;
    return tmpfs_canonical(path, canonical);
}

static uint32_t current_size(const linux_file_t *file)
{
    return file->tmpfs ? tmpfs_size(file->tmpfs) : file->size;
}

static int64_t linux_fs_openat_unlocked(uint64_t dirfd, uint64_t user_path, uint64_t flags, uint64_t mode)
{
    (void)mode;
    if ((int32_t)dirfd != -100) return -LINUX_EBADF;
    char path[LINUX_PATH_MAX];
    int copied = copy_user_string(user_path, path, sizeof(path));
    if (copied) return copied;
    if (strcmp(path, "/proc/self/maps") == 0) return open_stack_map(flags);
    int64_t generated = open_network_config(path, flags);
    if (generated != -38) return generated;
    int64_t memfd = linux_memfd_reopen(path, flags);
    if (memfd != -38) return memfd;
    unsigned int group = files_group();
    if (group >= MAIOS_TASK_LIMIT) return -LINUX_EBADF;
    if (strcmp(path, "/dev/null") == 0) {
        for (unsigned int i = 0; i < DEVNULL_COUNT; ++i) if (!devnull_fds[group][i]) {
            devnull_fds[group][i] = 1;
            return DEVNULL_FIRST + i;
        }
        return -24;
    }
    if (strcmp(path, "/dev/urandom") == 0 || strcmp(path, "/dev/random") == 0) {
        if (flags & O_DIRECTORY) return -LINUX_ENOTDIR;
        unsigned int descriptor;
        int index = find_file_slot(group, &descriptor);
        if (index < 0) return -24;
        linux_file_t *file = &files[index];
        for (size_t i = 0; i < sizeof(*file); ++i) ((uint8_t *)file)[i] = 0;
        file->used = file->readable = file->random_device = 1;
        file->writable = (flags & O_ACCMODE) != 0; /* writes "add entropy" and are ignored */
        file->flags = (uint32_t)flags;
        file->inode = path[5] == 'u' ? 0x7ffe0009u : 0x7ffe0008u;
        return publish_file(group, descriptor, (unsigned int)index);
    }
    if (strcmp(path, "/dev/console") == 0 ||
        (strcmp(path, "/dev/tty") == 0 && linux_tty_current() == &linux_console_tty)) {
        int descriptor = find_descriptor(group, FD_FIRST);
        if (descriptor < 0) return -24;
        file_fds[group][descriptor] = FD_CONSOLE;
        file_cloexec[group][descriptor] = (flags & 0x80000u) != 0; /* O_CLOEXEC */
        return descriptor;
    }
    int64_t pty_fd = linux_pty_open_path(path, flags);
    if (pty_fd != -38) return pty_fd;
    char canonical[LINUX_PATH_MAX];
    int temporary = tmpfs_canonical(path, canonical);
    if (temporary < 0) return temporary;
    if (temporary) return open_tmpfs(group, canonical, flags);
    if (!ext4_resolve_path(path, canonical, sizeof(canonical), (flags & O_CREAT) != 0))
        return -LINUX_ENOENT;
    char prior_directory[LINUX_PATH_MAX];
    if (!ext4_pwd(prior_directory, sizeof(prior_directory))) return -LINUX_EIO;
    if (ext4_chdir(canonical)) {
        if (flags & (O_CREAT | O_TRUNC)) { (void)ext4_chdir(prior_directory); return -LINUX_EISDIR; }
        unsigned int descriptor;
        int index = find_file_slot(group, &descriptor);
        if (index < 0) { (void)ext4_chdir(prior_directory); return -24; }
        linux_file_t *file = &files[index];
        for (size_t i = 0; i < sizeof(*file); ++i) ((uint8_t *)file)[i] = 0;
        file->used = file->directory = 1;
        file->readable = (flags & O_ACCMODE) != O_WRONLY;
        file->flags = (uint32_t)flags;
        file->write_errors = ext4_write_errors();
        size_t n = 0; while (canonical[n] && n + 1 < sizeof(file->path)) { file->path[n] = canonical[n]; ++n; }
        file->path[n] = 0;
        if (!ext4_inode_number(file->path, &file->inode)) {
            discard_file(file); (void)ext4_chdir(prior_directory); return -LINUX_EIO;
        }
        (void)ext4_chdir(prior_directory);
        return publish_file(group, descriptor, (unsigned int)index);
    }
    (void)ext4_chdir(prior_directory);
    if (flags & O_DIRECTORY) return -LINUX_ENOTDIR;
    char original_directory[LINUX_PATH_MAX], basename[EXT4_NAME_MAX + 1];
    if (!path_enter(canonical, original_directory, basename)) return -LINUX_ENOENT;
    char absolute[LINUX_PATH_MAX];
    size_t canonical_length = 0;
    while (canonical[canonical_length] && canonical_length < sizeof(absolute) - 1) {
        absolute[canonical_length] = canonical[canonical_length];
        ++canonical_length;
    }
    absolute[canonical_length] = 0;

    uint32_t file_size = 0;
    int exists = ext4_read_start(basename, &file_size);
    if (exists) ext4_read_end();
    if (exists && (flags & O_CREAT) && (flags & O_EXCL)) {
        path_leave(original_directory); return -17;
    }
    if (!exists && !(flags & O_CREAT)) {
        path_leave(original_directory); return -LINUX_ENOENT;
    }
    if (file_size > FILE_MAX_SIZE) {
        path_leave(original_directory); return -LINUX_ENOMEM;
    }
    unsigned int descriptor;
    int index = find_file_slot(group, &descriptor);
    if (index < 0) { path_leave(original_directory); return -24; }
    linux_file_t *file = &files[index];
    for (size_t i = 0; i < sizeof(*file); ++i) ((uint8_t *)file)[i] = 0;
    file->used = 1;
    file->readable = (flags & O_ACCMODE) != O_WRONLY;
    file->writable = (flags & O_ACCMODE) != 0;
    file->flags = (uint32_t)flags;
    file->size = file_size;
    file->write_errors = ext4_write_errors();
    for (size_t i = 0; i < sizeof(file->path); ++i) file->path[i] = absolute[i];

    if (!exists) {
        int created = ext4_write(basename, (const uint8_t *)"", 0);
        path_leave(original_directory);
        if (!created) {
            discard_file(file);
            return -LINUX_EIO;
        }
        if (!ext4_inode_number(file->path, &file->inode)) {
            discard_file(file); return -LINUX_EIO;
        }
        return publish_file(group, descriptor, (unsigned int)index);
    }
    if (!file->writable && file_size) {
        int cached = cache_acquire(file->path, basename, file_size);
        if (cached == -LINUX_EIO) {
            path_leave(original_directory);
            discard_file(file);
            return -LINUX_EIO;
        }
        if (cached >= 0) file->cache = (uint8_t)(cached + 1);
    }
    if (!file->cache && !(flags & O_TRUNC) && file_size) {
        uint32_t pages = (file_size + 4095u) / 4096u;
        if (!reserve_pages(file, pages)) {
            path_leave(original_directory);
            discard_file(file);
            return -LINUX_ENOMEM;
        }
        if (!ext4_read_start(basename, &file_size)) {
            path_leave(original_directory);
            discard_file(file);
            return -LINUX_EIO;
        }
        uint8_t block[FILE_BLOCK_SIZE];
        uint32_t offset = 0;
        int ok = 1;
        for (uint32_t i = 0; offset < file_size; ++i) {
            if (!ext4_read_block(i, block)) { ok = 0; break; }
            size_t count = file_size - offset;
            if (count > sizeof(block)) count = sizeof(block);
            file_store(file, offset, block, count);
            offset += (uint32_t)count;
        }
        ext4_read_end();
        if (!ok) {
            path_leave(original_directory);
            discard_file(file);
            return -LINUX_EIO;
        }
    }
    if (flags & O_TRUNC) { file->size = 0; file->modified = 1; }
    if (flags & O_APPEND) file->position = file->size;
    path_leave(original_directory);
    if (!ext4_inode_number(file->path, &file->inode)) {
        discard_file(file); return -LINUX_EIO;
    }
    return publish_file(group, descriptor, (unsigned int)index);
}

static int64_t linux_fs_open_unlocked(uint64_t user_path, uint64_t flags, uint64_t mode)
{
    return linux_fs_openat((uint64_t)(int64_t)-100, user_path, flags, mode);
}

static linux_file_t *get_file(uint64_t fd)
{
    unsigned int group = files_group();
    if (group >= MAIOS_TASK_LIMIT || fd >= FD_LIMIT) return 0;
    uint8_t entry = file_fds[group][fd];
    return entry_is_file(entry) ? &files[entry - 1u] : 0;
}

static int linux_fs_fd_valid_unlocked(uint64_t fd)
{
    return fd < 3 || get_file(fd) != 0 || is_devnull(files_group(), fd) ||
           is_console(files_group(), fd);
}

static int64_t linux_fs_close_unlocked(uint64_t fd)
{
    if (linux_memfd_fd_valid(fd)) return linux_memfd_close(fd);
    unsigned int group = files_group();
    if (is_devnull(group, fd) && fd >= DEVNULL_FIRST) {
        devnull_fds[group][fd - DEVNULL_FIRST] = 0;
        return 0;
    }
    if (group >= MAIOS_TASK_LIMIT || fd >= FD_LIMIT || !file_fds[group][fd])
        return fd < 3 ? 0 : -LINUX_EBADF;
    uint8_t entry = file_fds[group][fd];
    file_fds[group][fd] = 0;
    file_cloexec[group][fd] = 0;
    return !entry_is_file(entry) || release_file(entry - 1u) ? 0 : -LINUX_EIO;
}

static int64_t linux_fs_dup_to_unlocked(uint64_t source, uint64_t target)
{
    unsigned int group = files_group();
    if (group >= MAIOS_TASK_LIMIT) return -LINUX_EBADF;
    uint8_t entry = is_devnull(group, source) ? FD_DEVNULL :
                    is_console(group, source) ? FD_CONSOLE :
                    source < FD_LIMIT ? file_fds[group][source] : 0;
    if (!entry) return -LINUX_EBADF;
    if (source == target) return (int64_t)target;
    if (target >= FD_LIMIT) return -LINUX_EBADF;
    if (entry_is_file(entry)) ++file_refs[entry - 1u];
    if (linux_memfd_fd_valid(target)) (void)linux_memfd_close(target);
    else if (linux_socket_fd_valid(target)) (void)linux_socket_close(target);
    else if (linux_pty_fd_valid(target)) (void)linux_pty_close(target);
    else (void)linux_fs_close(target);
    file_fds[group][target] = entry == FD_CONSOLE && target < 3 ? 0 : entry;
    file_cloexec[group][target] = 0; /* dup2 clears FD_CLOEXEC on the new descriptor */
    return (int64_t)target;
}

static int64_t linux_fs_read_unlocked(uint64_t fd, uint64_t buffer, uint64_t count,
                      uint64_t offset, int positional)
{
    if (is_devnull(files_group(), fd))
        return 0;
    linux_file_t *file = get_file(fd);
    if (!file || !file->readable) return -LINUX_EBADF;
    if (file->directory) return -LINUX_EISDIR;
    if (file->random_device) {
        uint8_t chunk[256];
        uint64_t done = 0;
        if (count > 1048576u) count = 1048576u;
        while (done < count) {
            size_t size = count - done < sizeof(chunk) ? (size_t)(count - done) : sizeof(chunk);
            linux_random_bytes(chunk, size);
            if (!memory_copy_to_user(buffer + done, chunk, size))
                return done ? (int64_t)done : -LINUX_EFAULT;
            done += size;
        }
        return (int64_t)done;
    }
    uint64_t position = positional ? offset : file->position;
    uint32_t file_size = current_size(file);
    if (position >= file_size || !count) return 0;
    uint64_t amount = file_size - position;
    if (amount > count) amount = count;
    uint64_t done = 0;
    uint8_t chunk[256];
    while (done < amount) {
        size_t size = (size_t)(amount - done);
        if (size > sizeof(chunk)) size = sizeof(chunk);
        if (file->tmpfs) tmpfs_load(file->tmpfs, (uint32_t)(position + done), chunk, size);
        else file_load(file, (uint32_t)(position + done), chunk, size);
        if (!memory_copy_to_user(buffer + done, chunk, size))
            return done ? (int64_t)done : -LINUX_EFAULT;
        done += size;
    }
    if (!positional) file->position += (uint32_t)done;
    return (int64_t)done;
}

static int64_t linux_fs_write_unlocked(uint64_t fd, uint64_t buffer, uint64_t count,
                       uint64_t offset, int positional)
{
    if (is_devnull(files_group(), fd))
        return (int64_t)count;
    linux_file_t *file = get_file(fd);
    if (!file || !file->writable) return -LINUX_EBADF;
    if (file->directory) return -LINUX_EISDIR;
    if (file->random_device) return (int64_t)count;
    if (!count) return 0;
    uint64_t position = positional ? offset : file->position;
    if (!positional && (file->flags & O_APPEND)) position = current_size(file);
    if (file->tmpfs) {
        uint8_t chunk[512];
        uint64_t done = 0;
        while (done < count) {
            size_t size = (size_t)(count - done);
            if (size > sizeof(chunk)) size = sizeof(chunk);
            if (!memory_copy_from_user(chunk, buffer + done, size))
                return done ? (int64_t)done : -LINUX_EFAULT;
            if (position + done > UINT32_MAX) return done ? (int64_t)done : -27;
            int64_t stored = tmpfs_store(file->tmpfs, (uint32_t)(position + done), chunk, size);
            if (stored < 0) return done ? (int64_t)done : stored;
            done += (uint64_t)stored;
            if ((size_t)stored < size) break;
        }
        if (!positional) file->position = (uint32_t)(position + done);
        return (int64_t)done;
    }
    if (position >= FILE_MAX_SIZE) return -LINUX_ENOMEM;
    uint64_t amount = count;
    if (amount > FILE_MAX_SIZE - position) amount = FILE_MAX_SIZE - position;
    uint32_t required = (uint32_t)((position + amount + 4095u) / 4096u);
    if (!reserve_pages(file, required)) return -LINUX_ENOMEM;
    uint64_t done = 0;
    uint8_t chunk[256];
    while (done < amount) {
        size_t size = (size_t)(amount - done);
        if (size > sizeof(chunk)) size = sizeof(chunk);
        if (!memory_copy_from_user(chunk, buffer + done, size))
            return done ? (int64_t)done : -LINUX_EFAULT;
        file_store(file, (uint32_t)(position + done), chunk, size);
        done += size;
    }
    if (position + done > file->size) file->size = (uint32_t)(position + done);
    if (!positional) file->position = (uint32_t)(position + done);
    mark_dirty(file, (uint32_t)position, (uint32_t)(position + done));
    file->modified = 1;
    return (int64_t)done;
}

static int64_t linux_fs_seek_unlocked(uint64_t fd, int64_t offset, uint64_t whence)
{
    linux_file_t *file = get_file(fd);
    if (!file) return is_console(files_group(), fd) ? -29 : -LINUX_EBADF; /* ESPIPE */
    if (file->directory) {
        if (whence != 0 || offset < 0 || offset > 0x7fffffffu) return -LINUX_EINVAL;
        file->position = (uint32_t)offset;
        return offset;
    }
    int64_t base = whence == 0 ? 0 : whence == 1 ? (int64_t)file->position :
                   whence == 2 ? (int64_t)current_size(file) : -1;
    if (base < 0 || offset < -base || offset > (int64_t)FILE_MAX_SIZE - base)
        return -LINUX_EINVAL;
    file->position = (uint32_t)(base + offset);
    return file->position;
}

static int64_t linux_fs_statfs_unlocked(uint64_t target, int is_fd, uint64_t user_buffer)
{
    struct __attribute__((packed)) {
        int64_t type, bsize;
        uint64_t blocks, bfree, bavail, files, ffree;
        int32_t fsid[2];
        int64_t namelen, frsize, flags, spare[4];
    } info = {0};
    int temporary;
    if (is_fd) {
        linux_file_t *file = target >= 3 ? get_file(target) : 0;
        temporary = file && file->tmpfs;
    } else {
        char canonical[LINUX_PATH_MAX];
        temporary = tmpfs_user_path(target, canonical);
        if (temporary < 0) return temporary;
    }
    /* Real capacities matter: Firefox sizes its site-data quota (localStorage,
       IndexedDB) from the free space here, and zero makes every write fail. */
    if (temporary) {
        info.type = 0x01021994; /* TMPFS_MAGIC */
        info.bsize = info.frsize = 4096;
        tmpfs_space(&info.blocks, &info.bfree, &info.files, &info.ffree);
    } else {
        info.type = 0xef53; /* EXT4_SUPER_MAGIC */
        info.bsize = info.frsize = FILE_BLOCK_SIZE;
        ext4_space(&info.blocks, &info.bfree, &info.files, &info.ffree);
    }
    info.bavail = info.bfree;
    info.namelen = 255;
    return memory_copy_to_user(user_buffer, &info, sizeof(info)) ? 0 : -LINUX_EFAULT;
}

static int64_t linux_fs_fstat_unlocked(uint64_t fd, uint64_t user_stat)
{
    if (linux_memfd_fd_valid(fd)) return linux_memfd_fstat(fd, user_stat);
    if (is_console(files_group(), fd)) {
        linux_stat_t stat = {0};
        stat.st_dev = 1; stat.st_ino = 1; stat.st_nlink = 1;
        stat.st_mode = 0020600; /* console descriptors are character terminals */
        stat.st_rdev = 0x880; stat.st_blksize = FILE_BLOCK_SIZE;
        return memory_copy_to_user(user_stat, &stat, sizeof(stat)) ? 0 : -LINUX_EFAULT;
    }
    if (is_devnull(files_group(), fd)) {
        linux_stat_t stat = {0};
        stat.st_dev = 1; stat.st_ino = fd; stat.st_nlink = 1; stat.st_mode = 0020666;
        stat.st_rdev = 0x103; stat.st_blksize = FILE_BLOCK_SIZE;
        return memory_copy_to_user(user_stat, &stat, sizeof(stat)) ? 0 : -LINUX_EFAULT;
    }
    linux_file_t *file = get_file(fd);
    if (!file) return -LINUX_EBADF;
    if (file->random_device) {
        linux_stat_t stat = {0};
        stat.st_dev = 1; stat.st_ino = file->inode; stat.st_nlink = 1; stat.st_mode = 0020666;
        stat.st_rdev = file->inode == 0x7ffe0009u ? 0x109 : 0x108; /* makedev(1, 9 or 8) */
        stat.st_blksize = FILE_BLOCK_SIZE;
        return memory_copy_to_user(user_stat, &stat, sizeof(stat)) ? 0 : -LINUX_EFAULT;
    }
    linux_stat_t stat = {0};
    stat.st_dev = 1; stat.st_ino = file->inode; stat.st_nlink = 1;
    uint32_t size = current_size(file);
    if (file->tmpfs) stat.st_dev = 2; /* distinct device: tmpfs inode numbers are separate */
    stat.st_mode = file->directory ? (file->tmpfs ? 0041777 : 0040755) : 0100644;
    stat.st_size = size;
    stat.st_blksize = FILE_BLOCK_SIZE; stat.st_blocks = (size + 511u) / 512u;
    return memory_copy_to_user(user_stat, &stat, sizeof(stat)) ? 0 : -LINUX_EFAULT;
}

typedef struct __attribute__((packed)) {
    uint64_t ino;
    int64_t offset;
    uint16_t record_length;
    uint8_t type;
    char name[];
} linux_dirent64_t;

static int64_t getdents_tmpfs(linux_file_t *file, uint64_t user_buffer, uint64_t count)
{
    uint8_t record[128];
    uint64_t written = 0;
    char name[64];
    int kind;
    while (tmpfs_child(file->tmpfs, file->position, name, &kind)) {
        size_t name_length = strlen(name);
        size_t record_length = (size_t)((offsetof(linux_dirent64_t, name) + name_length + 1 + 7) & ~7u);
        if (record_length > count - written) break;
        memset(record, 0, record_length);
        linux_dirent64_t *dirent = (linux_dirent64_t *)record;
        dirent->ino = (uint64_t)file->position + 2;
        dirent->offset = (int64_t)file->position + 1;
        dirent->record_length = (uint16_t)record_length;
        dirent->type = kind == 1 ? 4 : kind == 2 ? 10 : 8;
        memcpy(dirent->name, name, name_length + 1);
        if (!memory_copy_to_user(user_buffer + written, record, record_length))
            return written ? (int64_t)written : -LINUX_EFAULT;
        written += record_length;
        file->position++;
    }
    if (!written && count && tmpfs_child(file->tmpfs, file->position, name, &kind))
        return -LINUX_EINVAL;
    return (int64_t)written;
}

static int64_t linux_fs_getdents64_unlocked(uint64_t fd, uint64_t user_buffer, uint64_t count)
{
    linux_file_t *file = get_file(fd);
    if (!file) return -LINUX_EBADF;
    if (!file->directory) return -LINUX_ENOTDIR;
    if (file->tmpfs) return getdents_tmpfs(file, user_buffer, count);
    char old_directory[LINUX_PATH_MAX];
    if (!ext4_pwd(old_directory, sizeof(old_directory))) return -LINUX_EIO;
    if (!ext4_chdir(file->path)) return -LINUX_ENOENT;
    /* Estática: com nomes de 256 bytes, a lista não cabe na pilha de 64 KiB
     * da thread Linux. Só é usada com o fs lock, como esta função. */
    static ext4_entry_t entries[GETDENTS_ENTRIES];
    int entry_count = ext4_list(entries, sizeof(entries) / sizeof(entries[0]));
    (void)ext4_chdir(old_directory);
    if (entry_count < 0) return -LINUX_EIO;
    if (file->position >= (uint32_t)entry_count) return 0;
    if (file->position >= GETDENTS_ENTRIES) return -75;
    uint8_t record[DIRENT_RECORD_MAX];
    uint64_t written = 0;
    while (file->position < (uint32_t)entry_count && file->position < GETDENTS_ENTRIES) {
        ext4_entry_t *entry = &entries[file->position];
        size_t name_length = 0; while (entry->name[name_length]) ++name_length;
        size_t record_length = (size_t)((offsetof(linux_dirent64_t, name) + name_length + 1 + 7) & ~7u);
        if (record_length > sizeof(record)) return written ? (int64_t)written : -LINUX_EINVAL;
        if (record_length > count - written) break;
        for (size_t i = 0; i < record_length; ++i) record[i] = 0;
        linux_dirent64_t *dirent = (linux_dirent64_t *)record;
        dirent->ino = (uint64_t)file->position + 2;
        dirent->offset = (int64_t)file->position + 1;
        dirent->record_length = (uint16_t)record_length;
        dirent->type = entry->directory ? 4 : 8;
        for (size_t i = 0; i <= name_length; ++i) dirent->name[i] = entry->name[i];
        if (!memory_copy_to_user(user_buffer + written, record, record_length))
            return written ? (int64_t)written : -LINUX_EFAULT;
        written += record_length;
        file->position++;
    }
    if (!written && count) return -LINUX_EINVAL;
    return (int64_t)written;
}

static int64_t linux_fs_stat_path_unlocked(uint64_t user_path, uint64_t user_stat)
{
    int64_t fd = linux_fs_open(user_path, 0, 0);
    if (fd < 0) return fd;
    int64_t result = linux_fs_fstat((uint64_t)fd, user_stat);
    int64_t close_result = linux_fs_close((uint64_t)fd);
    return result ? result : close_result;
}

static int64_t linux_fs_statx_path_unlocked(uint64_t user_path, uint64_t user_statx)
{
    int64_t fd = linux_fs_open(user_path, 0, 0);
    if (fd < 0) return fd;
    linux_file_t *file = get_file((uint64_t)fd);
    if (!file) { (void)linux_fs_close((uint64_t)fd); return -LINUX_EBADF; }
    linux_statx_t statx = {0};
    statx.mask = 0x7ffu; /* STATX_BASIC_STATS */
    statx.blksize = FILE_BLOCK_SIZE;
    statx.nlink = 1;
    uint32_t size = current_size(file);
    statx.mode = file->directory ? (file->tmpfs ? 0041777 : 0040755) : 0100644;
    statx.ino = file->inode;
    statx.size = size;
    statx.blocks = (size + 511u) / 512u;
    statx.dev_minor = file->tmpfs ? 2 : 1; /* same device numbers as st_dev in fstat */
    int copied = memory_copy_to_user(user_statx, &statx, sizeof(statx));
    int64_t closed = linux_fs_close((uint64_t)fd);
    return copied ? closed : -LINUX_EFAULT;
}

static int64_t linux_fs_access_unlocked(uint64_t user_path)
{
    int64_t fd = linux_fs_open(user_path, 0, 0);
    return fd < 0 ? fd : linux_fs_close((uint64_t)fd);
}

/* dup e F_DUPFD de arquivos, /dev/null e do console. */
static int64_t linux_fs_dup_min_unlocked(uint64_t source, uint64_t minimum, int cloexec)
{
    unsigned int group = files_group();
    if (minimum >= FD_LIMIT) return -LINUX_EINVAL;
    if (group >= MAIOS_TASK_LIMIT || !linux_fs_fd_valid_unlocked(source)) return -LINUX_EBADF;
    int target = find_descriptor(group, minimum);
    if (target < 0) return -24;
    int64_t result = linux_fs_dup_to_unlocked(source, (uint64_t)target);
    if (result >= 0) file_cloexec[group][target] = cloexec != 0;
    return result;
}

static int64_t linux_fs_fcntl_unlocked(uint64_t fd, uint64_t command, uint64_t argument)
{
    if (command == 0 || command == 1030) /* F_DUPFD, F_DUPFD_CLOEXEC */
        return linux_fs_dup_min_unlocked(fd, argument, command == 1030);
    linux_file_t *file = get_file(fd);
    unsigned int group = files_group();
    if (!file && is_devnull(group, fd)) {
        /* /dev/null: Ruby checks every new descriptor with F_GETFL and
         * aborts ("rb_update_max_fd: invalid fd") on EBADF. */
        if (command == 1) return group < MAIOS_TASK_LIMIT && fd < FD_LIMIT ? file_cloexec[group][fd] : 0;
        if (command == 2) {
            if (group < MAIOS_TASK_LIMIT && fd < FD_LIMIT) file_cloexec[group][fd] = (argument & 1u) != 0;
            return 0;
        }
        if (command == 3) return O_RDWR; /* F_GETFL */
        if (command == 4 || command == 6 || command == 7 || command == 37 || command == 38) return 0;
        if (command == 5 || command == 36) {
            int16_t unlocked = 2;
            return memory_copy_to_user(argument, &unlocked, sizeof(unlocked)) ? 0 : -LINUX_EFAULT;
        }
        return -LINUX_EINVAL;
    }
    /* The console behind 0-2 is a terminal opened read-write, like a tty:
     * Ruby's IO.open(1, "w") refuses a descriptor reported as read-only. */
    if (!file && !is_console(group, fd)) return -LINUX_EBADF;
    if (!file && command != 1 && command != 2) return command == 3 ? (int64_t)O_RDWR : 0;
    if (command == 1) /* F_GETFD */
        return group < MAIOS_TASK_LIMIT && fd < FD_LIMIT ? file_cloexec[group][fd] : 0;
    if (command == 2) { /* F_SETFD */
        if (group < MAIOS_TASK_LIMIT && fd < FD_LIMIT) file_cloexec[group][fd] = (argument & 1u) != 0;
        return 0;
    }
    if (command == 3) return (file->readable ? 0 : O_WRONLY) |
                                (file->writable ? O_RDWR : 0); /* F_GETFL */
    if (command == 4) return 0; /* F_SETFL */
    /* Record locks (F_GETLK/F_SETLK/F_SETLKW and the OFD variants). SQLite
     * refuses to open databases without them. Lock state is not tracked, so
     * every lock is granted and F_GETLK reports the range as unlocked. */
    if (command == 5 || command == 36) {
        int16_t unlocked = 2; /* F_UNLCK in struct flock.l_type */
        return memory_copy_to_user(argument, &unlocked, sizeof(unlocked)) ? 0 : -LINUX_EFAULT;
    }
    if (command == 6 || command == 7 || command == 37 || command == 38) return 0;
    return -LINUX_EINVAL;
}

static void linux_fs_set_cloexec_unlocked(uint64_t fd)
{
    unsigned int group = files_group();
    if (group < MAIOS_TASK_LIMIT && fd < FD_LIMIT && file_fds[group][fd]) file_cloexec[group][fd] = 1;
}

static void linux_fs_exec_close_unlocked(void)
{
    unsigned int group = files_group();
    if (group >= MAIOS_TASK_LIMIT) return;
    for (unsigned int fd = 0; fd < FD_LIMIT; ++fd)
        if (file_fds[group][fd] && file_cloexec[group][fd]) (void)linux_fs_close(fd);
}

static int64_t linux_fs_fsync_unlocked(uint64_t fd)
{
    linux_file_t *file = get_file(fd);
    if (!file) return fd < 3 ? 0 : -LINUX_EBADF;
    if (file->tmpfs) return 0;
    int flushed = flush_file(file);
    /* Sempre os dois: o sync também consome a falha que flush_file relatou. */
    int synced = ext4_sync(&file->write_errors);
    return flushed && synced ? 0 : -LINUX_EIO;
}

static int linux_fs_sync_unlocked(void)
{
    static uint32_t seen_errors;
    int ok = 1;
    for (size_t i = 0; i < FILE_OBJECT_COUNT; ++i)
        if (files[i].used && !flush_file(&files[i])) ok = 0;
    return ext4_sync(&seen_errors) && ok;
}

static int64_t linux_fs_ftruncate_unlocked(uint64_t fd, int64_t length)
{
    linux_file_t *file = get_file(fd);
    if (!file || !file->writable) return -LINUX_EBADF;
    if (length < 0 || (uint64_t)length > FILE_MAX_SIZE) return -LINUX_EINVAL;
    if (file->tmpfs) return tmpfs_truncate(file->tmpfs, (uint32_t)length);
    uint32_t new_size = (uint32_t)length;
    uint32_t first_changed = new_size < file->size ? new_size : file->size;
    uint32_t last_changed = new_size > file->size ? new_size : file->size;
    mark_dirty(file, first_changed, last_changed);
    uint32_t required = (new_size + 4095u) / 4096u;
    if (!reserve_pages(file, required)) return -LINUX_ENOMEM;
    free_pages_from(file, required);
    uint8_t zeros[256] = {0};
    while (first_changed < last_changed) {
        size_t count = last_changed - first_changed;
        if (count > sizeof(zeros)) count = sizeof(zeros);
        file_store(file, first_changed, zeros, count);
        first_changed += (uint32_t)count;
    }
    file->size = new_size;
    file->modified = 1;
    return 0;
}

static int resolve_parent(uint64_t user_path, char *old_directory,
                          char *resolved_parent, char *leaf)
{
    char input[LINUX_PATH_MAX], parent[LINUX_PATH_MAX];
    int copied = copy_user_string(user_path, input, sizeof(input));
    if (copied || !split_parent(input, parent, leaf) ||
        !ext4_pwd(old_directory, LINUX_PATH_MAX) ||
        !ext4_resolve_path(parent, resolved_parent, LINUX_PATH_MAX, 0)) return 0;
    return 1;
}

static int64_t linux_fs_unlink_unlocked(uint64_t user_path, int directory)
{
    char canonical[LINUX_PATH_MAX];
    int temporary = tmpfs_user_path(user_path, canonical);
    if (temporary < 0) return temporary;
    if (temporary) return tmpfs_unlink(canonical, directory);
    char old_directory[LINUX_PATH_MAX], parent[LINUX_PATH_MAX], leaf[EXT4_NAME_MAX + 1];
    if (!resolve_parent(user_path, old_directory, parent, leaf)) return -LINUX_ENOENT;
    if (!ext4_chdir(parent)) { ext4_chdir(old_directory); return -LINUX_ENOENT; }
    if (!directory) { /* the inode may be reused: drop cached contents */
        char full[192];
        size_t parent_length = strlen(parent), leaf_length = strlen(leaf);
        uint32_t inode;
        if (parent_length + leaf_length + 2 <= sizeof(full)) {
            size_t n = parent_length;
            memcpy(full, parent, n);
            if (!n || full[n - 1] != '/') full[n++] = '/';
            memcpy(full + n, leaf, leaf_length + 1);
            if (ext4_inode_number(full, &inode)) cache_invalidate(inode);
        }
    }
    int ok = directory ? ext4_rmdir(leaf) : ext4_unlink(leaf);
    ext4_chdir(old_directory);
    return ok ? 0 : -LINUX_EIO;
}

static int64_t linux_fs_mkdir_unlocked(uint64_t user_path)
{
    char canonical[LINUX_PATH_MAX];
    int temporary = tmpfs_user_path(user_path, canonical);
    if (temporary < 0) return temporary;
    if (temporary) { int64_t node = tmpfs_create(canonical, 1, 0); return node < 0 ? node : 0; }
    char old_directory[LINUX_PATH_MAX], parent[LINUX_PATH_MAX], leaf[EXT4_NAME_MAX + 1];
    if (!resolve_parent(user_path, old_directory, parent, leaf)) return -LINUX_ENOENT;
    if (!ext4_chdir(parent)) { ext4_chdir(old_directory); return -LINUX_ENOENT; }
    int exists = ext4_entry_exists(leaf);
    int ok = exists ? 0 : ext4_mkdir(leaf);
    ext4_chdir(old_directory);
    return ok ? 0 : exists ? -17 : -LINUX_EIO;
}

static int64_t linux_fs_symlink_unlocked(uint64_t user_target, uint64_t user_path)
{
    char target[LINUX_PATH_MAX], old_directory[LINUX_PATH_MAX], parent[LINUX_PATH_MAX], leaf[EXT4_NAME_MAX + 1];
    int copied = copy_user_string(user_target, target, sizeof(target));
    if (copied) return copied;
    char canonical[LINUX_PATH_MAX];
    int temporary = tmpfs_user_path(user_path, canonical);
    if (temporary < 0) return temporary;
    if (temporary) { int64_t node = tmpfs_create(canonical, 0, target); return node < 0 ? node : 0; }
    if (!resolve_parent(user_path, old_directory, parent, leaf)) return -LINUX_ENOENT;
    if (!ext4_chdir(parent)) { ext4_chdir(old_directory); return -LINUX_ENOENT; }
    int exists = ext4_entry_exists(leaf);
    int ok = exists ? 0 : ext4_symlink(target, leaf);
    ext4_chdir(old_directory);
    return ok ? 0 : exists ? -17 : -LINUX_EIO;
}

static int64_t linux_fs_rename_unlocked(uint64_t old_user_path, uint64_t new_user_path)
{
    char old_directory[LINUX_PATH_MAX], old_parent[LINUX_PATH_MAX], old_leaf[EXT4_NAME_MAX + 1];
    char new_parent[LINUX_PATH_MAX], new_leaf[EXT4_NAME_MAX + 1];
    char old_canonical[LINUX_PATH_MAX], new_canonical[LINUX_PATH_MAX];
    int old_temporary = tmpfs_user_path(old_user_path, old_canonical);
    if (old_temporary < 0) return old_temporary;
    int new_temporary = tmpfs_user_path(new_user_path, new_canonical);
    if (new_temporary < 0) return new_temporary;
    if (old_temporary != new_temporary) return -18; /* EXDEV: /tmp is its own filesystem */
    if (old_temporary) return tmpfs_rename(old_canonical, new_canonical);
    if (!resolve_parent(old_user_path, old_directory, old_parent, old_leaf) ||
        !resolve_parent(new_user_path, old_directory, new_parent, new_leaf))
        return -LINUX_ENOENT;
    size_t i = 0;
    while (old_parent[i] && old_parent[i] == new_parent[i]) ++i;
    if (old_parent[i] != new_parent[i]) return -18; /* EXDEV */
    if (!ext4_chdir(old_parent)) return -LINUX_ENOENT;
    int ok = ext4_rename(old_leaf, new_leaf);
    ext4_chdir(old_directory);
    return ok ? 0 : -LINUX_EIO;
}

static int64_t linux_fs_readlink_unlocked(uint64_t user_path, uint64_t user_buffer, uint64_t count)
{
    char path[LINUX_PATH_MAX], target[512];
    int copied = copy_user_string(user_path, path, sizeof(path));
    if (copied) return copied;
    static const char self_exe[] = "/proc/self/exe";
    size_t path_length = 0;
    while (path_length < sizeof(path) && path[path_length]) ++path_length;
    size_t self_exe_length = sizeof(self_exe) - 1;
    size_t match = path_length == self_exe_length;
    for (size_t i = 0; match && i < self_exe_length; ++i)
        if (path[i] != self_exe[i]) match = 0;
    if (match) {
        unsigned int group = files_group();
        if (group >= MAIOS_TASK_LIMIT) return -LINUX_ENOENT;
        const char *process_executable_path = executable_paths[group];
        size_t length = strlen(process_executable_path);
        if (!length) return -LINUX_ENOENT;
        if ((uint64_t)length > count) length = (size_t)count;
        return memory_copy_to_user(user_buffer, process_executable_path, length)
            ? (int64_t)length : -LINUX_EFAULT;
    }
    char canonical[LINUX_PATH_MAX];
    int temporary = tmpfs_canonical(path, canonical);
    if (temporary < 0) return temporary;
    if (temporary) {
        int64_t node = tmpfs_lookup(canonical, 0);
        if (node < 0) return node;
        int64_t linked = tmpfs_readlink(canonical, target, sizeof(target));
        if (linked < 0) return linked;
        if ((uint64_t)linked > count) linked = (int64_t)count;
        return memory_copy_to_user(user_buffer, target, (size_t)linked) ? linked : -LINUX_EFAULT;
    }
    int length = ext4_readlink(path, target, sizeof(target));
    if (length <= 0) {
        uint32_t inode;
        return ext4_inode_number(path, &inode) ? -LINUX_EINVAL : -LINUX_ENOENT;
    }
    if ((uint64_t)length > count) length = (int)count;
    return memory_copy_to_user(user_buffer, target, (size_t)length) ? length : -LINUX_EFAULT;
}

static int64_t linux_fs_map_file_cow_unlocked(uint64_t fd, uint64_t file_offset, uint64_t user_address,
                              uint64_t length, int writable)
{
    linux_file_t *file = get_file(fd);
    if (!file || !file->cache || !file->readable || (file_offset & 4095u)) return 0;
    file_cache_t *entry = &caches[file->cache - 1u];
    for (uint64_t done = 0; done < length; done += 4096u) {
        uint64_t index = file_offset / 4096u + done / 4096u;
        uint64_t page = index < entry->page_count ? cache_page(entry, (uint32_t)index) : 0;
        int ok;
        if (page) ok = memory_map_user_page_cow(user_address + done, page, writable);
        else { /* past the end of the file: zero-filled private page */
            uint64_t zero = memory_alloc_page();
            ok = zero && memory_map_user_page(user_address + done, zero, writable);
            if (!ok && zero) memory_free_page(zero);
        }
        if (!ok) {
            if (done) memory_unmap_user(user_address, (size_t)done);
            return -LINUX_ENOMEM;
        }
    }
    return 1;
}

static int64_t linux_fs_map_file_unlocked(uint64_t fd, uint64_t file_offset,
                          uint64_t user_address, uint64_t length)
{
    linux_file_t *file = get_file(fd);
    if (!file || !file->readable) return -LINUX_EBADF;
    if (file->directory) return -LINUX_EISDIR;
    uint32_t file_size = current_size(file);
    if (file_offset > file_size) return 0;
    uint64_t count = file_size - file_offset;
    if (count > length) count = length;
    uint8_t chunk[256];
    uint64_t done = 0;
    while (done < count) {
        size_t size = (size_t)(count - done);
        if (size > sizeof(chunk)) size = sizeof(chunk);
        if (file->tmpfs) tmpfs_load(file->tmpfs, (uint32_t)(file_offset + done), chunk, size);
        else file_load(file, (uint32_t)(file_offset + done), chunk, size);
        if (!memory_load_to_user(user_address + done, chunk, size)) return -LINUX_EFAULT;
        done += size;
    }
    return 0;
}

static int64_t linux_fs_chdir_unlocked(uint64_t user_path)
{
    char path[LINUX_PATH_MAX];
    int result = copy_user_string(user_path, path, sizeof(path));
    if (result) return result;
    char canonical[LINUX_PATH_MAX];
    int temporary = tmpfs_canonical(path, canonical);
    if (temporary < 0) return temporary;
    /* The working directory lives in the ext4 driver, which cannot point into
     * /tmp; refuse rather than silently staying elsewhere. */
    if (temporary) return -13; /* EACCES */
    return ext4_chdir(path) ? 0 : -LINUX_ENOENT;
}

static int64_t linux_fs_getcwd_unlocked(uint64_t user_buffer, uint64_t size)
{
    char path[LINUX_PATH_MAX];
    if (!ext4_pwd(path, sizeof(path))) return -LINUX_EIO;
    size_t length = 0;
    while (path[length]) ++length;
    ++length;
    if (size < length) return -LINUX_ERANGE;
    /* Linux returns the length including the NUL. glibc keeps the result in an
     * int, so returning the buffer address made stack buffers (0x7fff...)
     * look like an error ("The working directory has disappeared" in nano). */
    return memory_copy_to_user(user_buffer, path, length) ? (int64_t)length : -LINUX_EFAULT;
}

/* ---- Entradas públicas: cada uma segura o fs lock (fslock.h) ---------- */

void linux_fs_process_reset(void)
{
    fs_lock_enter();
    linux_fs_process_reset_unlocked();
    fs_lock_leave();
}

void linux_fs_process_fork(unsigned int parent, unsigned int child)
{
    fs_lock_enter();
    linux_fs_process_fork_unlocked(parent, child);
    fs_lock_leave();
}

void linux_fs_process_exit(unsigned int group, int last_group_reference)
{
    fs_lock_enter();
    linux_fs_process_exit_unlocked(group, last_group_reference);
    fs_lock_leave();
}

void linux_fs_set_executable_path(const char *path)
{
    fs_lock_enter();
    linux_fs_set_executable_path_unlocked(path);
    fs_lock_leave();
}

int64_t linux_fs_open(uint64_t user_path, uint64_t flags, uint64_t mode)
{
    fs_lock_enter();
    int64_t result = linux_fs_open_unlocked(user_path, flags, mode);
    fs_lock_leave();
    return result;
}

int64_t linux_fs_openat(uint64_t dirfd, uint64_t user_path, uint64_t flags, uint64_t mode)
{
    fs_lock_enter();
    int64_t result = linux_fs_openat_unlocked(dirfd, user_path, flags, mode);
    fs_lock_leave();
    return result;
}

int64_t linux_fs_close(uint64_t fd)
{
    fs_lock_enter();
    int64_t result = linux_fs_close_unlocked(fd);
    fs_lock_leave();
    return result;
}

int linux_fs_fd_valid(uint64_t fd)
{
    fs_lock_enter();
    int result = linux_fs_fd_valid_unlocked(fd);
    fs_lock_leave();
    return result;
}

int linux_fs_fd_console(uint64_t fd)
{
    fs_lock_enter();
    int result = is_console(files_group(), fd);
    fs_lock_leave();
    return result;
}

int linux_fs_fd_redirected(uint64_t fd)
{
    fs_lock_enter();
    int result = linux_fs_fd_redirected_unlocked(fd);
    fs_lock_leave();
    return result;
}

int64_t linux_fs_dup_to(uint64_t source, uint64_t target)
{
    fs_lock_enter();
    int64_t result = linux_fs_dup_to_unlocked(source, target);
    fs_lock_leave();
    return result;
}

int64_t linux_fs_read(uint64_t fd, uint64_t user_buffer, uint64_t count, uint64_t offset, int positional)
{
    fs_lock_enter();
    int64_t result = linux_fs_read_unlocked(fd, user_buffer, count, offset, positional);
    fs_lock_leave();
    return result;
}

int64_t linux_fs_write(uint64_t fd, uint64_t user_buffer, uint64_t count, uint64_t offset, int positional)
{
    fs_lock_enter();
    int64_t result = linux_fs_write_unlocked(fd, user_buffer, count, offset, positional);
    fs_lock_leave();
    return result;
}

int64_t linux_fs_seek(uint64_t fd, int64_t offset, uint64_t whence)
{
    fs_lock_enter();
    int64_t result = linux_fs_seek_unlocked(fd, offset, whence);
    fs_lock_leave();
    return result;
}

int64_t linux_fs_fstat(uint64_t fd, uint64_t user_stat)
{
    fs_lock_enter();
    int64_t result = linux_fs_fstat_unlocked(fd, user_stat);
    fs_lock_leave();
    return result;
}

int64_t linux_fs_statfs(uint64_t target, int is_fd, uint64_t user_buffer)
{
    fs_lock_enter();
    int64_t result = linux_fs_statfs_unlocked(target, is_fd, user_buffer);
    fs_lock_leave();
    return result;
}

int64_t linux_fs_getdents64(uint64_t fd, uint64_t user_buffer, uint64_t count)
{
    fs_lock_enter();
    int64_t result = linux_fs_getdents64_unlocked(fd, user_buffer, count);
    fs_lock_leave();
    return result;
}

int64_t linux_fs_stat_path(uint64_t user_path, uint64_t user_stat)
{
    fs_lock_enter();
    int64_t result = linux_fs_stat_path_unlocked(user_path, user_stat);
    fs_lock_leave();
    return result;
}

int64_t linux_fs_statx_path(uint64_t user_path, uint64_t user_statx)
{
    fs_lock_enter();
    int64_t result = linux_fs_statx_path_unlocked(user_path, user_statx);
    fs_lock_leave();
    return result;
}

int64_t linux_fs_access(uint64_t user_path)
{
    fs_lock_enter();
    int64_t result = linux_fs_access_unlocked(user_path);
    fs_lock_leave();
    return result;
}

int64_t linux_fs_fcntl(uint64_t fd, uint64_t command, uint64_t argument)
{
    fs_lock_enter();
    int64_t result = linux_fs_fcntl_unlocked(fd, command, argument);
    fs_lock_leave();
    return result;
}

int64_t linux_fs_fsync(uint64_t fd)
{
    fs_lock_enter();
    int64_t result = linux_fs_fsync_unlocked(fd);
    fs_lock_leave();
    return result;
}

int linux_fs_sync(void)
{
    fs_lock_enter();
    int ok = linux_fs_sync_unlocked();
    fs_lock_leave();
    return ok;
}

void linux_fs_set_cloexec(uint64_t fd)
{
    fs_lock_enter();
    linux_fs_set_cloexec_unlocked(fd);
    fs_lock_leave();
}

void linux_fs_exec_close(void)
{
    fs_lock_enter();
    linux_fs_exec_close_unlocked();
    fs_lock_leave();
}

int64_t linux_fs_ftruncate(uint64_t fd, int64_t length)
{
    fs_lock_enter();
    int64_t result = linux_fs_ftruncate_unlocked(fd, length);
    fs_lock_leave();
    return result;
}

int64_t linux_fs_map_file(uint64_t fd, uint64_t file_offset, uint64_t user_address, uint64_t length)
{
    fs_lock_enter();
    int64_t result = linux_fs_map_file_unlocked(fd, file_offset, user_address, length);
    fs_lock_leave();
    return result;
}

int64_t linux_fs_map_file_cow(uint64_t fd, uint64_t file_offset, uint64_t user_address, uint64_t length, int writable)
{
    fs_lock_enter();
    int64_t result = linux_fs_map_file_cow_unlocked(fd, file_offset, user_address, length, writable);
    fs_lock_leave();
    return result;
}

int64_t linux_fs_unlink(uint64_t user_path, int directory)
{
    fs_lock_enter();
    int64_t result = linux_fs_unlink_unlocked(user_path, directory);
    fs_lock_leave();
    return result;
}

int64_t linux_fs_mkdir(uint64_t user_path)
{
    fs_lock_enter();
    int64_t result = linux_fs_mkdir_unlocked(user_path);
    fs_lock_leave();
    return result;
}

int64_t linux_fs_symlink(uint64_t user_target, uint64_t user_path)
{
    fs_lock_enter();
    int64_t result = linux_fs_symlink_unlocked(user_target, user_path);
    fs_lock_leave();
    return result;
}

int64_t linux_fs_rename(uint64_t old_path, uint64_t new_path)
{
    fs_lock_enter();
    int64_t result = linux_fs_rename_unlocked(old_path, new_path);
    fs_lock_leave();
    return result;
}

int64_t linux_fs_readlink(uint64_t user_path, uint64_t user_buffer, uint64_t count)
{
    fs_lock_enter();
    int64_t result = linux_fs_readlink_unlocked(user_path, user_buffer, count);
    fs_lock_leave();
    return result;
}

int64_t linux_fs_chdir(uint64_t user_path)
{
    fs_lock_enter();
    int64_t result = linux_fs_chdir_unlocked(user_path);
    fs_lock_leave();
    return result;
}

int64_t linux_fs_getcwd(uint64_t user_buffer, uint64_t size)
{
    fs_lock_enter();
    int64_t result = linux_fs_getcwd_unlocked(user_buffer, size);
    fs_lock_leave();
    return result;
}
