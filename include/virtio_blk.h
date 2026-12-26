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
/* Até VIRTIO_BLK_MAX_READ_BLOCKS blocos de 1 KiB contíguos num pedido. */
int virtio_blk_write_blocks(uint32_t first_sector, uint32_t count, const uint8_t *data);
/* Torna duráveis as escritas já concluídas (cache volátil do dispositivo). */
int virtio_blk_flush(void);
int virtio_blk_last_error(void);
/* Interrupção (MSI-X) de pedido concluído; chamada pelo stub de boot.s. */
void virtio_blk_irq_handler(void);
/* O disco avisa por interrupção (MSI-X) em vez de só por polling? */
int virtio_blk_irq_enabled(void);
/* Estatísticas: pedidos, bytes e ciclos de TSC esperando o dispositivo. */
void virtio_blk_stats(uint64_t *requests, uint64_t *bytes, uint64_t *cycles);

#endif
