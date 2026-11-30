#ifndef MAIOS_VIRTIO_BLK_H
#define MAIOS_VIRTIO_BLK_H

#include <stdint.h>

int virtio_blk_init(void);
int virtio_blk_read_sector(uint32_t sector, uint8_t data[512]);
int virtio_blk_write_sector(uint32_t sector, const uint8_t data[512]);
int virtio_blk_read_block(uint32_t first_sector, uint8_t data[1024]);
int virtio_blk_write_block(uint32_t first_sector, const uint8_t data[1024]);
int virtio_blk_last_error(void);

#endif
