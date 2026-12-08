#include <stdint.h>
#include "platform_power.h"

static uint16_t power_control;

static uint32_t pci_read(unsigned int device, unsigned int function, unsigned int offset)
{
    uint32_t address = 0x80000000u | (device << 11) | (function << 8) | offset;
    __asm__ volatile("outl %0, %1" : : "a"(address), "Nd"((uint16_t)0xcf8));
    uint32_t value;
    __asm__ volatile("inl %1, %0" : "=a"(value) : "Nd"((uint16_t)0xcfc));
    return value;
}

static int qemu_fw_cfg(void)
{
    const char signature[] = "QEMU";
    __asm__ volatile("outw %0, %1" : : "a"((uint16_t)0), "Nd"((uint16_t)0x510));
    for (unsigned int i = 0; i < sizeof(signature) - 1; ++i) {
        uint8_t byte;
        __asm__ volatile("inb %1, %0" : "=a"(byte) : "Nd"((uint16_t)0x511));
        if (byte != (uint8_t)signature[i]) return 0;
    }
    return 1;
}

int platform_can_shutdown(void)
{
    if (power_control) return 1;
    if (!qemu_fw_cfg()) return 0;
    for (unsigned int device = 0; device < 32; ++device) {
        for (unsigned int function = 0; function < 8; ++function) {
            if (pci_read(device, function, 0) != 0x71138086u) continue;
            uint32_t base = pci_read(device, function, 0x40) & ~63u;
            if (base && base <= 0xffc0u && (pci_read(device, function, 0x80) & 1))
                power_control = (uint16_t)(base + 4);
            return power_control != 0;
        }
    }
    return 0;
}

void platform_shutdown(void)
{
    if (!power_control) return;
    uint16_t control;
    __asm__ volatile("inw %1, %0" : "=a"(control) : "Nd"(power_control));
    /* QEMU PIIX4 handles SLP_TYP=0 with SLP_EN as an S5 guest shutdown. */
    control = (uint16_t)((control & ~(7u << 10)) | (1u << 13));
    __asm__ volatile("outw %0, %1" : : "a"(control), "Nd"(power_control));
}
