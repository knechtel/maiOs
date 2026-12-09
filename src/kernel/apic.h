#ifndef MAIOS_APIC_H
#define MAIOS_APIC_H

#include <stdint.h>

/* Vetores de interrupção usados pelo kernel. */
#define TIMER_VECTOR 0x20u          /* LAPIC timer (ou IRQ0 do PIT no modo legado) */
#define PIC_SPURIOUS_FIRST 0x21u    /* demais IRQs do 8259, sempre mascarados */
#define PIC_SPURIOUS_LAST 0x2Fu
#define RESCHEDULE_VECTOR 0xF0u     /* IPI: rode o escalonador */
#define TLB_SHOOTDOWN_VECTOR 0xF1u  /* IPI: invalide o TLB (tlb.c) */
#define VIRTIO_BLK_VECTOR 0xF2u     /* MSI-X do virtio-blk: pedido concluído */
#define NET_VECTOR 0xF3u            /* e1000 (INTx pelo IOAPIC) */
#define LAPIC_SPURIOUS_VECTOR 0xFFu

typedef enum {
    TIMER_SOURCE_PIT = 0,
    TIMER_SOURCE_LAPIC = 1,
} timer_source_t;

/* Mascara o 8259 e programa o timer periódico do escalonador em `hz`:
 * o LAPIC timer (calibrado pelo canal 2 do PIT) quando há LAPIC, ou o
 * canal 0 do PIT como fallback. Chamar com interrupções desabilitadas. */
timer_source_t timer_init(unsigned int hz);
timer_source_t timer_source(void);
/* Fim de interrupção do timer (LAPIC EOI ou EOI do 8259). */
void timer_eoi(void);

/* Espera ativa usando o canal 2 do PIT (independe de interrupções). */
void pit_delay_us(uint32_t microseconds);

int lapic_active(void);
uint32_t lapic_id(void);
/* Habilita o LAPIC de um AP com o timer mascarado. */
void lapic_init_ap(void);
/* Liga o LAPIC timer periódico desta CPU com o período calibrado no BSP. */
void lapic_timer_start_local(void);
void lapic_eoi(void);
/* Sequência INIT / STARTUP do SDM; retornam 0 se o IPI não foi entregue. */
int lapic_send_init(uint32_t apic_id);
int lapic_send_startup(uint32_t apic_id, uint8_t vector_page);
/* IPI de entrega fixa para um vetor da IDT de outra CPU. */
int lapic_send_ipi_vector(uint32_t apic_id, uint8_t vector);
/* Frequência do LAPIC timer (já dividida por 16), em ticks por segundo. */
uint64_t lapic_timer_frequency(void);
/* Frequência do TSC medida em timer_init(), ou 0 se não foi possível. */
uint64_t tsc_frequency(void);

#endif
