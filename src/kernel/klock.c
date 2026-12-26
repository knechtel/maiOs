#include <stdint.h>
#include "klock.h"
#include "percpu.h"
#include "apic.h"
#include "tlb.h"

#define NO_OWNER 0xFFFFFFFFu

/* Ticket lock: cada CPU pega uma senha (`next`) e espera `serving` chegar
 * nela, então o lock é entregue na ordem de chegada. Um spinlock com CAS
 * simples deixava uma CPU que faz syscalls em sequência retomar o lock antes
 * das outras, e o desktop ficava sem CPU indefinidamente.
 * `owner` diz qual CPU está com o lock (para a recursão); `depth` só é tocado
 * pela CPU dona. */
static struct {
    volatile uint32_t next;
    volatile uint32_t serving;
    volatile uint32_t owner;
    uint32_t depth;
} kernel_lock = { 0, 0, NO_OWNER, 0 };

/* CPUs que receberam IPI de reescalonamento mas acharam o lock ocupado: quem
 * soltar o lock as cutuca de novo (bit i = CPU i). */
static volatile uint64_t resched_waiting;

static inline uint64_t irq_save(void)
{
    uint64_t flags;
    __asm__ volatile("pushfq; popq %0; cli" : "=r"(flags) : : "memory");
    return flags;
}

static inline void irq_restore(uint64_t flags)
{
    if (flags & 0x200u) __asm__ volatile("sti" : : : "memory");
}

static void lock_take(uint32_t cpu)
{
    uint32_t ticket = __atomic_fetch_add(&kernel_lock.next, 1, __ATOMIC_RELAXED);
    if (__atomic_load_n(&kernel_lock.serving, __ATOMIC_ACQUIRE) != ticket) {
        uint64_t started = __builtin_ia32_rdtsc();
        while (__atomic_load_n(&kernel_lock.serving, __ATOMIC_ACQUIRE) != ticket) {
            /* Quem segura o lock pode estar esperando esta CPU invalidar o TLB;
             * com IF=0 o IPI não entra, então o pedido é atendido aqui. */
            tlb_poll();
            __asm__ volatile("pause");
        }
        cpu_local(cpu)->lock_wait_cycles += __builtin_ia32_rdtsc() - started;
    }
    __atomic_store_n(&kernel_lock.owner, cpu, __ATOMIC_RELAXED);
}

