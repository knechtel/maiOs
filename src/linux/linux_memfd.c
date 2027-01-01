#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "linux_memfd.h"
#include "linux_compat.h"
#include "memory.h"
#include "scheduler.h"

#define MEMFD_FIRST 152u
#define MEMFD_COUNT 128u
#define MEMFD_ALIAS_FIRST (MEMFD_FIRST + MEMFD_COUNT)
#define MEMFD_ALIAS_COUNT 128u
#define MEMFD_FD_LIMIT (MEMFD_ALIAS_FIRST + MEMFD_ALIAS_COUNT)
#define MEMFD_RIGHT_READONLY 0x100u
#define MEMFD_MAX_PAGES 8192u
#define MEMFD_MAX_SIZE ((uint64_t)MEMFD_MAX_PAGES * 4096u)
#define MEMFD_CLOEXEC 1u
#define MEMFD_ALLOW_SEALING 2u
#define MEMFD_NOEXEC_SEAL 8u
#define MEMFD_SEAL_SEAL 1u
#define MEMFD_SEAL_SHRINK 2u
#define MEMFD_SEAL_GROW 4u
#define MEMFD_SEAL_FUTURE_WRITE 16u
#define MEMFD_SEAL_EXEC 32u

typedef struct {
    uint64_t device, inode, links;
    uint32_t mode, uid, gid, pad;
    uint64_t rdev, size, block_size, blocks;
    int64_t atime, atime_ns, mtime, mtime_ns, ctime, ctime_ns, reserved[3];
} linux_memfd_stat_t;

typedef struct {
    uint64_t pages[MEMFD_MAX_PAGES];
    uint64_t size, position;
    uint32_t page_count, references;
    uint8_t used, seals;
} linux_memfd_t;

static linux_memfd_t memfds[MEMFD_COUNT];
/* Each entry keeps the object number and the descriptor's access mode. */
static uint16_t memfd_fds[MAIOS_TASK_LIMIT][MEMFD_FD_LIMIT];

static uint16_t *memfd_table(void)
{
    unsigned int group = task_linux_files_group(task_current_id());
    return group < MAIOS_TASK_LIMIT ? memfd_fds[group] : NULL;
}

static unsigned int memfd_object(uint16_t entry)
{
    return (entry & 0xffu) - 1u;
}

static uint16_t memfd_entry(uint64_t fd)
{
    uint16_t *table = memfd_table();
    return table && fd < MEMFD_FD_LIMIT ? table[fd] : 0;
}

static int memfd_is_readonly(uint64_t fd)
{
    return (memfd_entry(fd) & MEMFD_RIGHT_READONLY) != 0;
}

static int memfd_index(uint64_t fd)
{
    uint16_t entry = memfd_entry(fd);
    return entry ? (int)memfd_object(entry) : -1;
}

int linux_memfd_fd_valid(uint64_t fd)
{
    return memfd_index(fd) >= 0;
}

int linux_memfd_fd_used(unsigned int group, unsigned int fd)
{
    return group < MAIOS_TASK_LIMIT && fd < MEMFD_FD_LIMIT && memfd_fds[group][fd];
}

void linux_memfd_process_reset(void)
{
    memset(memfd_fds, 0, sizeof(memfd_fds));
    for (unsigned int i = 0; i < MEMFD_COUNT; ++i) {
        linux_memfd_t *file = &memfds[i];
        for (uint32_t page = 0; page < file->page_count; ++page) {
            memory_reset_shared_page_mappings(file->pages[page]);
            memory_free_page(file->pages[page]);
        }
        *file = (linux_memfd_t){0};
    }
}

void linux_memfd_process_fork(unsigned int parent, unsigned int child)
{
    unsigned int source = task_linux_files_group(parent);
    unsigned int target = task_linux_files_group(child);
    if (source >= MAIOS_TASK_LIMIT || target >= MAIOS_TASK_LIMIT || source == target) return;
    for (unsigned int fd = 0; fd < MEMFD_FD_LIMIT; ++fd) {
        uint16_t entry = memfd_fds[source][fd];
        memfd_fds[target][fd] = entry;
        if (entry) ++memfds[memfd_object(entry)].references;
    }
}

