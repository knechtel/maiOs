#ifndef MAIOS_NETTHREAD_H
#define MAIOS_NETTHREAD_H

#include <stdint.h>

/* Tarefa de kernel da rede: recebe os quadros do e1000, roda os timers e
 * as saídas TCP do netsock e avisa (io_event_signal) quem espera em sockets.
 * Antes, os pacotes só eram processados quando alguma syscall chamava
 * netsock_service(), no máximo uma vez por tick.
 *
 * Com IOAPIC, a interrupção do e1000 (INTx, vetor NET_VECTOR) acorda a
 * tarefa na hora; sem ela, a tarefa roda a cada tick. */

/* Cria a tarefa e liga a interrupção. Chamar depois de smp_init(). */
void net_thread_start(void);
/* Acorda a tarefa agora: há um pacote no laço local do net.c. */
void net_thread_kick(void);
/* Interrupção do e1000 (stub em boot.s). */
void net_irq_handler(void);
/* Estatísticas (about): interrupções, passadas da tarefa e se a
 * interrupção está ligada. */
void net_thread_stats(uint64_t *interrupts, uint64_t *rounds, int *irq_enabled);

#endif