static int lock_try_take(uint32_t cpu)
{
    uint32_t serving = __atomic_load_n(&kernel_lock.serving, __ATOMIC_ACQUIRE);
    uint32_t expected = serving;
    /* Só entra se ninguém está com o lock nem na fila. */
    if (!__atomic_compare_exchange_n(&kernel_lock.next, &expected, serving + 1, 0,
                                     __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
        return 0;
    __atomic_store_n(&kernel_lock.owner, cpu, __ATOMIC_RELAXED);
    return 1;
}

static void lock_drop(void)
{
    kernel_lock.depth = 0;
    __atomic_store_n(&kernel_lock.owner, NO_OWNER, __ATOMIC_RELAXED);
    __atomic_store_n(&kernel_lock.serving, kernel_lock.serving + 1, __ATOMIC_RELEASE);
    if (__atomic_load_n(&resched_waiting, __ATOMIC_RELAXED)) {
        uint64_t waiting = __atomic_exchange_n(&resched_waiting, 0, __ATOMIC_ACQ_REL);
        for (unsigned int cpu = 0; waiting; ++cpu, waiting >>= 1)
            if (waiting & 1u)
                lapic_send_ipi_vector(cpu_local(cpu)->apic_id, RESCHEDULE_VECTOR);
    }
}

void kernel_lock_yield_if_contended(void)
{
    uint64_t flags = irq_save();
    if (kernel_lock_held() &&
        __atomic_load_n(&kernel_lock.next, __ATOMIC_RELAXED) - kernel_lock.serving > 1u) {
        uint32_t depth = kernel_lock.depth;
        lock_drop();
        /* A new ticket: every CPU already in line goes first. */
        lock_take(cpu_current_index());
        kernel_lock.depth = depth;
    }
    irq_restore(flags);
}

void kernel_lock_kick_when_free(unsigned int cpu)
{
    if (cpu < 64) __atomic_or_fetch(&resched_waiting, 1ull << cpu, __ATOMIC_ACQ_REL);
}

void kernel_lock_acquire(void)
{
    /* Sem IF=0 aqui, uma interrupção entre ler o dono e incrementar a
     * profundidade poderia trocar de tarefa no meio da operação. */
    uint64_t flags = irq_save();
    uint32_t cpu = cpu_current_index();
    if (__atomic_load_n(&kernel_lock.owner, __ATOMIC_RELAXED) == cpu) {
        ++kernel_lock.depth;
    } else {
        lock_take(cpu);
        kernel_lock.depth = 1;
    }
    irq_restore(flags);
}

void kernel_lock_release(void)
{
    uint64_t flags = irq_save();
    if (kernel_lock_held()) {
        if (kernel_lock.depth <= 1) lock_drop();
        else --kernel_lock.depth;
    }
    irq_restore(flags);
}

uint64_t kernel_lock_irqsave(void)
{
    uint64_t flags = irq_save();
    kernel_lock_acquire();
    return flags;
}

void kernel_lock_irqrestore(uint64_t flags)
{
    kernel_lock_release();
    irq_restore(flags);
}

int kernel_lock_held(void)
{
    return __atomic_load_n(&kernel_lock.owner, __ATOMIC_RELAXED) == cpu_current_index();
}

int kernel_lock_try_acquire(void)
{
    uint64_t flags = irq_save();
    uint32_t cpu = cpu_current_index();
    int taken = 1;
    if (__atomic_load_n(&kernel_lock.owner, __ATOMIC_RELAXED) == cpu) {
        ++kernel_lock.depth;
    } else {
        taken = lock_try_take(cpu);
        if (taken) kernel_lock.depth = 1;
    }
    irq_restore(flags);
    return taken;
}

uint32_t kernel_lock_release_all(void)
{
    uint64_t flags = irq_save();
    uint32_t depth = 0;
    if (kernel_lock_held()) {
        depth = kernel_lock.depth;
        lock_drop();
    }
    irq_restore(flags);
    return depth;
}

void kernel_lock_reacquire(uint32_t depth)
{
    if (!depth) return;
    uint64_t flags = irq_save();
    uint32_t cpu = cpu_current_index();
    if (__atomic_load_n(&kernel_lock.owner, __ATOMIC_RELAXED) == cpu) {
        kernel_lock.depth += depth;
    } else {
        lock_take(cpu);
        kernel_lock.depth = depth;
    }
    irq_restore(flags);
}

void kernel_lock_wait_interrupt(void)
{
    uint64_t flags = irq_save();
    uint32_t depth = 0;
    if (kernel_lock_held()) {
        depth = kernel_lock.depth;
        lock_drop();
    }
    this_cpu()->halted = 1;
    __asm__ volatile("sti; hlt; cli" : : : "memory");
    this_cpu()->halted = 0;
    /* A tarefa pode ter sido preemptada durante o hlt e voltar em outra CPU:
     * o índice é lido de novo. */
    if (depth) {
        lock_take(cpu_current_index());
        kernel_lock.depth = depth;
    }
    irq_restore(flags);
}

void kernel_lock_pass(void)
{
    uint64_t flags = irq_save();
    if (kernel_lock_held() && __atomic_load_n(&kernel_lock.next, __ATOMIC_RELAXED) !=
                              __atomic_load_n(&kernel_lock.serving, __ATOMIC_RELAXED) + 1u) {
        uint32_t depth = kernel_lock.depth;
        lock_drop();
        lock_take(cpu_current_index());
        kernel_lock.depth = depth;
    }
    irq_restore(flags);
}

uint32_t kernel_lock_depth(void)
{
    return kernel_lock_held() ? kernel_lock.depth : 0;
}

void kernel_lock_set_depth(uint32_t depth)
{
    if (!kernel_lock_held()) return;
    if (depth) kernel_lock.depth = depth;
    else lock_drop();
}
