#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "ext4.h"
#include "ext4_inode.h"
#include "linux_compat.h"
#include "linux_elf.h"
#include "linux_fs.h"
#include "linux_memfd.h"
#include "linux_object.h"
#include "linux_pty.h"
#include "linux_job.h"
#include "linux_socket.h"
#include "linux_tmpfs.h"
#include "linux_proc.h"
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
/* O maior registro dirent64 (cabeçalho de 19 bytes + nome de 255 + NUL, alinhado a 8). */
#define DIRENT_RECORD_MAX 280u
#define FD_DEVNULL UINT8_MAX
/* st_ino em /proc e /sys: o número do nó com este bit, longe dos inodes do ext4. */
#define PROC_INODE 0x80000000u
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
#define O_NOFOLLOW 0x20000u
#define AT_FDCWD (-100)
#define LINUX_EACCES 13
#define LINUX_EEXIST 17
#define LINUX_EXDEV 18
#define LINUX_ELOOP 40
#define LINUX_ENOSYS 38
#define SYMLINK_LIMIT 40u
#define KIND_FILE 1u
#define KIND_DIRECTORY 2u
#define KIND_SYMLINK 3u
#define KIND_FIFO 4u
/* linux_fs_openat_unlocked achou um FIFO: abrir pode dormir, e só sem o fs lock. */
#define OPEN_FIFO INT64_MIN

