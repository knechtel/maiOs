#ifndef MAIOS_CRC32C_H
#define MAIOS_CRC32C_H

#include <stddef.h>
#include <stdint.h>

/* CRC-32C como o ext4 e o jbd2 o usam: `crc` é o valor até aqui (~0 no início) e
 * o resultado não é invertido no fim. Chame com o fs lock. */
uint32_t crc32c(uint32_t crc, const void *data, size_t length);

#endif
