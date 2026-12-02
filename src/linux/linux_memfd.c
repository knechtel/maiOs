#include <stddef.h>
#include <stdint.h>
#include "linux_memfd.h"
#include "memory.h"

#define MEMFD_FIRST 152u
#define MEMFD_COUNT 32u
#define MEMFD_MAX_PAGES 8192u
#define MEMFD_MAX_SIZE ((uint64_t)MEMFD_MAX_PAGES * 4096u)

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
    uint8_t used, sealed;
} linux_memfd_t;

static linux_memfd_t memfds[MEMFD_COUNT];

static int memfd_index(uint64_t fd)
{
    if (fd < MEMFD_FIRST || fd >= MEMFD_FIRST + MEMFD_COUNT) return -1;
    unsigned int index = (unsigned int)(fd - MEMFD_FIRST);
    return memfds[index].used ? (int)index : -1;
}

int linux_memfd_fd_valid(uint64_t fd)
{
    return memfd_index(fd) >= 0;
}

void linux_memfd_process_reset(void)
{
    for (unsigned int i = 0; i < MEMFD_COUNT; ++i) {
        linux_memfd_t *file = &memfds[i];
        for (uint32_t page = 0; page < file->page_count; ++page)
            memory_free_page(file->pages[page]);
        *file = (linux_memfd_t){0};
    }
}

int64_t linux_memfd_create(uint64_t user_name, uint64_t flags)
{
    if (flags & ~3ull) return -22; /* MFD_CLOEXEC and MFD_ALLOW_SEALING */
    char name[128];
    size_t length = 0;
    for (; length < sizeof(name); ++length) {
        if (!memory_copy_from_user(&name[length], user_name + length, 1)) return -14;
        if (!name[length]) break;
    }
    if (length == sizeof(name)) return -22;
    for (unsigned int i = 0; i < MEMFD_COUNT; ++i) {
        if (memfds[i].used) continue;
        memfds[i].used = 1;
        memfds[i].references = 1;
        memfds[i].sealed = (flags & 2u) == 0;
        return MEMFD_FIRST + i;
    }
    return -24;
}

int linux_memfd_retain(uint64_t fd)
{
    int index = memfd_index(fd);
    if (index < 0) return 0;
    if (memfds[index].references == UINT32_MAX) return 0;
    ++memfds[index].references;
    return 1;
}

int64_t linux_memfd_close(uint64_t fd)
{
    int index = memfd_index(fd);
    if (index < 0) return -9;
    if (memfds[index].references) --memfds[index].references;
    /* Keep the backing pages until process reset: MAP_SHARED mappings can
       outlive the last descriptor, as they do on Linux. */
    return 0;
}

int64_t linux_memfd_ftruncate(uint64_t fd, int64_t length)
{
    int index = memfd_index(fd);
    if (index < 0) return -9;
    if (length < 0 || (uint64_t)length > MEMFD_MAX_SIZE) return -22;
    linux_memfd_t *file = &memfds[index];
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
    linux_memfd_t *file = &memfds[index];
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

int64_t linux_memfd_map_shared(uint64_t fd, uint64_t offset,
                               uint64_t address, uint64_t length,
                               int writable)
{
    int index = memfd_index(fd);
    if (index < 0) return -9;
    linux_memfd_t *file = &memfds[index];
    if ((offset & 4095u) || !length || offset > file->size || length > file->size - offset)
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
