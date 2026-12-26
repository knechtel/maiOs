#include <stdint.h>
#include "fslock.h"
#include "klock.h"
#include "scheduler.h"
#include "tlb.h"

#define FS_WAIT_KEY 0x46534c4b00000001ull /* "FSLK" */

/* Só mudam com o kernel lock em mãos. */
static volatile uint32_t owner = FS_LOCK_NO_OWNER;
static uint32_t depth;
static uint32_t waiters; /* pode sobrar (tarefa morta esperando): só custa um wake */
static int (*flush_hook)(void);
static uint8_t flushing;

void fs_lock_set_flush(int (*flush)(void))
{
    flush_hook = flush;
}

void fs_lock_enter(void)
{
    kernel_lock_acquire();
    unsigned int self = task_current_id();
    if (owner == self) {
        ++depth;
        kernel_lock_release();
        return;
    }
    while (owner != FS_LOCK_NO_OWNER) {
        if (scheduler_can_block()) {
            /* Numa seção crítica também: o dono pode precisar justamente desta
             * CPU, e girar aqui com IF=0 o deixaria sem onde rodar. */
            uint64_t critical = scheduler_critical_suspend();
            ++waiters;
            (void)task_block_on_if_u32_unchanged(FS_WAIT_KEY, &owner, owner, UINT64_MAX);
            --waiters;
            scheduler_critical_resume(critical);
        } else {
            /* Sem tarefa (boot): gira sem o kernel lock, atendendo pedidos de
             * TLB no caminho. */
            uint32_t held = kernel_lock_release_all();
            while (__atomic_load_n(&owner, __ATOMIC_ACQUIRE) != FS_LOCK_NO_OWNER) {
                tlb_poll();
                __asm__ volatile("pause");
            }
            kernel_lock_reacquire(held);
        }
    }
    owner = self;
    depth = 1;
    kernel_lock_release();
}

void fs_lock_leave(void)
{
    kernel_lock_acquire();
    if (owner == task_current_id() && depth == 1 && flush_hook && !flushing) {
        /* Ainda dono (profundidade 1): a gravação pode esperar o disco e
         * entrar no lock de novo (recursivo). */
        flushing = 1;
        (void)flush_hook(); /* o ext4 guarda a falha para o próximo ext4_sync() */
        flushing = 0;
    }
    if (owner == task_current_id() && --depth == 0) {
        __atomic_store_n(&owner, FS_LOCK_NO_OWNER, __ATOMIC_RELEASE);
        if (waiters) (void)task_wake_key(FS_WAIT_KEY, MAIOS_TASK_LIMIT);
    }
    kernel_lock_release();
}

void fs_lock_release_all(void)
{
    kernel_lock_acquire();
    if (owner == task_current_id()) {
        depth = 1;
        kernel_lock_release();
        fs_lock_leave();
        return;
    }
    kernel_lock_release();
}

/* Entrega o lock a quem espera por ele e o pega de volta na mesma
 * profundidade. Para fluxos longos (pacman): sem isso a interface ficaria
 * parada no primeiro acesso ao disco. Não grava o cache (quem pegar o lock o
 * grava ao soltar). */
void fs_lock_pass(void)
{
    kernel_lock_acquire();
    unsigned int self = task_current_id();
    if (owner != self || !waiters || !scheduler_can_block()) {
        kernel_lock_release();
        return;
    }
    uint32_t saved_depth = depth;
    depth = 0;
    __atomic_store_n(&owner, FS_LOCK_NO_OWNER, __ATOMIC_RELEASE);
    (void)task_wake_key(FS_WAIT_KEY, MAIOS_TASK_LIMIT);
    uint64_t critical = scheduler_critical_suspend();
    kernel_lock_release();
    task_yield();
    scheduler_critical_resume(critical);
    fs_lock_enter();
    kernel_lock_acquire();
    depth = saved_depth;
    kernel_lock_release();
}

int fs_lock_waiters(void)
{
    return __atomic_load_n(&waiters, __ATOMIC_RELAXED) != 0;
}

unsigned int fs_lock_owner(void)
{
    return __atomic_load_n(&owner, __ATOMIC_RELAXED);
}
