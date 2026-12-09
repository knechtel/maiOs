#include <stdint.h>
#include "ioapic.h"
#include "acpi.h"

#define IOAPIC_VERSION 0x01u
#define IOAPIC_REDIRECTION 0x10u
#define REDIRECT_MASKED (1u << 16)
#define REDIRECT_LEVEL (1u << 15)
#define REDIRECT_ACTIVE_LOW (1u << 13)

static volatile uint32_t *ioapic;
static uint32_t gsi_base, entry_count;

static uint32_t ioapic_read(uint32_t reg)
{
    ioapic[0] = reg;
    return ioapic[4];
}

static void ioapic_write(uint32_t reg, uint32_t value)
{
    ioapic[0] = reg;
    ioapic[4] = value;
}

int ioapic_init(void)
{
    uint32_t address, base;
    if (ioapic) return 1;
    if (!acpi_ioapic(&address, &base) || !address) return 0;
    ioapic = (volatile uint32_t *)(uintptr_t)address;
    gsi_base = base;
    entry_count = ((ioapic_read(IOAPIC_VERSION) >> 16) & 0xFFu) + 1u;
    for (uint32_t pin = 0; pin < entry_count; ++pin) {
        ioapic_write(IOAPIC_REDIRECTION + 2u * pin + 1u, 0);
        ioapic_write(IOAPIC_REDIRECTION + 2u * pin, REDIRECT_MASKED);
    }
    return 1;
}

static int pin_for_irq(uint8_t irq, uint16_t *flags, uint32_t *pin)
{
    if (!ioapic || irq == 0 || irq == 0xFFu) return 0;
    uint32_t gsi = acpi_irq_to_gsi(irq, flags);
    if (gsi < gsi_base || gsi - gsi_base >= entry_count) return 0;
    *pin = gsi - gsi_base;
    return 1;
}

int ioapic_route_pci_irq(uint8_t irq, uint8_t vector, uint32_t apic_id)
{
    uint16_t flags;
    uint32_t pin;
    if (!pin_for_irq(irq, &flags, &pin)) return 0;
    /* MPS: polaridade 01 = alto, 11 = baixo; gatilho 01 = borda, 11 = nível.
     * 00 é o padrão do barramento, que para PCI é nível e ativo em baixo. */
    uint32_t polarity = flags & 3u, trigger = (flags >> 2) & 3u;
    uint32_t low = vector;
    if (polarity != 1u) low |= REDIRECT_ACTIVE_LOW;
    if (trigger != 1u) low |= REDIRECT_LEVEL;
    ioapic_write(IOAPIC_REDIRECTION + 2u * pin + 1u, (apic_id & 0xFFu) << 24);
    ioapic_write(IOAPIC_REDIRECTION + 2u * pin, low);
    return 1;
}

void ioapic_mask_pci_irq(uint8_t irq)
{
    uint16_t flags;
    uint32_t pin;
    if (!pin_for_irq(irq, &flags, &pin)) return;
    ioapic_write(IOAPIC_REDIRECTION + 2u * pin, REDIRECT_MASKED);
}
