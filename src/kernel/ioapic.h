#ifndef MAIOS_IOAPIC_H
#define MAIOS_IOAPIC_H

#include <stdint.h>

/* IOAPIC: entrega IRQs de dispositivos sem MSI (o e1000 do QEMU, por
 * exemplo) ao LAPIC de uma CPU. O 8259 continua mascarado. */

/* Mapeia o IOAPIC da MADT e mascara todas as entradas. Chamar depois de
 * smp_init() (que lê a MADT). Retorna 0 sem IOAPIC. */
int ioapic_init(void);
/* Encaminha a linha de interrupção PCI `irq` (registro 0x3C da configuração)
 * para `vector` no LAPIC `apic_id`. Gatilho e polaridade vêm da MADT; sem
 * redirecionamento, vale o padrão PCI (nível, ativo em baixo). */
int ioapic_route_pci_irq(uint8_t irq, uint8_t vector, uint32_t apic_id);
void ioapic_mask_pci_irq(uint8_t irq);

#endif
