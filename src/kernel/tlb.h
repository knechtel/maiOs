#ifndef MAIOS_TLB_H
#define MAIOS_TLB_H

#include <stdint.h>

/* TLB shootdown entre CPUs.
 *
 * Quem altera tabelas de página segura o kernel lock, então há no máximo um
 * pedido em andamento. O iniciador já invalidou o próprio TLB; o pedido vai
 * por IPI (TLB_SHOOTDOWN_VECTOR) só para as CPUs cujo CR3 ativo é o espaço
 * alterado, e tlb_shootdown() espera todas confirmarem. Uma CPU que esteja
 * girando à espera do kernel lock com IF=0 atende o pedido de dentro do laço
 * (tlb_poll), senão o iniciador, que segura o lock, esperaria para sempre. */

typedef enum {
    TLB_FLUSH = 1,  /* recarrega o CR3: descarta entradas velhas do espaço */
    TLB_EVICT = 2,  /* troca para o espaço do kernel: o espaço vai ser destruído */
} tlb_request_t;

void tlb_shootdown(uint64_t address_space, tlb_request_t request);

/* Atende um pedido pendente para esta CPU, se houver (IF=0). */
void tlb_poll(void);

/* Handler do IPI (chamado pelo stub em boot.s). */
void tlb_ipi_handler(void);

#endif
