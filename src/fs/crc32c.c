#include "crc32c.h"

static uint32_t crc_table[256];
static enum { CRC_UNKNOWN, CRC_TABLE, CRC_INSTRUCTION } crc_method;

static void crc_setup(void)
{
    uint32_t eax = 1, ebx, ecx = 0, edx;
    __asm__ volatile("cpuid" : "+a"(eax), "=b"(ebx), "+c"(ecx), "=d"(edx));
    for (uint32_t i = 0; i < 256; ++i) {
        uint32_t value = i;
        for (int bit = 0; bit < 8; ++bit) value = value >> 1 ^ (value & 1u ? 0x82f63b78u : 0);
        crc_table[i] = value;
    }
    crc_method = ecx & 1u << 20 ? CRC_INSTRUCTION : CRC_TABLE; /* SSE4.2 */
}

uint32_t crc32c(uint32_t crc, const void *data, size_t length)
{
    const uint8_t *p = data;
    if (crc_method == CRC_UNKNOWN) crc_setup();
    if (crc_method == CRC_INSTRUCTION) {
        uint64_t wide = crc;
        for (; length >= 8; length -= 8, p += 8)
            __asm__("crc32q %1, %0" : "+r"(wide) : "m"(*(const uint8_t (*)[8])p));
        crc = (uint32_t)wide;
    }
    while (length--) crc = crc >> 8 ^ crc_table[(crc ^ *p++) & 0xffu];
    return crc;
}
