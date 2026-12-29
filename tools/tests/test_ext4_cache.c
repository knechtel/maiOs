#include <string.h>
#include "kernel_stubs.h"
#include "../../src/fs/ext4.c"
#include "../../src/fs/journal.c"
#include "../../src/fs/crc32c.c"

static uint8_t disk[16384 * 1024];
static int reads, writes, flushes, fail_read, fail_write, fail_flush;

int virtio_blk_read_blocks(uint32_t sector, uint32_t count, uint8_t *data)
{
    ++reads;
    if (fail_read) return 0;
    memcpy(data, disk + sector * 512, count * 1024);
    return 1;
}
int virtio_blk_read_block(uint32_t sector, uint8_t data[1024])
{
    return virtio_blk_read_blocks(sector, 1, data);
}
int virtio_blk_write_blocks(uint32_t sector, uint32_t count, const uint8_t *data)
{
    ++writes;
    /* Model a failed transfer that nevertheless modified part of the disk. */
    memcpy(disk + sector * 512, data, fail_write ? 512 : count * 1024);
    return !fail_write;
}
int virtio_blk_write_block(uint32_t sector, const uint8_t data[1024])
{
    return virtio_blk_write_blocks(sector, 1, data);
}
int virtio_blk_flush(void) { ++flushes; return !fail_flush; }
int virtio_blk_init(void) { return 0; }
int virtio_blk_read_sector(uint32_t sector, uint8_t data[512])
{
    (void)sector; (void)data; return 0;
}

static uint32_t colliding_block(uint32_t block)
{
    for (uint32_t other = block + 1; other < blocks_count; ++other)
        if (cache_slot(other) == cache_slot(block)) return other;
    assert(!"nenhum bloco na mesma entrada do cache");
    return 0;
}

static void test_cache(void)
{
    uint8_t data[1024], updated[1024];
    memset(disk + 1024, 'a', 1024);
    assert(block_read(1, data) && reads == 1 && data[0] == 'a');
    assert(block_read(1, data) && reads == 1);

    /* A escrita fica no cache até a gravação. */
    memset(updated, 'b', sizeof(updated));
    assert(block_write(1, updated) && writes == 0 && disk[1024] == 'a');
    assert(block_read(1, data) && reads == 1 && data[0] == 'b');
    assert(cache_flush() && writes == 1 && disk[1024] == 'b');
    assert(cache_flush() && writes == 1);

    /* Blocos seguidos vão num pedido só. */
    assert(block_write(12, updated) && block_write(10, updated) && block_write(11, updated));
    assert(cache_flush() && writes == 2);

    /* Reaproveitar uma entrada suja grava antes o que estava nela. */
    uint32_t other = colliding_block(1);
    memset(updated, 'c', sizeof(updated));
    assert(block_write(1, updated) && writes == 2);
    reads = 0;
    assert(block_read(other, data) && reads == 1 && writes == 3 && disk[1024] == 'c');

    /* Depois de uma falha, vale o que ficou no disco. */
    memset(updated, 'd', sizeof(updated));
    assert(block_write(1, updated));
    fail_write = 1;
    assert(!cache_flush());
    fail_write = 0;
    assert(block_read(1, data) && reads == 2 && data[0] == 'd' && data[700] == 'c');
    fail_read = 1;
    assert(!block_read(other, data));
    fail_read = 0;
    assert(block_read(other, data));
}

/* Leitura em lote com blocos sujos no trecho e uma colisão que grava o cache no
 * meio dela: o conteúdo novo não pode ser trocado pelo que foi lido antes. */
static void test_batch(void)
{
    static uint8_t raw[128], data[1024];
    const uint32_t first = 4000, count = 20;
    for (uint32_t i = 0; i < count; ++i) memset(disk + (first + i) * 1024, 'a', 1024);
    mounted = 1;
    wr32(raw + 4, 2048u * 1024u); /* a partir de 1 MiB a leitura usa lotes */
    extent_init(raw);
    extent_put(raw + 40, 0, (extent_t){0, count, first, 0});
    wr16(raw + 42, 1);
    memcpy(read_inode_data, raw, sizeof(raw));
    read_inode = 12;
    memset(data, 'z', sizeof(data));
    assert(block_write(colliding_block(first + 5), data));
    memset(data, 'b', sizeof(data));
    assert(block_write(first + 10, data));
    for (uint32_t i = 0; i < count; ++i)
        assert(ext4_read_block(i, data) && data[0] == (i == 10 ? 'b' : 'a'));
    read_inode = 0;
    mounted = 0;
}

static void test_sync(void)
{
    uint8_t data[1024] = {1};
    uint32_t seen = ext4_write_errors(), other = seen;
    mounted = 1;
    fs_lock_set_flush(cache_flush);

    writes = flushes = 0;
    assert(block_write(1, data));
    assert(ext4_sync(&seen) && writes == 1 && flushes == 1);
    /* Sem nada sujo ainda há FLUSH: o dispositivo pode ter dados no cache. */
    assert(ext4_sync(&seen) && writes == 1 && flushes == 2);

    /* A gravação falha dentro do próprio sync. */
    assert(block_write(1, data));
    fail_write = 1;
    assert(!ext4_sync(&seen));
    fail_write = 0;
    assert(ext4_sync(&seen));

    /* A gravação falha ao soltar o fs lock, sem ninguém para receber o erro:
     * cada interessado o recebe uma vez no sync seguinte. */
    other = seen;
    fs_lock_enter();
    assert(block_write(1, data));
    fail_write = 1;
    fs_lock_leave();
    fail_write = 0;
    assert(!ext4_sync(&seen) && ext4_sync(&seen));
    assert(!ext4_sync(&other) && ext4_sync(&other));
    assert(ext4_sync(0));

    fail_flush = 1;
    assert(!ext4_sync(0) && !ext4_sync(&seen));
    fail_flush = 0;
    assert(ext4_sync(&seen));
    assert(fs_depth == 0);
}

int main(void)
{
    blocks_count = sizeof(disk) / 1024;
    first_data_block = 1;
    test_cache();
    test_batch();
    test_sync();
    assert(!ext4_mount_impl());
    assert(!cache_slot(1)->valid);
    flushes = 0;
    assert(ext4_sync(0) && flushes == 0); /* sem disco montado não há o que gravar */
    return 0;
}
