#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "ext4.h"
#include "ext4_inode.h"
#include "linux_tmpfs.h"
#include "memory.h"
#include "scheduler.h"

#define TMPFS_ENOENT 2
#define TMPFS_EIO 5
#define TMPFS_EEXIST 17
#define TMPFS_ENOTDIR 20
#define TMPFS_EISDIR 21
#define TMPFS_EINVAL 22
#define TMPFS_EFBIG 27
#define TMPFS_ENOSPC 28
#define TMPFS_EBUSY 16
#define TMPFS_ENAMETOOLONG 36
#define TMPFS_ENOTEMPTY 39
#define TMPFS_ELOOP 40

#define TMPFS_NODE_COUNT 8192u
#define TMPFS_ROOT 1u /* node handle of /tmp itself */
#define TMPFS_SLOTS_PER_INDEX 512u
#define TMPFS_INDEX_PAGES 64u
#define TMPFS_FILE_PAGES (TMPFS_INDEX_PAGES * TMPFS_SLOTS_PER_INDEX)
#define TMPFS_MAX_FILE_SIZE ((uint64_t)TMPFS_FILE_PAGES * 4096u) /* 128 MiB */
/* Leave most of the user page pool to programs: cap /tmp at 512 MiB. */
#define TMPFS_PAGE_LIMIT 131072u
#define TMPFS_INODE_BASE 0x40000000ull
#define TMPFS_SYMLINK_DEPTH 8

typedef struct {
    uint8_t used, directory, symlink, fifo, unlinked;
    uint32_t open_refs;
    uint32_t size;
    uint32_t uid, gid, atime, mtime, ctime;
    uint16_t mode; /* só os bits de permissão */
    uint64_t inode;
    /* Two-level page table: each index page holds 512 data page addresses. */
    uint64_t index_pages[TMPFS_INDEX_PAGES];
    char path[TMPFS_PATH_CAPACITY];
} tmpfs_node_t;

static tmpfs_node_t nodes[TMPFS_NODE_COUNT];
/* Hash do caminho de cada nó com nome (0: sem nome). A busca percorre só este
 * vetor, em vez dos nós inteiros. */
static uint32_t node_hashes[TMPFS_NODE_COUNT];
static uint32_t pages_in_use;
static uint64_t next_inode = TMPFS_INODE_BASE;
static int initialized;

static const char root_path[] = "/tmp";

static uint32_t path_hash(const char *path)
{
    uint32_t hash = 2166136261u;
    while (*path) hash = (hash ^ (uint8_t)*path++) * 16777619u;
    return hash ? hash : 1u;
}

static void set_path(tmpfs_node_t *node, const char *path)
{
    strcpy(node->path, path);
    node_hashes[node - nodes] = path_hash(path);
}

static void touch(tmpfs_node_t *node)
{
    node->mtime = node->ctime = ext4_time();
}

static void initialize(void)
{
    if (initialized) return;
    initialized = 1;
    tmpfs_node_t *root = &nodes[TMPFS_ROOT - 1u];
    root->used = root->directory = 1;
    root->inode = next_inode++;
    root->mode = 01777;
    root->atime = root->mtime = root->ctime = ext4_time();
    set_path(root, root_path);
}

void tmpfs_reset(void)
{
    scheduler_critical_enter();
    memset(nodes, 0, sizeof(nodes));
    memset(node_hashes, 0, sizeof(node_hashes));
    pages_in_use = 0;
    initialized = 0;
    scheduler_critical_leave();
}

static tmpfs_node_t *node_at(unsigned int handle)
{
    if (!handle || handle > TMPFS_NODE_COUNT || !nodes[handle - 1u].used) return 0;
    return &nodes[handle - 1u];
}

static int in_tmpfs(const char *path)
{
    return strncmp(path, root_path, sizeof(root_path) - 1) == 0 &&
           (path[sizeof(root_path) - 1] == 0 || path[sizeof(root_path) - 1] == '/');
}

