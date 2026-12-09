#ifndef MAIOS_ACPI_H
#define MAIOS_ACPI_H

#include <stdint.h>

/* Lê a MADT e preenche `apic_ids` com o ID de LAPIC de cada processador
 * habilitado (ou que pode ser ligado), incluindo o BSP. O RSDP vem do
 * start_info do PVH quando houver; senão é procurado na EBDA e na área da
 * BIOS. Retorna quantos IDs foram escritos (0 sem MADT). */
unsigned int acpi_madt_cpus(uint32_t boot_magic, uint32_t boot_info,
                            uint32_t *apic_ids, unsigned int capacity);

/* Endereço e primeiro GSI do IOAPIC da MADT (válido depois de
 * acpi_madt_cpus); 0 se não houver. */
int acpi_ioapic(uint32_t *address, uint32_t *gsi_base);
/* GSI de uma IRQ legada e os flags MPS do redirecionamento (polaridade nos
 * bits 0-1, gatilho nos bits 2-3; 0 = padrão do barramento). */
uint32_t acpi_irq_to_gsi(uint8_t irq, uint16_t *flags);

#endif