void linux_memfd_release_right(uint64_t entry)
{
    if (entry) --memfds[memfd_object((uint16_t)entry)].references;
}

void linux_memfd_process_exit(unsigned int group, int last_group_reference)
{
    if (group >= MAIOS_TASK_LIMIT || !last_group_reference) return;
    for (unsigned int fd = 0; fd < MEMFD_FD_LIMIT; ++fd) {
        linux_memfd_release_right(memfd_fds[group][fd]);
        memfd_fds[group][fd] = 0;
    }
}

static int reclaim_memfd(linux_memfd_t *file)
{
    if (file->references) return 0;
    for (uint32_t page = 0; page < file->page_count; ++page)
        if (memory_shared_page_mappings(file->pages[page])) return 0;
    for (uint32_t page = 0; page < file->page_count; ++page) memory_free_page(file->pages[page]);
    *file = (linux_memfd_t){0};
    return 1;
}

int64_t linux_memfd_create(uint64_t user_name, uint64_t flags)
{
    if (flags & ~(uint64_t)(MEMFD_CLOEXEC | MEMFD_ALLOW_SEALING | MEMFD_NOEXEC_SEAL))
        return -22;
    char name[128];
    size_t length = 0;
    for (; length < sizeof(name); ++length) {
        if (!memory_copy_from_user(&name[length], user_name + length, 1)) return -14;
        if (!name[length]) break;
    }
    if (length == sizeof(name)) return -22;
    uint16_t *table = memfd_table();
    if (!table) return -9;
    unsigned int fd = MEMFD_FIRST;
    while (fd < MEMFD_ALIAS_FIRST && table[fd]) ++fd;
    static unsigned int fd_reported, object_reported;
    if (fd == MEMFD_ALIAS_FIRST) {
        linux_report_limit("descritores memfd do processo (MEMFD_COUNT)", &fd_reported);
        return -24;
    }
    for (unsigned int i = 0; i < MEMFD_COUNT; ++i) {
        if (memfds[i].used && !reclaim_memfd(&memfds[i])) continue;
        memfds[i].used = 1;
        table[fd] = (uint16_t)(i + 1u);
        memfds[i].references = 1;
        if (flags & MEMFD_NOEXEC_SEAL) memfds[i].seals = MEMFD_SEAL_EXEC;
        else memfds[i].seals = flags & MEMFD_ALLOW_SEALING ? 0 : MEMFD_SEAL_SEAL;
        return fd;
    }
    linux_report_limit("objetos memfd (MEMFD_COUNT)", &object_reported);
    return -24;
}

int64_t linux_memfd_seals(uint64_t fd, uint64_t seals, int add)
{
    int index = memfd_index(fd);
    if (index < 0) return -9;
    linux_memfd_t *file = &memfds[index];
    if (!add) return file->seals;
    if (memfd_is_readonly(fd)) return -1;
    if (file->seals & MEMFD_SEAL_SEAL) return -1;
    if (seals & ~(uint64_t)(MEMFD_SEAL_SEAL | MEMFD_SEAL_SHRINK |
                            MEMFD_SEAL_GROW | MEMFD_SEAL_FUTURE_WRITE)) return -22;
    file->seals |= (uint8_t)seals;
    return 0;
}

int64_t linux_memfd_close(uint64_t fd)
{
    uint16_t entry = memfd_entry(fd);
    if (!entry) return -9;
    memfd_table()[fd] = 0;
    linux_memfd_release_right(entry);
    return 0;
}

static int64_t install_memfd(uint16_t entry, uint64_t minimum)
{
    uint16_t *table = memfd_table();
    if (!table) return -9;
    uint64_t candidate = minimum < MEMFD_ALIAS_FIRST ? MEMFD_ALIAS_FIRST : minimum;
    for (; candidate < MEMFD_FD_LIMIT; ++candidate) {
        if (table[candidate]) continue;
        table[candidate] = entry;
        ++memfds[memfd_object(entry)].references;
        return (int64_t)candidate;
    }
    return -24;
}

int64_t linux_memfd_dup_min(uint64_t fd, uint64_t minimum)
{
    uint16_t entry = memfd_entry(fd);
    return entry ? install_memfd(entry, minimum) : -9;
}