int tmpfs_canonical(const char *path, char canonical[TMPFS_PATH_CAPACITY])
{
    char work[1024]; /* cwd (até 512) + caminho do usuário (até 512) */
    size_t length = 0;
    if (!path || !*path) return -TMPFS_ENOENT;
    if (path[0] != '/') {
        if (!ext4_pwd(work, 512)) return -TMPFS_EIO;
        length = strlen(work);
        work[length++] = '/';
    }
    size_t path_length = strlen(path);
    if (length + path_length + 1 > sizeof(work)) return -TMPFS_ENAMETOOLONG;
    memcpy(work + length, path, path_length + 1);

    /* Normalize: collapse "//", drop ".", resolve "..". */
    char result[sizeof(work)];
    size_t out = 0;
    int long_name = 0; /* só recusa se o caminho for do tmpfs */
    const char *cursor = work;
    while (*cursor) {
        while (*cursor == '/') ++cursor;
        const char *start = cursor;
        while (*cursor && *cursor != '/') ++cursor;
        size_t component = (size_t)(cursor - start);
        if (!component || (component == 1 && start[0] == '.')) continue;
        if (component == 2 && start[0] == '.' && start[1] == '.') {
            while (out && result[out - 1] != '/') --out;
            if (out) --out;
            continue;
        }
        if (component > TMPFS_NAME_MAX) long_name = 1;
        if (out + 1 + component >= sizeof(result)) return -TMPFS_ENAMETOOLONG;
        result[out++] = '/';
        memcpy(result + out, start, component);
        out += component;
    }
    if (!out) result[out++] = '/';
    result[out] = 0;
    if (!in_tmpfs(result)) return 0;
    if (long_name || out >= TMPFS_PATH_CAPACITY) return -TMPFS_ENAMETOOLONG;
    memcpy(canonical, result, out + 1);
    return 1;
}

static tmpfs_node_t *find_path(const char *canonical)
{
    uint32_t hash = path_hash(canonical);
    for (unsigned int i = 0; i < TMPFS_NODE_COUNT; ++i)
        if (node_hashes[i] == hash && strcmp(nodes[i].path, canonical) == 0)
            return &nodes[i];
    return 0;
}

static unsigned int handle_of(const tmpfs_node_t *node)
{
    return (unsigned int)(node - nodes) + 1u;
}

/* Splits "/tmp/a/b" into parent "/tmp/a"; fails for /tmp itself. */
static int parent_path(const char *canonical, char parent[TMPFS_PATH_CAPACITY])
{
    size_t length = strlen(canonical), slash = length;
    while (slash && canonical[slash - 1] != '/') --slash;
    if (slash <= 1) return 0;
    memmove(parent, canonical, slash - 1); /* callers may pass parent == canonical */
    parent[slash - 1] = 0;
    return in_tmpfs(parent);
}

static uint8_t *page_at(tmpfs_node_t *node, uint32_t index, int allocate)
{
    uint32_t outer = index / TMPFS_SLOTS_PER_INDEX, inner = index % TMPFS_SLOTS_PER_INDEX;
    if (outer >= TMPFS_INDEX_PAGES) return 0;
    if (!node->index_pages[outer]) {
        if (!allocate || pages_in_use + 2u > TMPFS_PAGE_LIMIT) return 0;
        uint64_t page = memory_alloc_page();
        if (!page) return 0;
        node->index_pages[outer] = page;
        ++pages_in_use;
    }
    uint64_t *table = (uint64_t *)(uintptr_t)node->index_pages[outer];
    if (!table[inner]) {
        if (!allocate || pages_in_use + 1u > TMPFS_PAGE_LIMIT) return 0;
        uint64_t page = memory_alloc_page(); /* zero-filled */
        if (!page) return 0;
        table[inner] = page;
        ++pages_in_use;
    }
    return (uint8_t *)(uintptr_t)table[inner];
}

/* Frees data pages from `first_page` onward. */
static void release_pages_from(tmpfs_node_t *node, uint32_t first_page)
{
    for (uint32_t outer = 0; outer < TMPFS_INDEX_PAGES; ++outer) {
        if (!node->index_pages[outer]) continue;
        uint64_t *table = (uint64_t *)(uintptr_t)node->index_pages[outer];
        int keep_table = 0;
        for (uint32_t inner = 0; inner < TMPFS_SLOTS_PER_INDEX; ++inner) {
            uint32_t index = outer * TMPFS_SLOTS_PER_INDEX + inner;
            if (!table[inner]) continue;
            if (index < first_page) { keep_table = 1; continue; }
            memory_free_page(table[inner]);
            table[inner] = 0;
            --pages_in_use;
        }
        if (!keep_table) {
            memory_free_page(node->index_pages[outer]);
            node->index_pages[outer] = 0;
            --pages_in_use;
        }
    }
}