typedef struct {
    uint8_t used, readable, writable, modified, directory;
    uint8_t random_device; /* /dev/urandom or /dev/random */
    uint8_t cache;         /* page cache entry plus one for read-only ext4 files */
    uint8_t unlinked;      /* o inode do ext4 já foi liberado: nada mais vai ao disco */
    uint8_t shared;        /* outro files[] abriu o mesmo inode: ver file_refresh */
    uint8_t stale;         /* o disco mudou depois que as páginas foram lidas */
    uint8_t name_removed;  /* o nome foi apagado com o arquivo aberto */
    uint64_t watch_self, watch_parent; /* inotify: o inode e o diretório (watch_key) */
    uint32_t modified_time; /* mtime da última escrita ainda não gravada */
    uint32_t flags;
    uint32_t size, position, page_count, inode;
    /* Bytes alterados desde a última gravação no ext4 ([start, end)); só os
     * blocos desse trecho são regravados. Sem isso, cada fsync regravava o
     * arquivo inteiro, e um download com fsync frequente ficava quadrático. */
    uint32_t dirty_start, dirty_end;
    uint32_t write_errors; /* falhas de gravação já relatadas (ext4_sync) */
    uint32_t tmpfs; /* tmpfs node handle; data lives in the node, not in pages[] */
    uint32_t proc;  /* nó de /proc ou /sys: o conteúdo é gerado a cada leitura do começo */
    uint8_t generated; /* o de proc já foi gerado */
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
 * pool, and reread them from disk each time. Cached pages are loaded once and
 * mapped copy-on-write: the cache holds one reference on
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
static char executable_paths[MAIOS_TASK_LIMIT][LINUX_PATH_MAX];
/* Diretório atual de cada processo (caminho sem links, pode ser em /tmp). Uma
 * tarefa do kernel usa o do shell do maiOS. */
static char working_directories[MAIOS_TASK_LIMIT][LINUX_PATH_MAX];
static uint16_t file_masks[MAIOS_TASK_LIMIT]; /* umask */
#define DEFAULT_UMASK 022u

static unsigned int files_group(void)
{
    return task_linux_files_group(task_current_id());
}

static int working_directory(char path[LINUX_PATH_MAX])
{
    unsigned int group = files_group();
    if (group < MAIOS_TASK_LIMIT && working_directories[group][0]) {
        strcpy(path, working_directories[group]);
        return 1;
    }
    return ext4_pwd(path, LINUX_PATH_MAX);
}

/* DIRETÓRIO/caminho, sem resolver nada. 0 ou -errno. */
static int join_path(const char *directory, const char *path, char absolute[LINUX_PATH_MAX])
{
    size_t length = strlen(directory), path_length = strlen(path);
    int separator = length && directory[length - 1] != '/';
    if (length + (size_t)separator + path_length >= LINUX_PATH_MAX) return -LINUX_ENAMETOOLONG;
    memcpy(absolute, directory, length);
    if (separator) absolute[length++] = '/';
    memcpy(absolute + length, path, path_length + 1);
    return 0;
}

static int absolute_path(const char *path, char absolute[LINUX_PATH_MAX])
{
    if (!*path) return -LINUX_ENOENT;
    char directory[LINUX_PATH_MAX];
    if (*path == '/') return join_path("", path, absolute);
    return working_directory(directory) ? join_path(directory, path, absolute) : -LINUX_EIO;
}

/* Resultado de um caminho: `path` não tem links, "." nem "..". */
typedef struct {
    char path[LINUX_PATH_MAX];
    uint8_t temporary;  /* em /tmp (tmpfs) */
    uint8_t generated;  /* em /proc ou /sys (linux_proc.h) */
    uint8_t kind;       /* KIND_*; 0: só falta o último nome */
    uint32_t parent;    /* inode do diretório (ext4) */
    uint32_t inode;     /* ext4 */
    uint32_t node;      /* tmpfs, ou o nó de linux_proc.h */
    uint32_t parent_node; /* tmpfs; 0 para o próprio /tmp */
} resolved_t;

static const char *leaf_name(const resolved_t *file)
{
    return strrchr(file->path, '/') + 1;
}

static uint8_t mode_kind(uint16_t mode)
{
    mode &= 0170000;
    return mode == 0040000 ? KIND_DIRECTORY : mode == 0120000 ? KIND_SYMLINK :
           mode == 0010000 ? KIND_FIFO : KIND_FILE;
}

/* Um passo: procura `name` no diretório at. kind fica 0 se não existe. */
static int resolve_step(resolved_t *at, const char *name)
{
    size_t length = strlen(at->path);
    int separator = length > 1;
    if (length + (size_t)separator + strlen(name) >= LINUX_PATH_MAX) return -LINUX_ENAMETOOLONG;
    if (separator) at->path[length++] = '/';
    strcpy(at->path + length, name);
    at->parent = at->inode;
    at->parent_node = at->node;
    at->kind = 0;
    if (!at->temporary && strcmp(at->path, "/tmp") == 0) {
        at->temporary = 1;
        at->inode = at->parent = 0;
    }
    uint32_t mounted = at->temporary || at->generated ? 0 : linux_proc_mount(at->path);
    if (at->generated || mounted) {
        linux_proc_info_t info;
        at->generated = 1;
        at->inode = at->parent = 0;
        at->node = mounted ? mounted : linux_proc_lookup(at->parent_node, name);
        if (at->node && linux_proc_info(at->node, &info)) at->kind = mode_kind(info.mode);
        return 0;
    }
    if (at->temporary) {
        int64_t node = tmpfs_lookup(at->path, 0);
        tmpfs_info_t info;
        if (node == -LINUX_ENOENT) { at->node = 0; return 0; }
        if (node < 0) return (int)node;
        if (!tmpfs_info((unsigned int)node, &info)) return -LINUX_ENOENT;
        at->node = (uint32_t)node;
        at->kind = mode_kind(info.mode);
        return 0;
    }
    uint16_t mode;
    int found = ext4_lookup(at->parent, name, &at->inode, &mode);
    if (found < 0) return -LINUX_EIO;
    if (found) at->kind = mode_kind(mode);
    else at->inode = 0;
    return 0;
}

static void resolve_root(resolved_t *at)
{
    memset(at, 0, sizeof(*at));
    at->path[0] = '/';
    at->kind = KIND_DIRECTORY;
    at->inode = at->parent = EXT4_ROOT_INODE;
}

/* Volta ao diretório pai de `at`, refazendo o caminho desde a raiz. */
static int resolve_parent(resolved_t *at)
{
    char path[LINUX_PATH_MAX];
    strcpy(path, at->path);
    *strrchr(path, '/') = 0;
    resolve_root(at);
    for (char *cursor = path; *cursor;) {
        char *name = ++cursor;
        while (*cursor && *cursor != '/') ++cursor;
        char end = *cursor;
        *cursor = 0;
        int error = resolve_step(at, name);
        if (error) return error;
        if (at->kind != KIND_DIRECTORY) return -LINUX_ENOENT;
        *cursor = end;
    }
    return 0;
}

/* Destino de um link (at->kind é KIND_SYMLINK): tamanho ou -errno. */
static int64_t link_target(const resolved_t *at, char *target, size_t capacity)
{
    if (at->generated) return linux_proc_readlink(at->node, target, capacity);
    return at->temporary ? tmpfs_readlink(at->path, target, capacity - 1)
                         : ext4_inode_target(at->inode, target, capacity);
}

/* Resolve um caminho absoluto, passando pelo ext4, pelo /tmp e pelo /proc. Se só o último
 * nome não existe, devolve 0 com kind 0. follow: segue um link no último nome.
 * 0 ou -errno. */
static int resolve(const char *absolute, int follow, resolved_t *at)
{
    char pending[2 * LINUX_PATH_MAX], name[EXT4_NAME_MAX + 1];
    unsigned int links = 0;
    size_t cursor = 0;
    strcpy(pending, absolute);
    resolve_root(at);
    for (;;) {
        while (pending[cursor] == '/') ++cursor;
        if (!pending[cursor]) return 0;
        size_t length = 0;
        while (pending[cursor] && pending[cursor] != '/') {
            if (length == EXT4_NAME_MAX) return -LINUX_ENAMETOOLONG;
            name[length++] = pending[cursor++];
        }
        name[length] = 0;
        size_t rest = cursor;
        while (pending[rest] == '/') ++rest;
        int last = !pending[rest], slash = pending[cursor] == '/';
        if (at->kind != KIND_DIRECTORY) return at->kind ? -LINUX_ENOTDIR : -LINUX_ENOENT;
        if (strcmp(name, ".") == 0) continue;
        if (strcmp(name, "..") == 0) {
            int error = at->path[1] ? resolve_parent(at) : 0;
            if (error) return error;
            continue;
        }
        resolved_t directory = *at;
        int error = resolve_step(at, name);
        if (error) return error;
        if (!at->kind) return last ? 0 : -LINUX_ENOENT;
        if (at->kind == KIND_SYMLINK && (follow || !last || slash)) {
            if (++links > SYMLINK_LIMIT) return -LINUX_ELOOP;
            char target[2 * LINUX_PATH_MAX];
            int64_t size = link_target(at, target, LINUX_PATH_MAX);
            if (size <= 0) return size < 0 ? (int)size : -LINUX_EIO;
            size_t remaining = strlen(pending + cursor);
            if ((size_t)size + remaining >= sizeof(pending)) return -LINUX_ENAMETOOLONG;
            memcpy(target + size, pending + cursor, remaining + 1);
            memcpy(pending, target, (size_t)size + remaining + 1);
            cursor = 0;
            if (pending[0] == '/') resolve_root(at);
            else *at = directory;
            continue;
        }
        if (at->kind != KIND_DIRECTORY && slash && last) return -LINUX_ENOTDIR;
    }
}

/* ---- inotify ------------------------------------------------------------- */

static uint64_t tmpfs_key(uint32_t node) { return node ? 1ull << 63 | tmpfs_inode(node) : 0; }

/* Identifica o inode para o inotify; 0 se o caminho não existe. */
static uint64_t watch_key(const resolved_t *at)
{
    /* Nada em /proc gera eventos, mas ele pode ser vigiado. */
    return !at->kind ? 0 : at->generated ? 1ull << 62 | at->node : at->temporary ? tmpfs_key(at->node) : at->inode;
}

static uint64_t parent_watch_key(const resolved_t *at)
{
    return !at->path[1] || at->generated ? 0 : at->temporary ? tmpfs_key(at->parent_node) : at->parent;
}

/* Evento com o nome, para quem vigia o diretório. */
static void notify_directory(const resolved_t *at, uint32_t mask, uint32_t cookie)
{
    linux_inotify_event(parent_watch_key(at), mask, cookie, leaf_name(at), 0);
}

static void notify_path(const resolved_t *at, uint32_t mask)
{
    if (at->kind == KIND_DIRECTORY) mask |= IN_ISDIR;
    notify_directory(at, mask, 0);
    linux_inotify_event(watch_key(at), mask, 0, 0, 0);
}

static void notify_file(const linux_file_t *file, uint32_t mask)
{
    if (!file || !file->path[0]) return;
    if (file->directory) mask |= IN_ISDIR;
    linux_inotify_event(file->watch_parent, mask, 0, strrchr(file->path, '/') + 1, file->name_removed);
    linux_inotify_event(file->watch_self, mask, 0, 0, 0);
}

/* O inode key não existe mais, e o número dele pode ser reaproveitado. O Linux
 * só avisa quando o último descritor fecha; aqui é logo ao apagar. */
static void inode_deleted(uint64_t key)
{
    for (size_t i = 0; i < FILE_OBJECT_COUNT; ++i) {
        if (!files[i].used || !key) continue;
        if (files[i].watch_self == key) { files[i].watch_self = 0; files[i].name_removed = 1; }
        if (files[i].watch_parent == key) files[i].watch_parent = 0;
    }
    linux_inotify_deleted(key);
}

static void set_executable_path(unsigned int group, const char *path)
{
    char *destination = executable_paths[group], absolute[LINUX_PATH_MAX];
    resolved_t file;
    destination[0] = 0;
    /* /proc/self/exe é absoluto e sem links; a glibc aborta se não for. */
    if (path && *path && !absolute_path(path, absolute))
        strcpy(destination, !resolve(absolute, 1, &file) && file.kind ? file.path : absolute);
}

static void linux_fs_set_executable_path_unlocked(const char *path)
{
    unsigned int group = files_group();
    if (group < MAIOS_TASK_LIMIT) set_executable_path(group, path);
}

int linux_fs_exec_lookup(const char *path, int any_mode, linux_exec_file_t *file)
{
    char absolute[LINUX_PATH_MAX];
    resolved_t found;
    fs_lock_enter();
    int error = absolute_path(path, absolute);
    if (!error) error = resolve(absolute, 1, &found);
    if (!error && !found.kind) error = -LINUX_ENOENT;
    if (!error) {
        uint16_t mode = 0;
        ext4_info_t info;
        tmpfs_info_t temporary;
        if (found.generated) mode = 0; /* nada em /proc é executável */
        else if (found.temporary ? tmpfs_info(found.node, &temporary) : ext4_inode_info(found.inode, &info))
            mode = found.temporary ? temporary.mode : info.mode;
        /* Root também precisa de algum bit x para executar. */
        if (found.kind != KIND_FILE || (!any_mode && !(mode & 0111))) error = -LINUX_EACCES;
        file->inode = found.inode;
        file->node = found.node;
    }
    fs_lock_leave();
    return error;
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

static linux_file_t *get_file(uint64_t fd)
{
    unsigned int group = files_group();
    if (group >= MAIOS_TASK_LIMIT || fd >= FD_LIMIT) return 0;
    uint8_t entry = file_fds[group][fd];
    return entry_is_file(entry) ? &files[entry - 1u] : 0;
}

/* Caminho do usuário em forma absoluta: relativo a dirfd (AT_FDCWD ou um
 * diretório aberto). 0 ou -errno. */
static int user_path_at(uint64_t dirfd, uint64_t user_path, char absolute[LINUX_PATH_MAX])
{
    char path[LINUX_PATH_MAX];
    int error = copy_user_string(user_path, path, sizeof(path));
    if (error) return error;
    if (!*path) return -LINUX_ENOENT;
    if (*path == '/' || (int32_t)dirfd == AT_FDCWD) return absolute_path(path, absolute);
    const linux_file_t *directory = get_file(dirfd);
    if (!directory) return -LINUX_EBADF;
    if (!directory->directory) return -LINUX_ENOTDIR;
    return join_path(directory->path, path, absolute);
}

/* O caminho só existe para open(): dispositivos e arquivos de rede gerados. */
/* O número N de /dev/ttyN, se esse console existe; 0 se não. */
static unsigned int console_number(const char *path)
{
    if (strncmp(path, "/dev/tty", 8) != 0 || !path[8] || path[8] == '0') return 0;
    unsigned int number = 0;
    for (const char *p = path + 8; *p; ++p) {
        if (*p < '0' || *p > '9' || number > LINUX_CONSOLES) return 0;
        number = number * 10u + (unsigned int)(*p - '0');
    }
    return number <= LINUX_CONSOLES ? number : 0;
}

static int is_special_path(const char *path)
{
    return strncmp(path, "/dev/", 5) == 0 ||
           strcmp(path, "/etc/hosts") == 0 || strcmp(path, "/etc/resolv.conf") == 0;
}

static int resolve_user(uint64_t dirfd, uint64_t user_path, int follow, resolved_t *file)
{
    char absolute[LINUX_PATH_MAX];
    int error = user_path_at(dirfd, user_path, absolute);
    return error ? error : resolve(absolute, follow, file);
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

/* Out of memory: gives back the files nobody has open. */
static int cache_reclaim(void)
{
    int dropped = 0;
    for (unsigned int i = 0; i < CACHE_COUNT; ++i)
        if (caches[i].used && !caches[i].opens) { cache_drop(&caches[i]); dropped = 1; }
    return dropped;
}

/* Finds or loads the cache entry for a file. Returns its index, or a negative errno (-ENOMEM: caller should fall back
 * to a private copy). */
static int cache_acquire(uint32_t inode, uint32_t size)
{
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
    entry->used = entry->opens = 1; /* aberto: cache_reclaim() não o tira no meio */
    entry->inode = inode;
    entry->size = size;
    uint32_t file_size = 0;
    int started = ext4_inode_read_start(inode, &file_size);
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

static int same_inode(const linux_file_t *a, const linux_file_t *b)
{
    return !a->tmpfs && !b->tmpfs && !a->unlinked && !b->unlinked && !a->directory &&
           !a->random_device && a->inode == b->inode;
}

static void mark_modified(linux_file_t *file)
{
    file->modified = 1;
    file->modified_time = ext4_time();
}

static int flush_file(linux_file_t *file)
{
    if (!file->used || !file->modified || file->tmpfs || file->unlinked) return 1;
    if (!ext4_inode_write_begin(file->inode)) return 0;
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
    ok = ext4_write_finish_time(file->size, file->modified_time) && ok;
    cache_invalidate(file->inode);
    if (file->shared)
        for (size_t i = 0; i < FILE_OBJECT_COUNT; ++i)
            if (&files[i] != file && files[i].used && same_inode(&files[i], file)) files[i].stale = 1;
    if (ok) {
        file->modified = 0;
        file->dirty_start = file->dirty_end = 0;
    }
    return ok;
}

/* Lê do ext4 para páginas próprias do arquivo. 0 ou -errno. */
static int load_file(linux_file_t *file)
{
    uint32_t size;
    if (!ext4_inode_read_start(file->inode, &size)) return -LINUX_EIO;
    int error = size > FILE_MAX_SIZE || !reserve_pages(file, (size + 4095u) / 4096u) ? -LINUX_ENOMEM : 0;
    uint8_t block[FILE_BLOCK_SIZE];
    for (uint32_t offset = 0; !error && offset < size; offset += FILE_BLOCK_SIZE) {
        size_t count = size - offset < FILE_BLOCK_SIZE ? size - offset : FILE_BLOCK_SIZE;
        if (!ext4_read_block(offset / FILE_BLOCK_SIZE, block)) error = -LINUX_EIO;
        else file_store(file, offset, block, count);
    }
    ext4_read_end();
    if (!error) file->size = size;
    return error;
}

/* Cada files[] tem a própria cópia do conteúdo. Se o mesmo arquivo foi aberto
 * mais de uma vez, grava o que os outros mudaram e relê antes de cada uso, para
 * que todos vejam o mesmo conteúdo. 0 ou -errno. */
static int file_refresh(linux_file_t *file)
{
    if (!file->shared || file->unlinked) return 0;
    for (size_t i = 0; i < FILE_OBJECT_COUNT; ++i)
        if (&files[i] != file && files[i].used && files[i].modified && same_inode(&files[i], file))
            (void)flush_file(&files[i]);
    if (!file->stale) return 0;
    if (!flush_file(file)) return -LINUX_EIO;
    if (file->cache) {
        --caches[file->cache - 1u].opens;
        file->cache = 0;
    }
    release_file_pages(file);
    file->page_count = 0;
    file->stale = 0;
    return load_file(file);
}

/* Um arquivo aberto agora divide o inode com os já abertos. */
static void file_share(linux_file_t *file)
{
    for (size_t i = 0; i < FILE_OBJECT_COUNT; ++i)
        if (&files[i] != file && files[i].used && same_inode(&files[i], file)) {
            files[i].shared = file->shared = 1;
            (void)flush_file(&files[i]);
        }
}

static int release_file(unsigned int index)
{
    if (--file_refs[index]) return 1;
    int ok = flush_file(&files[index]);
    notify_file(&files[index], files[index].writable ? IN_CLOSE_WRITE : IN_CLOSE_NOWRITE);
    discard_file(&files[index]);
    return ok;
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
    memcpy(working_directories[target], working_directories[source], sizeof(working_directories[0]));
    file_masks[target] = file_masks[source];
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
    working_directories[group][0] = 0;
    file_masks[group] = DEFAULT_UMASK;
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
        /* Sem ::1: não há IPv6. */
        static const char hosts[] = "127.0.0.1 localhost\n";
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

static uint16_t creation_mode(unsigned int group, uint64_t mode)
{
    return (uint16_t)(mode & 07777u & ~(uint64_t)file_masks[group]);
}

/* files[] novo para `at`, já com os campos comuns. */
static linux_file_t *new_file(int index, const resolved_t *at, uint64_t flags)
{
    linux_file_t *file = &files[index];
    memset(file, 0, sizeof(*file));
    file->used = 1;
    file->directory = at->kind == KIND_DIRECTORY;
    file->readable = (flags & O_ACCMODE) != O_WRONLY;
    file->writable = (flags & O_ACCMODE) != 0 && !file->directory;
    file->flags = (uint32_t)flags;
    file->inode = at->inode;
    strcpy(file->path, at->path);
    file->watch_self = at->inode;
    file->watch_parent = parent_watch_key(at);
    return file;
}

static int64_t open_tmpfs(unsigned int group, resolved_t *at, uint64_t flags, uint64_t mode)
{
    unsigned int descriptor;
    int index = find_file_slot(group, &descriptor);
    if (index < 0) return -24;
    int64_t node = at->kind ? (int64_t)at->node
                            : tmpfs_create(at->path, 0, 0, creation_mode(group, mode));
    if (node < 0) return node;
    if (!at->kind) notify_directory(at, IN_CREATE, 0);
    if (at->kind && (flags & O_TRUNC) && (flags & O_ACCMODE)) {
        int64_t truncated = tmpfs_truncate((unsigned int)node, 0);
        if (truncated < 0) return truncated;
    }
    linux_file_t *file = new_file(index, at, flags);
    tmpfs_ref((unsigned int)node);
    file->tmpfs = (uint32_t)node;
    file->inode = (uint32_t)tmpfs_inode((unsigned int)node);
    file->watch_self = tmpfs_key((uint32_t)node);
    if (flags & O_APPEND) file->position = tmpfs_size((unsigned int)node);
    notify_file(file, IN_OPEN);
    if (at->kind && (flags & O_TRUNC) && (flags & O_ACCMODE)) notify_file(file, IN_MODIFY);
    return publish_file(group, descriptor, (unsigned int)index);
}

static int64_t open_proc(unsigned int group, const resolved_t *at, uint64_t flags)
{
    linux_proc_info_t info;
    unsigned int descriptor;
    if (!linux_proc_info(at->node, &info)) return -LINUX_ENOENT;
    if ((flags & O_ACCMODE) && !(info.mode & 0200u)) return -LINUX_EACCES;
    int index = find_file_slot(group, &descriptor);
    if (index < 0) return -24;
    linux_file_t *file = new_file(index, at, flags);
    file->proc = at->node;
    file->inode = PROC_INODE | at->node;
    return publish_file(group, descriptor, (unsigned int)index);
}

static int proc_append(void *context, const char *text, size_t length)
{
    linux_file_t *file = context;
    if (length > FILE_MAX_SIZE - file->size ||
        !reserve_pages(file, (uint32_t)((file->size + length + 4095u) / 4096u))) return 0;
    file_store(file, file->size, (const uint8_t *)text, length);
    file->size += (uint32_t)length;
    return 1;
}

/* Quem volta ao começo (lseek, pread) lê os valores de agora: o top mantém
 * /proc/stat aberto. 0 ou -errno. */
static int proc_refresh(linux_file_t *file, uint64_t position)
{
    if (position && file->generated) return 0;
    scheduler_critical_enter(); /* nenhum processo muda no meio do texto */
    file->size = 0;
    file->generated = 1;
    int error = linux_proc_generate(file->proc, proc_append, file);
    scheduler_critical_leave();
    return error;
}

static uint32_t current_size(const linux_file_t *file)
{
    return file->tmpfs ? tmpfs_size(file->tmpfs) : file->size;
}

static int stat_tmpfs(uint32_t node, linux_stat_t *stat);
static int stat_inode(uint32_t inode, linux_stat_t *stat);
static int stat_resolved(const resolved_t *at, linux_stat_t *stat);

/* Com OPEN_FIFO, fifo diz qual. */
static int64_t linux_fs_openat_unlocked(uint64_t dirfd, uint64_t user_path, uint64_t flags, uint64_t mode,
                                        linux_object_stat_t *fifo)
{
    char path[LINUX_PATH_MAX];
    int copied = user_path_at(dirfd, user_path, path);
    if (copied) return copied;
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
    const linux_tty_t *own = linux_process_tty();
    unsigned int console = console_number(path);
    if (console && &linux_console_ttys[console - 1u] != own) return -LINUX_EACCES;
    if (console || strcmp(path, "/dev/console") == 0 ||
        (strcmp(path, "/dev/tty") == 0 && linux_tty_current() == own)) {
        int descriptor = find_descriptor(group, FD_FIRST);
        if (descriptor < 0) return -24;
        file_fds[group][descriptor] = FD_CONSOLE;
        file_cloexec[group][descriptor] = (flags & 0x80000u) != 0; /* O_CLOEXEC */
        return descriptor;
    }
    int64_t pty_fd = linux_pty_open_path(path, flags);
    if (pty_fd != -38) return pty_fd;
    resolved_t at;
    int exclusive = (flags & O_CREAT) && (flags & O_EXCL);
    int error = resolve(path, !(flags & O_NOFOLLOW) && !exclusive, &at);
    if (error) return error;
    if (at.kind && exclusive) return -LINUX_EEXIST;
    if (at.kind == KIND_SYMLINK) return -LINUX_ELOOP;
    if (!at.kind && !(flags & O_CREAT)) return -LINUX_ENOENT;
    if (!at.kind && path[strlen(path) - 1] == '/') return -LINUX_EISDIR;
    if (at.kind == KIND_DIRECTORY && (flags & (O_ACCMODE | O_CREAT | O_TRUNC))) return -LINUX_EISDIR;
    if (at.kind && at.kind != KIND_DIRECTORY && (flags & O_DIRECTORY)) return -LINUX_ENOTDIR;
    if (at.kind == KIND_FIFO) {
        linux_stat_t stat;
        if (!stat_resolved(&at, &stat)) return -LINUX_EIO;
        *fifo = (linux_object_stat_t){ .device = stat.st_dev, .inode = stat.st_ino, .mode = stat.st_mode,
                                       .uid = stat.st_uid, .gid = stat.st_gid };
        notify_path(&at, IN_OPEN);
        return OPEN_FIFO;
    }
    if (at.generated) return at.kind ? open_proc(group, &at, flags) : -LINUX_ENOENT;
    if (at.temporary) return open_tmpfs(group, &at, flags, mode);

    unsigned int descriptor;
    int index = find_file_slot(group, &descriptor);
    if (index < 0) return -24;
    int truncated = at.kind == KIND_FILE && (flags & O_TRUNC) && (flags & O_ACCMODE);
    if (!at.kind) {
        error = ext4_create_at(at.parent, leaf_name(&at), creation_mode(group, mode), &at.inode);
        if (error) return error;
        notify_directory(&at, IN_CREATE, 0);
    }
    linux_file_t *file = new_file(index, &at, flags);
    file->write_errors = ext4_write_errors();
    if (at.kind != KIND_FILE) {
        notify_file(file, IN_OPEN);
        return publish_file(group, descriptor, (unsigned int)index);
    }

    file_share(file);
    file->stale = 0; /* ainda não leu nada */
    ext4_info_t info;
    if (!ext4_inode_info(at.inode, &info)) error = -LINUX_EIO;
    else if (info.size > FILE_MAX_SIZE) error = -LINUX_ENOMEM;
    else if (truncated) mark_modified(file);
    else if (info.size) {
        int cached = file->writable ? -LINUX_ENOMEM : cache_acquire(at.inode, info.size);
        if (cached >= 0) {
            file->cache = (uint8_t)(cached + 1);
            file->size = info.size;
        } else error = cached == -LINUX_EIO ? cached : load_file(file);
    }
    if (error) { discard_file(file); return error; }
    /* Quem lê o mesmo arquivo precisa ver o tamanho zero já. */
    if (file->shared && file->modified) (void)flush_file(file);
    if (flags & O_APPEND) file->position = file->size;
    notify_file(file, IN_OPEN);
    if (truncated) notify_file(file, IN_MODIFY);
    return publish_file(group, descriptor, (unsigned int)index);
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
    int refreshed = file_refresh(file);
    if (refreshed) return refreshed;
    uint64_t position = positional ? offset : file->position;
    if (file->proc) refreshed = proc_refresh(file, position);
    if (refreshed) return refreshed;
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
    if (file->proc) {
        char text[64];
        size_t length = count < sizeof(text) ? (size_t)count : sizeof(text);
        if (!memory_copy_from_user(text, buffer, length)) return -LINUX_EFAULT;
        int64_t written = linux_proc_write(file->proc, text, length);
        return written < 0 ? written : (int64_t)count;
    }
    int refreshed = file_refresh(file);
    if (refreshed) return refreshed;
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
    if (position > file->size) mark_dirty(file, file->size, (uint32_t)position);
    if (position + done > file->size) file->size = (uint32_t)(position + done);
    if (!positional) file->position = (uint32_t)(position + done);
    mark_dirty(file, (uint32_t)position, (uint32_t)(position + done));
    mark_modified(file);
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
    int refreshed = whence == 2 ? file_refresh(file) : 0;
    if (refreshed) return refreshed;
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
    uint32_t proc;
    if (is_fd) {
        linux_file_t *file = target >= 3 ? get_file(target) : 0;
        temporary = file && file->tmpfs;
        proc = file ? file->proc : 0;
    } else {
        resolved_t at;
        int error = resolve_user((uint64_t)(int64_t)AT_FDCWD, target, 1, &at);
        if (error) return error;
        if (!at.kind) return -LINUX_ENOENT;
        temporary = at.temporary;
        proc = at.generated ? at.node : 0;
    }
    /* Real capacities matter: Firefox sizes its site-data quota (localStorage,
       IndexedDB) from the free space here, and zero makes every write fail. */
    if (proc) {
        info.type = linux_proc_is_sysfs(proc) ? 0x62656572 : 0x9fa0; /* SYSFS_MAGIC, PROC_SUPER_MAGIC */
        info.bsize = info.frsize = 4096;
    } else if (temporary) {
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

static int stat_tmpfs(uint32_t node, linux_stat_t *stat)
{
    tmpfs_info_t info;
    if (!tmpfs_info(node, &info)) return 0;
    *stat = (linux_stat_t){ .st_dev = 2, /* the inode numbers are separate from ext4's */
        .st_ino = info.inode, .st_nlink = info.links, .st_mode = info.mode,
        .st_uid = info.uid, .st_gid = info.gid, .st_size = info.size, .st_blksize = 4096,
        .st_blocks = (info.size + 511u) / 512u, .atime_sec = info.atime,
        .mtime_sec = info.mtime, .ctime_sec = info.ctime };
    return 1;
}

static int stat_inode(uint32_t inode, linux_stat_t *stat)
{
    ext4_info_t info;
    if (!ext4_inode_info(inode, &info)) return 0;
    *stat = (linux_stat_t){ .st_dev = 1, .st_ino = inode, .st_nlink = info.links,
        .st_mode = info.mode, .st_uid = info.uid, .st_gid = info.gid, .st_size = info.size,
        .st_blksize = 4096, .st_blocks = info.sectors, .atime_sec = info.atime,
        .mtime_sec = info.mtime, .ctime_sec = info.ctime };
    /* O que algum processo escreveu e ainda não foi ao disco. */
    for (size_t i = 0; i < FILE_OBJECT_COUNT; ++i)
        if (files[i].used && files[i].modified && !files[i].tmpfs && !files[i].unlinked &&
            files[i].inode == inode) {
            stat->st_size = files[i].size;
            stat->st_blocks = (files[i].size + 511u) / 512u;
            stat->mtime_sec = stat->ctime_sec = files[i].modified_time;
            if (!stat->atime_sec) stat->atime_sec = files[i].modified_time;
        }
    return 1;
}

static int stat_proc(uint32_t node, linux_stat_t *stat)
{
    linux_proc_info_t info;
    if (!linux_proc_info(node, &info)) return 0;
    uint32_t now = ext4_time();
    *stat = (linux_stat_t){ .st_dev = linux_proc_is_sysfs(node) ? 5 : 4, .st_ino = PROC_INODE | node,
        .st_nlink = info.links, .st_mode = info.mode, .st_blksize = 1024,
        .atime_sec = now, .mtime_sec = now, .ctime_sec = now }; /* st_size é 0, como no Linux */
    return 1;
}

static int stat_resolved(const resolved_t *at, linux_stat_t *stat)
{
    return at->generated ? stat_proc(at->node, stat) :
           at->temporary ? stat_tmpfs(at->node, stat) : stat_inode(at->inode, stat);
}

/* Um console aberto, ou /dev/ttyN de qualquer um (o ps procura o terminal de cada
 * processo assim). */
static linux_stat_t console_stat(const linux_tty_t *tty)
{
    uint32_t device = tty == &linux_console_ttys[LINUX_CONSOLES] ? 0x501u : linux_tty_device(tty);
    return (linux_stat_t){ .st_dev = 1, .st_ino = device, .st_nlink = 1, .st_mode = 0020600,
                           .st_rdev = device, .st_blksize = FILE_BLOCK_SIZE };
}

static int64_t linux_fs_fstat_unlocked(uint64_t fd, uint64_t user_stat)
{
    if (linux_memfd_fd_valid(fd)) return linux_memfd_fstat(fd, user_stat);
    if (is_console(files_group(), fd)) {
        linux_stat_t stat = console_stat(linux_process_tty());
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
    linux_stat_t stat;
    if (file->proc) {
        if (!stat_proc(file->proc, &stat)) return -LINUX_ENOENT; /* o processo acabou */
    } else if (file->tmpfs) {
        if (!stat_tmpfs(file->tmpfs, &stat)) return -LINUX_EIO;
    } else if (file->unlinked || file->inode >= 0x7ffe0000u || !file->path[0]) {
        /* Sem inode no disco: arquivo apagado ou gerado. */
        stat = (linux_stat_t){ .st_dev = 1, .st_ino = file->inode, .st_nlink = !file->unlinked,
            .st_mode = file->unlinked ? 0100600 : 0100444, .st_size = (int64_t)file->size,
            .st_blksize = FILE_BLOCK_SIZE, .st_blocks = (file->size + 511u) / 512u,
            .atime_sec = file->modified_time, .mtime_sec = file->modified_time, .ctime_sec = file->modified_time };
    } else if (!stat_inode(file->inode, &stat)) return -LINUX_EIO;
    return memory_copy_to_user(user_stat, &stat, sizeof(stat)) ? 0 : -LINUX_EFAULT;
}

typedef struct __attribute__((packed)) {
    uint64_t ino;
    int64_t offset;
    uint16_t record_length;
    uint8_t type;
    char name[];
} linux_dirent64_t;

static int64_t linux_fs_getdents64_unlocked(uint64_t fd, uint64_t user_buffer, uint64_t count)
{
    linux_file_t *file = get_file(fd);
    if (!file) return -LINUX_EBADF;
    if (!file->directory) return -LINUX_ENOTDIR;
    uint8_t record[DIRENT_RECORD_MAX];
    uint64_t written = 0;
    for (;;) {
        char name[EXT4_NAME_MAX + 1];
        uint32_t position = file->position, inode = 0;
        int found, kind = 0;
        uint8_t type = 0;
        if (file->proc) {
            linux_proc_info_t info;
            uint32_t node;
            found = linux_proc_child(file->proc, &position, name, &node);
            if (found) {
                inode = PROC_INODE | node;
                type = !linux_proc_info(node, &info) ? 0 : (uint8_t)(info.mode >> 12); /* DT_* */
            }
        } else if (file->tmpfs) {
            found = tmpfs_child(file->tmpfs, &position, name, &kind);
            type = kind == 1 ? 4 : kind == 2 ? 10 : kind == 3 ? 1 : 8;
            inode = position + 1u;
        } else {
            found = ext4_next_entry(file->inode, &position, name, &inode, &type);
            type = type == 1 ? 8 : type == 2 ? 4 : type == 7 ? 10 : type == 5 ? 1 : 0; /* DT_* */
        }
        if (found < 0) return written ? (int64_t)written : -LINUX_EIO;
        if (!found) return (int64_t)written;
        size_t name_length = strlen(name);
        size_t record_length = (offsetof(linux_dirent64_t, name) + name_length + 1 + 7) & ~(size_t)7;
        if (record_length > count - written) return written ? (int64_t)written : -LINUX_EINVAL;
        memset(record, 0, record_length);
        linux_dirent64_t *dirent = (linux_dirent64_t *)record;
        dirent->ino = inode;
        dirent->offset = position;
        dirent->record_length = (uint16_t)record_length;
        dirent->type = type;
        memcpy(dirent->name, name, name_length + 1);
        if (!memory_copy_to_user(user_buffer + written, record, record_length))
            return written ? (int64_t)written : -LINUX_EFAULT;
        written += record_length;
        file->position = position;
    }
}

static int64_t linux_fs_stat_path_unlocked(uint64_t dirfd, uint64_t user_path, int follow, uint64_t user_stat)
{
    char path[LINUX_PATH_MAX];
    int error = user_path_at(dirfd, user_path, path);
    if (error) return error;
    if (console_number(path)) {
        linux_stat_t console = console_stat(&linux_console_ttys[console_number(path) - 1u]);
        return memory_copy_to_user(user_stat, &console, sizeof(console)) ? 0 : -LINUX_EFAULT;
    }
    if (is_special_path(path)) return -LINUX_ENOSYS; /* quem chama abre e usa fstat */
    resolved_t at;
    error = resolve(path, follow, &at);
    if (error) return error;
    if (!at.kind) return -LINUX_ENOENT;
    linux_stat_t stat;
    if (!stat_resolved(&at, &stat)) return -LINUX_ENOENT;
    return memory_copy_to_user(user_stat, &stat, sizeof(stat)) ? 0 : -LINUX_EFAULT;
}

int64_t linux_fs_stat_to_statx(uint64_t user_buffer)
{
    linux_stat_t stat;
    if (!memory_copy_from_user(&stat, user_buffer, sizeof(stat))) return -LINUX_EFAULT;
    linux_statx_t statx = {
        .mask = 0x7ffu, /* STATX_BASIC_STATS */
        .blksize = (uint32_t)stat.st_blksize, .nlink = (uint32_t)stat.st_nlink,
        .uid = stat.st_uid, .gid = stat.st_gid, .mode = (uint16_t)stat.st_mode,
        .ino = stat.st_ino, .size = stat.st_size, .blocks = stat.st_blocks,
        .atime = { .seconds = stat.atime_sec }, .mtime = { .seconds = stat.mtime_sec },
        .ctime = { .seconds = stat.ctime_sec },
        .rdev_major = (uint32_t)(stat.st_rdev >> 8), .rdev_minor = (uint32_t)(stat.st_rdev & 255u),
        .dev_major = (uint32_t)(stat.st_dev >> 8), .dev_minor = (uint32_t)(stat.st_dev & 255u) };
    return memory_copy_to_user(user_buffer, &statx, sizeof(statx)) ? 0 : -LINUX_EFAULT;
}

/* mode: R_OK 4, W_OK 2, X_OK 1. Tudo roda como root, que só precisa de permissão
 * para executar. */
static int64_t linux_fs_access_unlocked(uint64_t dirfd, uint64_t user_path, uint64_t mode, int follow)
{
    char path[LINUX_PATH_MAX];
    int error = user_path_at(dirfd, user_path, path);
    if (error) return error;
    if (is_special_path(path)) return -LINUX_ENOSYS;
    resolved_t at;
    error = resolve(path, follow, &at);
    if (error) return error;
    if (!at.kind) return -LINUX_ENOENT;
    linux_stat_t stat;
    if (!stat_resolved(&at, &stat)) return -LINUX_ENOENT;
    return (mode & 1u) && at.kind != KIND_DIRECTORY && !(stat.st_mode & 0111u) ? -LINUX_EACCES : 0;
}

/* O evento do inotify para uma mudança de atributos: só uma das datas conta
 * como acesso ou modificação. */
static uint32_t attribute_event(unsigned int which)
{
    return which == EXT4_SET_ATIME ? IN_ACCESS : which == EXT4_SET_MTIME ? IN_MODIFY : IN_ATTRIB;
}

/* Muda modo, dono ou datas de um inode (which: EXT4_SET_*). */
static int64_t set_attributes(uint32_t node, uint32_t inode, unsigned int which, const ext4_info_t *info)
{
    if (node) {
        tmpfs_info_t temporary = { .mode = info->mode, .uid = info->uid, .gid = info->gid,
                                   .atime = info->atime, .mtime = info->mtime };
        return tmpfs_set(node, which, &temporary) ? 0 : -LINUX_EIO;
    }
    /* Uma gravação posterior trocaria o mtime escolhido agora. */
    if (which & EXT4_SET_MTIME)
        for (size_t i = 0; i < FILE_OBJECT_COUNT; ++i)
            if (files[i].used && !files[i].tmpfs && files[i].inode == inode) (void)flush_file(&files[i]);
    return ext4_inode_set(inode, which, info) ? 0 : -LINUX_EIO;
}

static int64_t linux_fs_set_attributes_unlocked(uint64_t dirfd, uint64_t user_path, int follow,
                                                unsigned int which, const ext4_info_t *info)
{
    if (!user_path) { /* no próprio descritor */
        linux_file_t *file = get_file(dirfd);
        if (!file) return linux_fs_fd_valid(dirfd) ? 0 : -LINUX_EBADF;
        if (file->proc) return -1; /* EPERM */
        if (file->unlinked || file->random_device || !file->path[0]) return 0;
        int64_t changed = set_attributes(file->tmpfs, file->inode, which, info);
        if (!changed) notify_file(file, attribute_event(which));
        return changed;
    }
    char path[LINUX_PATH_MAX];
    int error = user_path_at(dirfd, user_path, path);
    if (error) return error;
    if (is_special_path(path)) return 0;
    resolved_t at;
    error = resolve(path, follow, &at);
    if (error) return error;
    if (!at.kind) return -LINUX_ENOENT;
    if (at.generated) return -1; /* EPERM */
    if (at.kind == KIND_SYMLINK && which == EXT4_SET_MODE) return -95; /* EOPNOTSUPP */
    int64_t result = set_attributes(at.node, at.inode, which, info);
    if (!result) notify_path(&at, attribute_event(which));
    return result;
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
    if (file->proc) return -LINUX_EINVAL;
    if (file->tmpfs) return tmpfs_truncate(file->tmpfs, (uint32_t)length);
    int refreshed = file_refresh(file);
    if (refreshed) return refreshed;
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
    mark_modified(file);
    return 0;
}

/* Último nome de um caminho que será criado, apagado ou renomeado. */
static int resolve_entry(uint64_t dirfd, uint64_t user_path, resolved_t *at)
{
    char path[LINUX_PATH_MAX];
    int error = user_path_at(dirfd, user_path, path);
    if (error) return error;
    /* "dir/" se refere ao próprio nome, sem seguir um link que esteja ali. */
    size_t length = strlen(path);
    while (length > 1 && path[length - 1] == '/') path[--length] = 0;
    error = resolve(path, 0, at);
    if (error) return error;
    const char *last = strrchr(path, '/') + 1;
    if (!at->path[1]) return -16; /* EBUSY: a raiz */
    if (at->generated && !at->kind) return -LINUX_ENOENT; /* nada se cria em /proc */
    return strcmp(last, ".") == 0 ? -LINUX_EINVAL : strcmp(last, "..") == 0 ? -39 : 0;
}

/* O inode vai ser liberado: quem o tem aberto continua com o conteúdo em
 * memória, mas nada mais pode ser gravado nele. */
static void forget_inode(uint32_t inode)
{
    cache_invalidate(inode);
    for (size_t i = 0; i < FILE_OBJECT_COUNT; ++i)
        if (files[i].used && !files[i].tmpfs && !files[i].random_device && files[i].inode == inode) {
            (void)file_refresh(&files[i]);
            files[i].unlinked = 1;
        }
}

static int last_link(uint32_t inode)
{
    ext4_info_t info;
    return ext4_inode_info(inode, &info) && info.links <= 1;
}

/* O último nome de `at` vai sumir com o inode? */
static int removes_inode(const resolved_t *at)
{
    return at->temporary || at->kind == KIND_DIRECTORY || last_link(at->inode);
}

static void entry_removed(const resolved_t *at, uint64_t key, uint64_t inode, int gone)
{
    if (!gone) return;
    if (at->kind == KIND_FIFO) linux_fifo_forget(at->temporary ? 2 : 1, inode); /* st_dev */
    inode_deleted(key);
}

static int64_t linux_fs_unlink_unlocked(uint64_t dirfd, uint64_t user_path, int directory)
{
    resolved_t at;
    int error = resolve_entry(dirfd, user_path, &at);
    if (error) return error;
    if (!at.kind) return -LINUX_ENOENT;
    if (at.generated) return -1; /* EPERM */
    /* Antes de apagar, enquanto o inode ainda diz quem é. */
    uint64_t key = watch_key(&at), inode = at.temporary ? tmpfs_inode(at.node) : at.inode;
    int gone = removes_inode(&at);
    int64_t result;
    if (at.temporary) result = tmpfs_unlink(at.path, directory);
    else {
        if (at.kind == KIND_FILE && !directory && gone) forget_inode(at.inode);
        result = ext4_remove_at(at.parent, leaf_name(&at), directory);
    }
    if (result) return result;
    if (!directory) linux_inotify_event(key, IN_ATTRIB, 0, 0, 0); /* st_nlink */
    entry_removed(&at, key, inode, gone);
    notify_directory(&at, IN_DELETE | (directory ? IN_ISDIR : 0), 0);
    return 0;
}

static int64_t linux_fs_mkdir_unlocked(uint64_t dirfd, uint64_t user_path, uint64_t mode)
{
    resolved_t at;
    unsigned int group = files_group();
    int error = resolve_entry(dirfd, user_path, &at);
    if (error) return error == -16 || error == -LINUX_EINVAL || error == -39 ? -LINUX_EEXIST : error;
    if (at.kind) return -LINUX_EEXIST;
    if (group >= MAIOS_TASK_LIMIT) return -LINUX_EIO;
    int64_t result = at.temporary ? tmpfs_create(at.path, 1, 0, creation_mode(group, mode))
                                  : ext4_mkdir_at(at.parent, leaf_name(&at), creation_mode(group, mode));
    if (result < 0) return result;
    notify_directory(&at, IN_CREATE | IN_ISDIR, 0);
    return 0;
}

static int64_t linux_fs_mknod_unlocked(uint64_t dirfd, uint64_t user_path, uint64_t mode)
{
    resolved_t at;
    unsigned int group = files_group();
    uint64_t type = mode & 0170000u;
    if (type && type != 0100000 && type != 0010000 && type != 0020000 && type != 0060000 &&
        type != 0140000 && type != 0040000) return -LINUX_EINVAL;
    int error = resolve_entry(dirfd, user_path, &at);
    if (error) return error == -16 || error == -LINUX_EINVAL || error == -39 ? -LINUX_EEXIST : error;
    if (at.kind) return -LINUX_EEXIST;
    if (type && type != 0100000 && type != 0010000) return -1; /* EPERM: sem dispositivos nem sockets */
    if (group >= MAIOS_TASK_LIMIT) return -LINUX_EIO;
    uint16_t permissions = creation_mode(group, mode);
    int64_t result;
    if (at.temporary) result = tmpfs_create(at.path, 0, 0, (uint16_t)(type == 0010000 ? type | permissions : permissions));
    else if (type == 0010000) result = ext4_fifo_at(at.parent, leaf_name(&at), permissions);
    else result = ext4_create_at(at.parent, leaf_name(&at), permissions, &at.inode);
    if (result < 0) return result;
    notify_directory(&at, IN_CREATE, 0);
    return 0;
}

static int64_t linux_fs_watch_key_unlocked(uint64_t user_path, int follow, int only_directory, uint64_t *key)
{
    resolved_t at;
    int error = resolve_user((uint64_t)(int64_t)AT_FDCWD, user_path, follow, &at);
    if (error) return error;
    if (!at.kind) return -LINUX_ENOENT;
    if (only_directory && at.kind != KIND_DIRECTORY) return -LINUX_ENOTDIR;
    *key = watch_key(&at);
    return 0;
}

static int64_t linux_fs_symlink_unlocked(uint64_t user_target, uint64_t dirfd, uint64_t user_path)
{
    char target[LINUX_PATH_MAX];
    int error = copy_user_string(user_target, target, sizeof(target));
    if (error) return error;
    if (!*target) return -LINUX_ENOENT;
    resolved_t at;
    error = resolve_entry(dirfd, user_path, &at);
    if (error) return error;
    if (at.kind) return -LINUX_EEXIST;
    int64_t result = at.temporary ? tmpfs_create(at.path, 0, target, 0)
                                  : ext4_symlink_at(at.parent, leaf_name(&at), target);
    if (result < 0) return result;
    notify_directory(&at, IN_CREATE, 0);
    return 0;
}

static int64_t linux_fs_link_unlocked(uint64_t old_dirfd, uint64_t old_user_path,
                                      uint64_t new_dirfd, uint64_t new_user_path, int follow)
{
    resolved_t source, target;
    int error = resolve_user(old_dirfd, old_user_path, follow, &source);
    if (!error) error = resolve_entry(new_dirfd, new_user_path, &target);
    if (error) return error;
    if (!source.kind) return -LINUX_ENOENT;
    if (target.kind) return -LINUX_EEXIST;
    if (source.temporary != target.temporary || source.generated) return -LINUX_EXDEV;
    if (source.kind == KIND_DIRECTORY || source.temporary) return -1; /* EPERM: o tmpfs não tem */
    int64_t result = ext4_link_at(source.inode, target.parent, leaf_name(&target));
    if (result) return result;
    linux_inotify_event(watch_key(&source), IN_ATTRIB, 0, 0, 0);
    notify_directory(&target, IN_CREATE, 0);
    return 0;
}

/* Um diretório mudou de nome: corrige os caminhos guardados que passam por ele. */
static void rename_prefix(char path[LINUX_PATH_MAX], const char *old_path, const char *new_path)
{
    size_t old_length = strlen(old_path), new_length = strlen(new_path);
    if (strncmp(path, old_path, old_length) || (path[old_length] && path[old_length] != '/')) return;
    size_t rest = strlen(path + old_length);
    if (new_length + rest >= LINUX_PATH_MAX) return;
    memmove(path + new_length, path + old_length, rest + 1);
    memcpy(path, new_path, new_length);
}

static int64_t linux_fs_rename_unlocked(uint64_t old_dirfd, uint64_t old_user_path,
                                        uint64_t new_dirfd, uint64_t new_user_path, uint64_t flags)
{
    resolved_t source, target;
    if (flags & ~1ull) return -LINUX_EINVAL; /* só RENAME_NOREPLACE */
    int error = resolve_entry(old_dirfd, old_user_path, &source);
    if (!error) error = resolve_entry(new_dirfd, new_user_path, &target);
    if (error) return error;
    if (!source.kind) return -LINUX_ENOENT;
    if (target.kind && (flags & 1u)) return -LINUX_EEXIST;
    if (source.generated || target.generated) return -1; /* EPERM */
    if (source.temporary != target.temporary) return -LINUX_EXDEV; /* /tmp is its own filesystem */
    size_t length = strlen(source.path);
    if (source.kind == KIND_DIRECTORY && strncmp(target.path, source.path, length) == 0 &&
        target.path[length] == '/') return -LINUX_EINVAL;
    int64_t result;
    uint64_t source_key = watch_key(&source), target_key = watch_key(&target);
    uint64_t target_inode = !target.kind ? 0 : target.temporary ? tmpfs_inode(target.node) : target.inode;
    int target_gone = target.kind && removes_inode(&target);
    if (source.temporary) result = tmpfs_rename(source.path, target.path);
    else {
        if (target.kind == KIND_FILE && source.kind != KIND_DIRECTORY &&
            target.inode != source.inode && last_link(target.inode)) forget_inode(target.inode);
        result = ext4_rename_at(source.parent, leaf_name(&source), target.parent, leaf_name(&target));
    }
    if (result || source_key == target_key) return result; /* dois nomes do mesmo inode: nada muda */
    static uint32_t cookie;
    uint32_t kind = source.kind == KIND_DIRECTORY ? IN_ISDIR : 0;
    if (!++cookie) ++cookie;
    notify_directory(&source, IN_MOVED_FROM | kind, cookie);
    notify_directory(&target, IN_MOVED_TO | kind, cookie);
    linux_inotify_event(target_key, IN_ATTRIB, 0, 0, 0);
    linux_inotify_event(source_key, IN_MOVE_SELF, 0, 0, 0);
    entry_removed(&target, target_key, target_inode, target_gone);
    /* Os arquivos abertos passam a avisar com o nome novo. */
    for (size_t i = 0; i < FILE_OBJECT_COUNT; ++i)
        if (files[i].used && files[i].watch_self == source_key && !strcmp(files[i].path, source.path)) {
            strcpy(files[i].path, target.path);
            files[i].watch_parent = parent_watch_key(&target);
        }
    if (source.kind == KIND_DIRECTORY) {
        for (size_t i = 0; i < FILE_OBJECT_COUNT; ++i)
            if (files[i].used) rename_prefix(files[i].path, source.path, target.path);
        for (size_t i = 0; i < MAIOS_TASK_LIMIT; ++i)
            if (working_directories[i][0]) rename_prefix(working_directories[i], source.path, target.path);
    }
    return result;
}

static int64_t linux_fs_readlink_unlocked(uint64_t dirfd, uint64_t user_path, uint64_t user_buffer, uint64_t count)
{
    char path[LINUX_PATH_MAX], target[LINUX_PATH_MAX];
    int copied = user_path_at(dirfd, user_path, path);
    if (copied) return copied;
    resolved_t at;
    copied = resolve(path, 0, &at);
    if (copied) return copied;
    if (!at.kind) return -LINUX_ENOENT;
    if (at.kind != KIND_SYMLINK) return -LINUX_EINVAL;
    int64_t length = link_target(&at, target, sizeof(target));
    if (length <= 0) return length < 0 ? length : -LINUX_EIO;
    if ((uint64_t)length > count) length = (int64_t)count;
    return memory_copy_to_user(user_buffer, target, (size_t)length) ? length : -LINUX_EFAULT;
}

static int64_t linux_fs_map_file_cow_unlocked(uint64_t fd, uint64_t file_offset, uint64_t user_address,
                              uint64_t length, int writable)
{
    linux_file_t *file = get_file(fd);
    if (file && file_refresh(file)) return -LINUX_EIO;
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
    if (file->proc) return -19; /* ENODEV */
    int refreshed = file_refresh(file);
    if (refreshed) return refreshed;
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

/* user_path 0: fchdir(dirfd). */
static int64_t linux_fs_chdir_unlocked(uint64_t dirfd, uint64_t user_path)
{
    unsigned int group = files_group();
    if (group >= MAIOS_TASK_LIMIT) return -LINUX_EIO;
    if (!user_path) {
        const linux_file_t *file = get_file(dirfd);
        if (!file) return -LINUX_EBADF;
        if (!file->directory) return -LINUX_ENOTDIR;
        strcpy(working_directories[group], file->path);
        return 0;
    }
    resolved_t at;
    int error = resolve_user((uint64_t)(int64_t)AT_FDCWD, user_path, 1, &at);
    if (error) return error;
    if (!at.kind) return -LINUX_ENOENT;
    if (at.kind != KIND_DIRECTORY) return -LINUX_ENOTDIR;
    strcpy(working_directories[group], at.path);
    return 0;
}

static int64_t linux_fs_getcwd_unlocked(uint64_t user_buffer, uint64_t size)
{
    char path[LINUX_PATH_MAX];
    if (!working_directory(path)) return -LINUX_EIO;
    size_t length = 0;
    while (path[length]) ++length;
    ++length;
    if (size < length) return -LINUX_ERANGE;
    /* Linux returns the length including the NUL. glibc keeps the result in an
     * int, so returning the buffer address made stack buffers (0x7fff...)
     * look like an error ("The working directory has disappeared" in nano). */
    return memory_copy_to_user(user_buffer, path, length) ? (int64_t)length : -LINUX_EFAULT;
}

/* ---- Para linux_proc.c: descritores e caminhos de outros processos ------- */

uint64_t linux_fs_cached_pages(void) { return cache_pages; }

int linux_fs_group_path(unsigned int group, int executable, char *path, size_t capacity)
{
    if (group >= MAIOS_TASK_LIMIT || capacity < LINUX_PATH_MAX) return 0;
    const char *source = executable ? executable_paths[group] : working_directories[group];
    if (!*source) return !executable && ext4_pwd(path, LINUX_PATH_MAX);
    strcpy(path, source);
    return 1;
}

int linux_fs_fd_path(unsigned int group, unsigned int fd, char *text, size_t capacity)
{
    if (group >= MAIOS_TASK_LIMIT || !capacity) return 0;
    const char *name = 0, *suffix = "";
    char console[16] = "/dev/console";
    if (is_console(group, fd)) {
        unsigned int number = linux_group_console(group) + 1u;
        if (number <= LINUX_CONSOLES) {
            char *end = console + sizeof("/dev/tty") - 1;
            memcpy(console, "/dev/tty", sizeof("/dev/tty"));
            if (number > 9) *end++ = (char)('0' + number / 10u);
            *end++ = (char)('0' + number % 10u);
            *end = 0;
        }
        name = console;
    }
    else if (is_devnull(group, fd)) name = "/dev/null";
    else if (fd < FD_LIMIT && entry_is_file(file_fds[group][fd])) {
        const linux_file_t *file = &files[file_fds[group][fd] - 1u];
        name = file->random_device ? file->inode == 0x7ffe0009u ? "/dev/urandom" : "/dev/random" :
               file->path[0] ? file->path : "anon_inode:[maios]"; /* /etc/hosts e /etc/resolv.conf gerados */
        if (file->unlinked || file->name_removed) suffix = " (deleted)";
    }
    if (!name) return 0;
    size_t used = 0;
    while (*name && used + 1 < capacity) text[used++] = *name++;
    while (*suffix && used + 1 < capacity) text[used++] = *suffix++;
    text[used] = 0;
    return 1;
}

/* ---- Entradas públicas: cada uma segura o fs lock (fslock.h) ---------- */

void linux_fs_process_start(unsigned int task, const char *path, const char *directory)
{
    unsigned int group = task_linux_files_group(task);
    if (group >= MAIOS_TASK_LIMIT) return;
    fs_lock_enter();
    set_executable_path(group, path);
    strcpy(working_directories[group], directory);
    file_masks[group] = DEFAULT_UMASK;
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
    return linux_fs_openat((uint64_t)(int64_t)AT_FDCWD, user_path, flags, mode);
}

int64_t linux_fs_openat(uint64_t dirfd, uint64_t user_path, uint64_t flags, uint64_t mode)
{
    fs_lock_enter();
    linux_object_stat_t fifo;
    int64_t result = linux_fs_openat_unlocked(dirfd, user_path, flags, mode, &fifo);
    fs_lock_leave();
    return result == OPEN_FIFO ? linux_socket_open_fifo(&fifo, flags) : result;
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
    if (result > 0) notify_file(get_file(fd), IN_ACCESS);
    fs_lock_leave();
    return result;
}

int64_t linux_fs_write(uint64_t fd, uint64_t user_buffer, uint64_t count, uint64_t offset, int positional)
{
    fs_lock_enter();
    int64_t result = linux_fs_write_unlocked(fd, user_buffer, count, offset, positional);
    if (result > 0) notify_file(get_file(fd), IN_MODIFY);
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
    if (result >= 0) notify_file(get_file(fd), IN_ACCESS);
    fs_lock_leave();
    return result;
}

int64_t linux_fs_stat_path(uint64_t dirfd, uint64_t user_path, int follow, uint64_t user_stat)
{
    fs_lock_enter();
    int64_t result = linux_fs_stat_path_unlocked(dirfd, user_path, follow, user_stat);
    fs_lock_leave();
    return result;
}

int64_t linux_fs_access(uint64_t dirfd, uint64_t user_path, uint64_t mode, int follow)
{
    fs_lock_enter();
    int64_t result = linux_fs_access_unlocked(dirfd, user_path, mode, follow);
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
    if (!result) notify_file(get_file(fd), IN_MODIFY);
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

int64_t linux_fs_unlink(uint64_t dirfd, uint64_t user_path, int directory)
{
    fs_lock_enter();
    int64_t result = linux_fs_unlink_unlocked(dirfd, user_path, directory);
    fs_lock_leave();
    return result;
}

int64_t linux_fs_mkdir(uint64_t dirfd, uint64_t user_path, uint64_t mode)
{
    fs_lock_enter();
    int64_t result = linux_fs_mkdir_unlocked(dirfd, user_path, mode);
    fs_lock_leave();
    return result;
}

int64_t linux_fs_mknod(uint64_t dirfd, uint64_t user_path, uint64_t mode)
{
    fs_lock_enter();
    int64_t result = linux_fs_mknod_unlocked(dirfd, user_path, mode);
    fs_lock_leave();
    return result;
}

int64_t linux_fs_watch_key(uint64_t user_path, int follow, int only_directory, uint64_t *key)
{
    fs_lock_enter();
    int64_t result = linux_fs_watch_key_unlocked(user_path, follow, only_directory, key);
    fs_lock_leave();
    return result;
}

int64_t linux_fs_symlink(uint64_t user_target, uint64_t dirfd, uint64_t user_path)
{
    fs_lock_enter();
    int64_t result = linux_fs_symlink_unlocked(user_target, dirfd, user_path);
    fs_lock_leave();
    return result;
}

int64_t linux_fs_rename(uint64_t old_dirfd, uint64_t old_path, uint64_t new_dirfd, uint64_t new_path, uint64_t flags)
{
    fs_lock_enter();
    int64_t result = linux_fs_rename_unlocked(old_dirfd, old_path, new_dirfd, new_path, flags);
    fs_lock_leave();
    return result;
}

int64_t linux_fs_readlink(uint64_t dirfd, uint64_t user_path, uint64_t user_buffer, uint64_t count)
{
    fs_lock_enter();
    int64_t result = linux_fs_readlink_unlocked(dirfd, user_path, user_buffer, count);
    fs_lock_leave();
    return result;
}

int64_t linux_fs_chdir(uint64_t dirfd, uint64_t user_path)
{
    fs_lock_enter();
    int64_t result = linux_fs_chdir_unlocked(dirfd, user_path);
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

int64_t linux_fs_link(uint64_t old_dirfd, uint64_t old_path, uint64_t new_dirfd, uint64_t new_path, int follow)
{
    fs_lock_enter();
    int64_t result = linux_fs_link_unlocked(old_dirfd, old_path, new_dirfd, new_path, follow);
    fs_lock_leave();
    return result;
}

int64_t linux_fs_set_attributes(uint64_t dirfd, uint64_t user_path, int follow, unsigned int which,
                                const ext4_info_t *info)
{
    fs_lock_enter();
    int64_t result = linux_fs_set_attributes_unlocked(dirfd, user_path, follow, which, info);
    fs_lock_leave();
    return result;
}

int64_t linux_fs_umask(uint64_t mask)
{
    unsigned int group = files_group();
    if (group >= MAIOS_TASK_LIMIT) return DEFAULT_UMASK;
    uint16_t previous = file_masks[group];
    file_masks[group] = mask & 0777u;
    return previous;
}

/* Leva o diretório do processo para o ext4, de onde o kernel vai lê-lo. */
void linux_fs_export_directory(void)
{
    char path[LINUX_PATH_MAX];
    fs_lock_enter();
    if (working_directory(path)) (void)ext4_chdir(path);
    fs_lock_leave();
}

void linux_fs_init(void)
{
    for (size_t i = 0; i < MAIOS_TASK_LIMIT; ++i) file_masks[i] = DEFAULT_UMASK;
    memory_set_reclaim(cache_reclaim);
    ext4_set_inode_changed(cache_invalidate);
}