int linux_memfd_dup_target_valid(uint64_t target)
{
    return target < 128u || (target >= MEMFD_FIRST && target < MEMFD_FD_LIMIT);
}

int64_t linux_memfd_dup_to(uint64_t fd, uint64_t target)
{
    uint16_t entry = memfd_entry(fd);
    if (!entry || !linux_memfd_dup_target_valid(target)) return -9;
    if (target == fd) return (int64_t)target;
    uint16_t *table = memfd_table();
    linux_memfd_release_right(table[target]);
    table[target] = entry;
    ++memfds[memfd_object(entry)].references;
    return (int64_t)target;
}

int64_t linux_memfd_retain_right(uint64_t fd)
{
    uint16_t entry = memfd_entry(fd);
    if (!entry) return -9;
    ++memfds[memfd_object(entry)].references;
    return entry;
}

int64_t linux_memfd_receive_right(uint64_t entry)
{
    return install_memfd((uint16_t)entry, 0);
}

int64_t linux_memfd_reopen(const char *path, uint64_t flags)
{
    const char prefix[] = "/proc/self/fd/";
    if (strncmp(path, prefix, sizeof(prefix) - 1)) return -38;
    const char *name = path + sizeof(prefix) - 1;
    if (!*name) return -38; /* o próprio diretório */
    uint64_t fd = 0;
    for (; *name; ++name) {
        if (*name < '0' || *name > '9' || fd >= MEMFD_ALIAS_FIRST + MEMFD_ALIAS_COUNT)
            return -2;
        fd = fd * 10u + (unsigned int)(*name - '0');
    }
    if (!linux_memfd_fd_valid(fd)) return -2;
    if (flags & 0x10000u) return -20; /* O_DIRECTORY */
    if (flags & (3u | 0x40u | 0x200u)) return -13;
    int64_t reopened = linux_memfd_dup_min(fd, 0);
    if (reopened >= 0) memfd_table()[reopened] |= MEMFD_RIGHT_READONLY;
    return reopened;
}

int linux_memfd_getfl(uint64_t fd)
{
    return memfd_is_readonly(fd) ? 0 : 2;
}

int64_t linux_memfd_ftruncate(uint64_t fd, int64_t length)
{
    int index = memfd_index(fd);
    if (index < 0) return -9;
    if (memfd_is_readonly(fd)) return -22;
    static unsigned int size_reported;
    if ((uint64_t)length > MEMFD_MAX_SIZE && length >= 0)
        linux_report_limit("tamanho de memfd (MEMFD_MAX_PAGES)", &size_reported);
    if (length < 0 || (uint64_t)length > MEMFD_MAX_SIZE) return -22;
    linux_memfd_t *file = &memfds[index];
    if (((uint64_t)length < file->size && (file->seals & MEMFD_SEAL_SHRINK)) ||
        ((uint64_t)length > file->size && (file->seals & MEMFD_SEAL_GROW))) return -1;
    uint32_t required = ((uint64_t)length + 4095u) / 4096u;
    if (required > file->page_count) {
        uint32_t prior = file->page_count;
        while (file->page_count < required) {
            uint64_t page = memory_alloc_page();
            if (!page) {
                while (file->page_count > prior)
                    memory_free_page(file->pages[--file->page_count]);
                return -12;
            }
            file->pages[file->page_count++] = page;
        }
    }
    file->size = (uint64_t)length;
    return 0;
}

int64_t linux_memfd_fstat(uint64_t fd, uint64_t user_stat)
{
    int index = memfd_index(fd);
    if (index < 0) return -9;
    linux_memfd_t *file = &memfds[index];
    linux_memfd_stat_t stat = {0};
    stat.device = 1; stat.inode = fd; stat.links = 1; stat.mode = 0100600;
    stat.size = file->size; stat.block_size = 4096; stat.blocks = (file->size + 511u) / 512u;
    return memory_copy_to_user(user_stat, &stat, sizeof(stat)) ? 0 : -14;
}