static void destroy(tmpfs_node_t *node)
{
    release_pages_from(node, 0);
    node_hashes[node - nodes] = 0;
    memset(node, 0, sizeof(*node));
}

static void store_bytes(tmpfs_node_t *node, uint32_t offset, const uint8_t *data,
                        size_t size, size_t *stored)
{
    *stored = 0;
    while (*stored < size) {
        uint32_t position = offset + (uint32_t)*stored;
        uint8_t *page = page_at(node, position / 4096u, 1);
        if (!page) return;
        size_t page_offset = position & 4095u, count = 4096u - page_offset;
        if (count > size - *stored) count = size - *stored;
        memcpy(page + page_offset, data + *stored, count);
        *stored += count;
    }
}

static void load_bytes(tmpfs_node_t *node, uint32_t offset, uint8_t *data, size_t size)
{
    size_t done = 0;
    while (done < size) {
        uint32_t position = offset + (uint32_t)done;
        const uint8_t *page = page_at(node, position / 4096u, 0);
        size_t page_offset = position & 4095u, count = 4096u - page_offset;
        if (count > size - done) count = size - done;
        if (page) memcpy(data + done, page + page_offset, count);
        else memset(data + done, 0, count); /* sparse hole */
        done += count;
    }
}

/* Resolves a canonical path, following symlinks on the final component. */
static int64_t lookup_locked(const char *canonical, int follow)
{
    char current[TMPFS_PATH_CAPACITY];
    strcpy(current, canonical);
    for (int depth = 0; depth <= TMPFS_SYMLINK_DEPTH; ++depth) {
        tmpfs_node_t *node = find_path(current);
        if (!node) {
            /* Report ENOTDIR when an ancestor exists but is a regular file. */
            char parent[TMPFS_PATH_CAPACITY];
            strcpy(parent, current);
            while (parent_path(parent, parent)) {
                tmpfs_node_t *ancestor = find_path(parent);
                if (ancestor) return ancestor->directory ? -TMPFS_ENOENT : -TMPFS_ENOTDIR;
            }
            return -TMPFS_ENOENT;
        }
        if (!node->symlink || !follow) return handle_of(node);
        char target[TMPFS_PATH_CAPACITY + 64];
        uint32_t length = node->size < TMPFS_PATH_CAPACITY - 1 ? node->size : TMPFS_PATH_CAPACITY - 1;
        load_bytes(node, 0, (uint8_t *)target, length);
        target[length] = 0;
        char joined[2 * TMPFS_PATH_CAPACITY + 2];
        if (target[0] == '/') {
            strcpy(joined, target);
        } else {
            char parent[TMPFS_PATH_CAPACITY];
            if (!parent_path(current, parent)) return -TMPFS_ENOENT;
            size_t parent_length = strlen(parent);
            memcpy(joined, parent, parent_length);
            joined[parent_length] = '/';
            strcpy(joined + parent_length + 1, target);
        }
        int inside = tmpfs_canonical(joined, current);
        /* Links that leave /tmp (e.g. Firefox's "lock" -> "ip:+pid") dangle. */
        if (inside <= 0) return inside < 0 ? inside : -TMPFS_ENOENT;
    }
    return -TMPFS_ELOOP;
}

int64_t tmpfs_lookup(const char *canonical, int follow_symlinks)
{
    scheduler_critical_enter();
    initialize();
    int64_t result = lookup_locked(canonical, follow_symlinks);
    scheduler_critical_leave();
    return result;
}

