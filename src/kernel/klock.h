#ifndef MAIOS_KLOCK_H
#define MAIOS_KLOCK_H

#include <stdint.h>

/* Lock global do kernel ("big kernel lock").
 *
 * Substitui o `cli` como exclusão mútua: com várias CPUs, desligar
 * interrupções só protege a CPU local. O lock é um spinlock recursivo cujo
 * dono é a CPU; o escalonador salva a profundidade em cada tarefa e a
 * restaura quando a tarefa volta a rodar, então o lock "acompanha a tarefa"
 * através de task_yield() exatamente como o IF já fazia.
 *
 * Regras (modelo "big kernel lock"):
 *  - Tarefas de kernel rodam sempre com o lock (profundidade >= 1, com IF=1 e
 *    preemptíveis); só código de usuário roda sem ele. Assim o kernel, escrito
 *    para uma CPU, nunca roda em paralelo consigo mesmo, e as threads Linux
 *    em modo usuário rodam de verdade em paralelo nos outros núcleos.
 *  - Para esperar por interrupção, use kernel_lock_wait_interrupt() em vez de
 *    `hlt`: ela solta o lock enquanto a CPU dorme.
 *  - Entradas no kernel vindas do usuário (syscall, falha de página,
 *    exceções) pegam o lock; o tick do escalonador tenta pegá-lo e, se outra
 *    CPU o segura, só deixa a tarefa atual continuar. */

/* Pega o lock (recursivo). Normalmente chamado com IF=0. */
void kernel_lock_acquire(void);
void kernel_lock_release(void);

/* Desliga interrupções e pega o lock; devolve o RFLAGS anterior. */
uint64_t kernel_lock_irqsave(void);
/* Solta o lock e restaura o IF salvo por kernel_lock_irqsave(). */
void kernel_lock_irqrestore(uint64_t flags);

/* Esta CPU segura o lock? */
int kernel_lock_held(void);

/* Pega o lock só se estiver livre (ou já for desta CPU). */
int kernel_lock_try_acquire(void);

/* Solta o lock por completo e devolve a profundidade que esta CPU tinha;
 * kernel_lock_reacquire() a recupera. Usado ao descer para o modo usuário. */
uint32_t kernel_lock_release_all(void);
void kernel_lock_reacquire(uint32_t depth);

/* "hlt" soltando o lock por completo enquanto a CPU dorme e recuperando a
 * mesma profundidade ao acordar. Preserva o IF de quem chama. */
void kernel_lock_wait_interrupt(void);

/* Se outra CPU espera o lock, entrega-o a ela e entra de novo no fim da fila
 * (mesma profundidade). Para laços longos de kernel numa tarefa de fundo,
 * em pontos onde nada está pela metade. */
void kernel_lock_yield_if_contended(void);

/* Pede um IPI de reescalonamento para `cpu` na próxima vez que o lock ficar
 * livre (o handler do IPI achou o lock ocupado). */
void kernel_lock_kick_when_free(unsigned int cpu);

/* Uso exclusivo do escalonador, com o lock em mãos: profundidade atual e
 * troca de profundidade ao alternar tarefas. */
/* Se outra CPU espera o lock, deixa ela passar e o pega de volta com a mesma
 * profundidade. Equivale a uma troca de tarefa: só onde uma seria permitida. */
void kernel_lock_pass(void);
uint32_t kernel_lock_depth(void);
void kernel_lock_set_depth(uint32_t depth);

#endif