int64_t linux_memfd_fallocate(uint64_t fd, uint64_t offset, uint64_t length)
{
    int index = memfd_index(fd);
    if (index < 0) return -9;
    if (!length) return -22;
    if (offset > MEMFD_MAX_SIZE || length > MEMFD_MAX_SIZE - offset) return -27;
    uint64_t end = offset + length;
    if (end <= memfds[index].size) return 0;
    return linux_memfd_ftruncate(fd, (int64_t)end);
}

int64_t linux_memfd_read(uint64_t fd, uint64_t buffer, uint64_t count,
                         uint64_t offset, int positional)
{
    int index = memfd_index(fd);
    if (index < 0) return -9;
    linux_memfd_t *file = &memfds[index];
    uint64_t pos = positional ? offset : file->position;
    if (pos >= file->size || !count) return 0;
    uint64_t length = file->size - pos;
    if (length > count) length = count;
    uint8_t chunk[256];
    uint64_t done = 0;
    while (done < length) {
        uint64_t at = pos + done;
        size_t amount = (size_t)(length - done);
        if (amount > sizeof(chunk)) amount = sizeof(chunk);
        size_t copied = 0;
        while (copied < amount) {
            uint64_t page = file->pages[(at + copied) / 4096u];
            size_t in_page = (size_t)((at + copied) & 4095u);
            size_t part = 4096u - in_page;
            if (part > amount - copied) part = amount - copied;
            const uint8_t *source = (const uint8_t *)(uintptr_t)page + in_page;
            for (size_t i = 0; i < part; ++i) chunk[copied + i] = source[i];
            copied += part;
        }
        if (!memory_copy_to_user(buffer + done, chunk, amount)) return done ? (int64_t)done : -14;
        done += amount;
    }
    if (!positional) file->position += done;
    return (int64_t)done;
}

int64_t linux_memfd_write(uint64_t fd, uint64_t buffer, uint64_t count,
                          uint64_t offset, int positional)
{
    int index = memfd_index(fd);
    if (index < 0) return -9;
    if (memfd_is_readonly(fd)) return -9;
    linux_memfd_t *file = &memfds[index];
    if (count && (file->seals & MEMFD_SEAL_FUTURE_WRITE)) return -1;
    uint64_t pos = positional ? offset : file->position;
    if (pos >= file->size) return count ? -28 : 0;
    if (count > file->size - pos) count = file->size - pos;
    uint8_t chunk[256];
    uint64_t done = 0;
    while (done < count) {
        size_t amount = (size_t)(count - done);
        if (amount > sizeof(chunk)) amount = sizeof(chunk);
        if (!memory_copy_from_user(chunk, buffer + done, amount)) return done ? (int64_t)done : -14;
        size_t copied = 0;
        while (copied < amount) {
            uint64_t at = pos + done + copied;
            uint8_t *destination = (uint8_t *)(uintptr_t)file->pages[at / 4096u] + (at & 4095u);
            size_t part = 4096u - (size_t)(at & 4095u);
            if (part > amount - copied) part = amount - copied;
            for (size_t i = 0; i < part; ++i) destination[i] = chunk[copied + i];
            copied += part;
        }
        done += amount;
    }
    if (!positional) file->position += done;
    return (int64_t)done;
}

static int64_t map_shared(linux_memfd_t *file, uint64_t offset, uint64_t address,
                          uint64_t length, int writable)
{
    uint64_t mapped_size = (file->size + 4095u) & ~4095ull;
    if ((offset & 4095u) || !length || offset > mapped_size || length > mapped_size - offset)
        return -22;
    uint64_t end = address + length;
    if (end < address) return -22;
    for (uint64_t pos = 0; pos < length; pos += 4096u) {
        uint64_t page = file->pages[(offset + pos) / 4096u];
        if (!memory_map_user_page_shared(address + pos, page, writable)) {
            if (pos) memory_unmap_user(address, pos);
            return -12;
        }
    }
    return 0;
}