int64_t tmpfs_create(const char *canonical, int directory, const char *symlink_target, uint16_t mode)
{
    scheduler_critical_enter();
    initialize();
    int64_t result;
    char parent[TMPFS_PATH_CAPACITY];
    tmpfs_node_t *parent_node;
    if (find_path(canonical)) { result = -TMPFS_EEXIST; goto done; }
    if (!parent_path(canonical, parent)) { result = -TMPFS_EEXIST; goto done; }
    parent_node = find_path(parent);
    if (!parent_node) { result = lookup_locked(parent, 0) == -TMPFS_ENOTDIR ? -TMPFS_ENOTDIR : -TMPFS_ENOENT; goto done; }
    if (!parent_node->directory) { result = -TMPFS_ENOTDIR; goto done; }
    result = -TMPFS_ENOSPC;
    for (unsigned int i = 0; i < TMPFS_NODE_COUNT; ++i) {
        tmpfs_node_t *node = &nodes[i];
        if (node->used) continue;
        memset(node, 0, sizeof(*node));
        node->used = 1;
        node->directory = directory != 0;
        node->fifo = (mode & 0170000) == 0010000;
        node->inode = next_inode++;
        node->mode = symlink_target ? 0777 : mode & 07777;
        node->atime = node->mtime = node->ctime = ext4_time();
        set_path(node, canonical);
        if (symlink_target) {
            size_t stored, length = strlen(symlink_target);
            node->symlink = 1;
            store_bytes(node, 0, (const uint8_t *)symlink_target, length, &stored);
            if (stored != length) { destroy(node); break; }
            node->size = (uint32_t)length;
        }
        touch(parent_node);
        result = handle_of(node);
        break;
    }
done:
    scheduler_critical_leave();
    return result;
}

static int has_children(const tmpfs_node_t *directory)
{
    size_t length = strlen(directory->path);
    for (unsigned int i = 0; i < TMPFS_NODE_COUNT; ++i) {
        const tmpfs_node_t *node = &nodes[i];
        if (node->used && !node->unlinked && node != directory &&
            strncmp(node->path, directory->path, length) == 0 && node->path[length] == '/')
            return 1;
    }
    return 0;
}

static void drop_name(tmpfs_node_t *node)
{
    char parent[TMPFS_PATH_CAPACITY];
    tmpfs_node_t *parent_node = parent_path(node->path, parent) ? find_path(parent) : 0;
    if (parent_node) touch(parent_node);
    if (node->open_refs) {
        node->unlinked = 1;
        node_hashes[node - nodes] = 0;
        node->path[0] = 0;
    } else {
        destroy(node);
    }
}

int64_t tmpfs_unlink(const char *canonical, int directory)
{
    scheduler_critical_enter();
    initialize();
    int64_t result = 0;
    tmpfs_node_t *node = find_path(canonical);
    if (!node) result = lookup_locked(canonical, 0);
    else if (handle_of(node) == TMPFS_ROOT) result = -TMPFS_EBUSY;
    else if (directory && !node->directory) result = -TMPFS_ENOTDIR;
    else if (!directory && node->directory) result = -TMPFS_EISDIR;
    else if (directory && has_children(node)) result = -TMPFS_ENOTEMPTY;
    else drop_name(node);
    if (result > 0) result = -TMPFS_ENOENT;
    scheduler_critical_leave();
    return result;
}

