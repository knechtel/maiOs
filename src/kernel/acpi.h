#ifndef MAIOS_ACPI_H
#define MAIOS_ACPI_H

#include <stdint.h>

/* Lê a MADT e preenche `apic_ids` com o ID de LAPIC de cada processador
 * habilitado (ou que pode ser ligado), incluindo o BSP. O RSDP vem do
 * start_info do PVH quando houver; senão é procurado na EBDA e na área da
 * BIOS. Retorna quantos IDs foram escritos (0 sem MADT). */
unsigned int acpi_madt_cpus(uint32_t boot_magic, uint32_t boot_info,
                            uint32_t *apic_ids, unsigned int capacity);

#endif
