#include <stddef.h>
#include <stdint.h>
#include "netthread.h"
#include "netsock.h"
#include "e1000.h"
#include "apic.h"
#include "ioapic.h"
#include "percpu.h"
#include "scheduler.h"

extern void maios_debug_write(const char *text, size_t length);

#define NET_WAKE_KEY 0x4e45545400000001ull /* "NETT" */
/* Interrupções seguidas sem causa no ICR: linha configurada errada (por
 * exemplo, polaridade invertida dispara sem parar). Desliga e fica no tick. */
#define SPURIOUS_LIMIT 10000u

static volatile uint32_t irq_count;
static volatile uint32_t task_waiting;
static uint8_t irq_line, irq_enabled, started;
static uint32_t spurious_streak;
static uint64_t stat_interrupts, stat_rounds;

void net_irq_handler(void)
{
    /* Ler o ICR limpa as causas e solta a linha (gatilho por nível) antes do
     * EOI; senão a mesma interrupção voltaria logo em seguida. */
    uint32_t causes = e1000_irq_ack();
    lapic_eoi();
    if (!causes) {
        if (++spurious_streak >= SPURIOUS_LIMIT && irq_enabled) {
            irq_enabled = 0;
            ioapic_mask_pci_irq(irq_line);
            e1000_irq_disable();
            static const char message[] =
                "maiOS: IRQ do e1000 disparando sem causa; rede volta ao tick\n";
            maios_debug_write(message, sizeof(message) - 1);
        }
        return;
    }
    spurious_streak = 0;
    ++stat_interrupts;
    __atomic_add_fetch(&irq_count, 1, __ATOMIC_RELEASE);
    if (!__atomic_load_n(&task_waiting, __ATOMIC_ACQUIRE)) return;
    /* Pode ter interrompido código de usuário ou do kernel usando SSE. */
    cpu_local_t *cpu = this_cpu();
    __asm__ volatile("fxsave %0" : "=m"(cpu->fpu_scratch));
    (void)task_wake_key(NET_WAKE_KEY, 1);
    __asm__ volatile("fxrstor %0" : : "m"(cpu->fpu_scratch));
}

void net_thread_kick(void)
{
    __atomic_add_fetch(&irq_count, 1, __ATOMIC_RELEASE);
    if (__atomic_load_n(&task_waiting, __ATOMIC_ACQUIRE)) (void)task_wake_key(NET_WAKE_KEY, 1);
}

static void net_task(void *argument)
{
    (void)argument;
    for (;;) {
        uint32_t seen = __atomic_load_n(&irq_count, __ATOMIC_ACQUIRE);
        netsock_service();
        ++stat_rounds;
        /* Ainda há quadros no anel: outra passada, deixando outras tarefas
         * desta CPU rodarem antes. */
        if (e1000_rx_pending()) {
            task_yield();
            continue;
        }
        /* Acorda na interrupção ou no próximo tick (timers TCP). */
        __atomic_add_fetch(&task_waiting, 1, __ATOMIC_ACQ_REL);
        (void)task_block_on_if_u32_unchanged(NET_WAKE_KEY, &irq_count, seen,
                                             scheduler_ticks() + 1u);
        __atomic_sub_fetch(&task_waiting, 1, __ATOMIC_ACQ_REL);
    }
}

void net_thread_start(void)
{
    if (started) return;
    if (task_create(net_task, 0) < 0) return;
    started = 1;
    irq_line = e1000_irq_line();
    if (irq_line && irq_line != 0xFFu && ioapic_init() &&
        ioapic_route_pci_irq(irq_line, NET_VECTOR, lapic_id())) {
        irq_enabled = 1;
        e1000_irq_enable();
    }
}

void net_thread_stats(uint64_t *interrupts, uint64_t *rounds, int *enabled)
{
    *interrupts = stat_interrupts;
    *rounds = stat_rounds;
    *enabled = irq_enabled;
}