int64_t tmpfs_rename(const char *old_canonical, const char *new_canonical)
{
    scheduler_critical_enter();
    initialize();
    int64_t result = 0;
    char parent[TMPFS_PATH_CAPACITY];
    size_t old_length = strlen(old_canonical), new_length = strlen(new_canonical);
    tmpfs_node_t *source = find_path(old_canonical), *target = find_path(new_canonical);
    tmpfs_node_t *new_parent;
    if (!source) { result = -TMPFS_ENOENT; goto done; }
    if (handle_of(source) == TMPFS_ROOT) { result = -TMPFS_EBUSY; goto done; }
    if (source == target) goto done;
    if (!parent_path(new_canonical, parent)) { result = -TMPFS_EBUSY; goto done; }
    new_parent = find_path(parent);
    if (!new_parent) { result = -TMPFS_ENOENT; goto done; }
    if (!new_parent->directory) { result = -TMPFS_ENOTDIR; goto done; }
    /* A directory cannot move inside itself. */
    if (source->directory && strncmp(new_canonical, old_canonical, old_length) == 0 &&
        new_canonical[old_length] == '/') { result = -TMPFS_EINVAL; goto done; }
    if (target) {
        if (source->directory && !target->directory) { result = -TMPFS_ENOTDIR; goto done; }
        if (!source->directory && target->directory) { result = -TMPFS_EISDIR; goto done; }
        if (target->directory && has_children(target)) { result = -TMPFS_ENOTEMPTY; goto done; }
    }
    if (source->directory) {
        /* Check every descendant still fits before rewriting any path. */
        for (unsigned int i = 0; i < TMPFS_NODE_COUNT; ++i) {
            tmpfs_node_t *node = &nodes[i];
            if (node->used && !node->unlinked &&
                strncmp(node->path, old_canonical, old_length) == 0 && node->path[old_length] == '/' &&
                strlen(node->path) - old_length + new_length >= TMPFS_PATH_CAPACITY) {
                result = -TMPFS_ENAMETOOLONG;
                goto done;
            }
        }
        for (unsigned int i = 0; i < TMPFS_NODE_COUNT; ++i) {
            tmpfs_node_t *node = &nodes[i];
            if (!node->used || node->unlinked ||
                strncmp(node->path, old_canonical, old_length) != 0 || node->path[old_length] != '/')
                continue;
            char renamed[TMPFS_PATH_CAPACITY];
            memcpy(renamed, new_canonical, new_length);
            strcpy(renamed + new_length, node->path + old_length);
            set_path(node, renamed);
        }
    }
    if (target) drop_name(target);
    if (parent_path(old_canonical, parent) && find_path(parent)) touch(find_path(parent));
    touch(new_parent);
    source->ctime = ext4_time();
    set_path(source, new_canonical);
done:
    scheduler_critical_leave();
    return result;
}

int64_t tmpfs_readlink(const char *canonical, char *buffer, size_t capacity)
{
    scheduler_critical_enter();
    initialize();
    int64_t result;
    tmpfs_node_t *node = find_path(canonical);
    if (!node) result = -TMPFS_ENOENT;
    else if (!node->symlink) result = -TMPFS_EINVAL;
    else {
        size_t length = node->size < capacity ? node->size : capacity;
        load_bytes(node, 0, (uint8_t *)buffer, length);
        result = (int64_t)length;
    }
    scheduler_critical_leave();
    return result;
}

int tmpfs_is_directory(unsigned int handle)
{
    tmpfs_node_t *node = node_at(handle);
    return node && node->directory;
}

void tmpfs_space(uint64_t *pages, uint64_t *free_pages, uint64_t *node_total, uint64_t *free_nodes)
{
    uint64_t used_nodes = 0;
    for (unsigned int i = 0; i < TMPFS_NODE_COUNT; ++i) used_nodes += nodes[i].used;
    *pages = TMPFS_PAGE_LIMIT;
    *free_pages = pages_in_use < TMPFS_PAGE_LIMIT ? TMPFS_PAGE_LIMIT - pages_in_use : 0;
    *node_total = TMPFS_NODE_COUNT;
    *free_nodes = TMPFS_NODE_COUNT - used_nodes;
}

uint32_t tmpfs_size(unsigned int handle)
{
    tmpfs_node_t *node = node_at(handle);
    return node ? node->size : 0;
}

uint64_t tmpfs_inode(unsigned int handle)
{
    tmpfs_node_t *node = node_at(handle);
    return node ? node->inode : 0;
}

void tmpfs_ref(unsigned int handle)
{
    scheduler_critical_enter();
    tmpfs_node_t *node = node_at(handle);
    if (node) ++node->open_refs;
    scheduler_critical_leave();
}

void tmpfs_unref(unsigned int handle)
{
    scheduler_critical_enter();
    tmpfs_node_t *node = node_at(handle);
    if (node && node->open_refs && --node->open_refs == 0 && node->unlinked) destroy(node);
    scheduler_critical_leave();
}

void tmpfs_load(unsigned int handle, uint32_t offset, uint8_t *data, size_t size)
{
    scheduler_critical_enter();
    tmpfs_node_t *node = node_at(handle);
    if (node) load_bytes(node, offset, data, size);
    else memset(data, 0, size);
    scheduler_critical_leave();
}

