#ifndef MAIOS_SMP_H
#define MAIOS_SMP_H

#include <stdint.h>

/* Enumera as CPUs pela MADT e acorda os APs (INIT, STARTUP, STARTUP).
 * Cada AP entra em long mode, carrega a IDT do kernel, habilita o próprio
 * LAPIC e o LAPIC timer e passa a rodar o escalonador como o BSP.
 * Chamar depois de scheduler_init(), quando o LAPIC já está ativo. */
void smp_init(uint32_t boot_magic, uint32_t boot_info);
/* CPUs descritas pela MADT (1 se não houver MADT). */
unsigned int smp_cpu_count(void);
/* CPUs que responderam, incluindo o BSP. */
unsigned int smp_online_count(void);
uint32_t smp_cpu_apic_id(unsigned int index);
int smp_cpu_online(unsigned int index);

#endif