int64_t linux_memfd_copy_mapping(uint64_t fd, uint64_t offset,
                                uint64_t address, uint64_t length)
{
    int index = memfd_index(fd);
    if (index < 0) return -9;
    if (offset & 4095u) return -22;
    linux_memfd_t *file = &memfds[index];
    uint64_t remaining = offset < file->size ? file->size - offset : 0;
    if (length > remaining) length = remaining;
    for (uint64_t pos = 0; pos < length; pos += 4096u) {
        const void *page = (const void *)(uintptr_t)file->pages[(offset + pos) / 4096u];
        size_t count = length - pos < 4096u ? (size_t)(length - pos) : 4096u;
        if (!memory_load_to_user(address + pos, page, count)) return -14;
    }
    return 0;
}

int64_t linux_memfd_map_shared(uint64_t fd, uint64_t offset,
                               uint64_t address, uint64_t length, int writable)
{
    int index = memfd_index(fd);
    if (index < 0) return -9;
    if (writable && memfd_is_readonly(fd)) return -13;
    if (writable && (memfds[index].seals & MEMFD_SEAL_FUTURE_WRITE)) return -1;
    return map_shared(&memfds[index], offset, address, length, writable);
}

int linux_memfd_may_protect_writable(uint64_t address, size_t length)
{
    for (size_t pos = 0; pos < length; pos += 4096u) {
        int writable;
        uint64_t physical = memory_user_shared_page(address + pos, &writable);
        if (!physical || writable) continue;
        for (unsigned int i = 0; i < MEMFD_COUNT; ++i) {
            const linux_memfd_t *file = &memfds[i];
            if (!(file->seals & MEMFD_SEAL_FUTURE_WRITE)) continue;
            for (uint32_t j = 0; j < file->page_count; ++j)
                if (file->pages[j] == physical) return 0;
        }
    }
    return 1;
}

int64_t linux_memfd_remap_shared(uint64_t address, uint64_t old_size,
                                uint64_t new_size, uint64_t flags, uint64_t hint)
{
    const uint64_t ceiling = MAIOS_USER_LIMIT - 16u * 1024u * 1024u;
    if ((address & 4095u) || address < MAIOS_USER_BASE || address >= ceiling ||
        !old_size || !new_size || old_size > MEMFD_MAX_SIZE ||
        new_size > MEMFD_MAX_SIZE || (flags & ~1ull)) return -22;
    uint64_t old_length = (old_size + 4095u) & ~4095ull;
    uint64_t new_length = (new_size + 4095u) & ~4095ull;
    if (old_length > ceiling - address) return -14;

    int writable;
    uint64_t physical = memory_user_shared_page(address, &writable);
    if (!physical) return -14;
    linux_memfd_t *file = NULL;
    uint32_t first = 0;
    for (unsigned int i = 0; i < MEMFD_COUNT && !file; ++i) {
        for (uint32_t j = 0; j < memfds[i].page_count; ++j) {
            if (memfds[i].pages[j] != physical) continue;
            file = &memfds[i];
            first = j;
            break;
        }
    }
    if (!file || old_length / 4096u > file->page_count - first) return -14;
    for (uint64_t pos = 0; pos < old_length; pos += 4096u) {
        int page_writable;
        if (memory_user_shared_page(address + pos, &page_writable) !=
                file->pages[first + pos / 4096u] || page_writable != writable)
            return -14;
    }
    if (new_length <= old_length) {
        if (new_length < old_length)
            memory_unmap_user(address + new_length, old_length - new_length);
        return (int64_t)address;
    }

    uint64_t offset = (uint64_t)first * 4096u;
    if (new_length <= ceiling - address) {
        uint64_t pos = old_length;
        while (pos < new_length && !memory_user_page_mapped(address + pos)) pos += 4096u;
        if (pos == new_length) {
            int64_t result = map_shared(file, offset + old_length, address + old_length,
                                        new_length - old_length, writable);
            return result < 0 ? result : (int64_t)address;
        }
    }
    if (!(flags & 1u)) return -12; /* MREMAP_MAYMOVE */
    while (hint < ceiling && new_length <= ceiling - hint) {
        uint64_t pos = 0;
        while (pos < new_length && !memory_user_page_mapped(hint + pos)) pos += 4096u;
        if (pos == new_length) {
            int64_t result = map_shared(file, offset, hint, new_length, writable);
            if (result < 0) return result;
            memory_unmap_user(address, old_length);
            return (int64_t)hint;
        }
        hint += pos + 4096u;
    }
    return -12;
}