int64_t tmpfs_store(unsigned int handle, uint32_t offset, const uint8_t *data, size_t size)
{
    scheduler_critical_enter();
    int64_t result;
    tmpfs_node_t *node = node_at(handle);
    if (!node || node->directory) result = -TMPFS_EISDIR;
    else if ((uint64_t)offset + size > TMPFS_MAX_FILE_SIZE) result = -TMPFS_EFBIG;
    else {
        size_t stored;
        store_bytes(node, offset, data, size, &stored);
        if (stored) touch(node);
        if (stored && offset + stored > node->size) node->size = offset + (uint32_t)stored;
        result = stored ? (int64_t)stored : -TMPFS_ENOSPC;
    }
    scheduler_critical_leave();
    return result;
}

int64_t tmpfs_truncate(unsigned int handle, uint32_t size)
{
    scheduler_critical_enter();
    int64_t result = 0;
    tmpfs_node_t *node = node_at(handle);
    if (!node || node->directory) result = -TMPFS_EISDIR;
    else if (size > TMPFS_MAX_FILE_SIZE) result = -TMPFS_EFBIG;
    else {
        if (size < node->size) {
            release_pages_from(node, (size + 4095u) / 4096u);
            /* Zero the tail of the last page so a later extension reads zeros. */
            uint8_t *page = (size & 4095u) ? page_at(node, size / 4096u, 0) : 0;
            if (page) memset(page + (size & 4095u), 0, 4096u - (size & 4095u));
        }
        touch(node);
        node->size = size; /* growth leaves a sparse hole that reads as zeros */
    }
    scheduler_critical_leave();
    return result;
}

int tmpfs_child(unsigned int directory, uint32_t *position, char name[TMPFS_NAME_MAX + 1], int *kind)
{
    scheduler_critical_enter();
    int found = 0;
    tmpfs_node_t *parent = node_at(directory);
    if (parent && parent->directory && !parent->unlinked) {
        size_t length = strlen(parent->path);
        while (*position < TMPFS_NODE_COUNT + 2u && !found) {
            uint32_t at = (*position)++;
            if (at < 2) { /* "." e ".." */
                strcpy(name, at ? ".." : ".");
                *kind = 1;
                found = 1;
                continue;
            }
            tmpfs_node_t *node = &nodes[at - 2u];
            if (!node_hashes[at - 2u] || node == parent ||
                strncmp(node->path, parent->path, length) != 0 || node->path[length] != '/' ||
                strchr(node->path + length + 1, '/'))
                continue;
            strcpy(name, node->path + length + 1);
            *kind = node->directory ? 1 : node->symlink ? 2 : node->fifo ? 3 : 0;
            found = 1;
        }
    }
    scheduler_critical_leave();
    return found;
}

int tmpfs_info(unsigned int handle, tmpfs_info_t *info)
{
    scheduler_critical_enter();
    const tmpfs_node_t *node = node_at(handle);
    if (node) {
        *info = (tmpfs_info_t){
            .inode = node->inode, .size = node->size, .uid = node->uid, .gid = node->gid,
            .atime = node->atime, .mtime = node->mtime, .ctime = node->ctime,
            .mode = (uint16_t)((node->directory ? 0040000 : node->symlink ? 0120000 :
                               node->fifo ? 0010000 : 0100000) | node->mode),
            .links = node->unlinked ? 0 : node->directory ? 2 : 1 };
    }
    scheduler_critical_leave();
    return node != 0;
}

int tmpfs_set(unsigned int handle, unsigned int which, const tmpfs_info_t *info)
{
    scheduler_critical_enter();
    tmpfs_node_t *node = node_at(handle);
    if (node) {
        if (which & EXT4_SET_MODE) node->mode = info->mode & 07777;
        if (which & EXT4_SET_UID) node->uid = info->uid;
        if (which & EXT4_SET_GID) node->gid = info->gid;
        if (which & EXT4_SET_ATIME) node->atime = info->atime;
        if (which & EXT4_SET_MTIME) node->mtime = info->mtime;
        node->ctime = ext4_time();
    }
    scheduler_critical_leave();
    return node != 0;
}
