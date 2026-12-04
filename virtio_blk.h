#ifndef MAIOS_VIRTIO_BLK_H
#define MAIOS_VIRTIO_BLK_H

#include <stdint.h>

#define VIRTIO_BLK_MAX_READ_BLOCKS 32u

int virtio_blk_init(void);
int virtio_blk_read_sector(uint32_t sector, uint8_t data[512]);
int virtio_blk_write_sector(uint32_t sector, const uint8_t data[512]);
int virtio_blk_read_block(uint32_t first_sector, uint8_t data[1024]);
int virtio_blk_read_blocks(uint32_t first_sector, uint32_t count, uint8_t *data);
int virtio_blk_write_block(uint32_t first_sector, const uint8_t data[1024]);
int virtio_blk_last_error(void);

#endif
