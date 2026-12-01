#include <assert.h>
#include <stdint.h>
#include <string.h>
#include "../../src/fs/ext4.c"

int maios_background_ssh_context(void) { return 0; }

static uint8_t disk[1024 * 1024];
static int reads, writes, fail_read, fail_write;
int virtio_blk_read_block(uint32_t sector, uint8_t data[1024]) {
    ++reads;
    if (fail_read) return 0;
    memcpy(data, disk + sector * 512, 1024);
    return 1;
}
int virtio_blk_write_block(uint32_t sector, const uint8_t data[1024]) {
    ++writes;
    /* Model a failed transfer that nevertheless modified part of the disk. */
    memcpy(disk + sector * 512, data, fail_write ? 512 : 1024);
    return !fail_write;
}
int virtio_blk_init(void) { return 0; }
int virtio_blk_read_sector(uint32_t sector, uint8_t data[512]) {
    (void)sector; (void)data; return 0;
}

int main(void) {
    uint8_t data[1024], updated[1024];
    blocks_count = 1024;
    memset(disk + 1024, 'a', 1024);
    assert(block_read(1, data) && reads == 1 && data[0] == 'a');
    assert(block_read(1, data) && reads == 1);
    memset(updated, 'b', sizeof(updated));
    assert(block_write(1, updated) && writes == 1);
    assert(block_read(1, data) && reads == 2 && data[0] == 'b');
    memset(updated, 'c', sizeof(updated)); fail_write = 1;
    assert(!block_write(1, updated));
    assert(block_read(1, data) && reads == 3 && data[0] == 'c' && data[700] == 'b');
    assert(block_read(257, data) && reads == 4);
    assert(block_read(1, data) && reads == 5);
    fail_read = 1;
    assert(!block_read(257, data));
    fail_read = 0;
    assert(block_read(257, data) && reads == 7);
    assert(!ext4_mount_impl());
    assert(!block_cache[1].valid);
    return 0;
}
