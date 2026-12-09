#include <stdint.h>
#include "tlb.h"
#include "apic.h"
#include "memory.h"
#include "percpu.h"
#include "smp.h"

#define PAGE_ADDRESS 0x000ffffffffff000ull

/* Um pedido por vez (o iniciador segura o kernel lock). */
static volatile uint64_t request_space;
static volatile uint32_t request_kind;

static uint64_t read_cr3(void)
{
    uint64_t cr3;
    __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
    return cr3;
}

static void service(cpu_local_t *cpu)
{
    uint64_t space = __atomic_load_n(&request_space, __ATOMIC_ACQUIRE);
    uint64_t cr3 = read_cr3();
    if ((cr3 & PAGE_ADDRESS) == space) {
        if (request_kind == TLB_EVICT) {
            uint64_t kernel_space = memory_kernel_address_space();
            __asm__ volatile("mov %0, %%cr3" : : "r"(kernel_space) : "memory");
            cpu->active_space = kernel_space;
        } else {
            __asm__ volatile("mov %0, %%cr3" : : "r"(cr3) : "memory");
        }
    }
    __atomic_store_n(&cpu->tlb_pending, 0, __ATOMIC_RELEASE);
}

void tlb_poll(void)
{
    cpu_local_t *cpu = this_cpu();
    if (__atomic_load_n(&cpu->tlb_pending, __ATOMIC_ACQUIRE)) service(cpu);
}

void tlb_ipi_handler(void)
{
    cpu_local_t *cpu = this_cpu();
    ++cpu->ipis_received;
    tlb_poll();
    lapic_eoi();
}

void tlb_shootdown(uint64_t address_space, tlb_request_t request)
{
    unsigned int count = smp_cpu_count();
    if (count <= 1 || !address_space) return;
    uint64_t flags;
    __asm__ volatile("pushfq; popq %0; cli" : "=r"(flags) : : "memory");
    unsigned int self = cpu_current_index();
    request_kind = request;
    __atomic_store_n(&request_space, address_space, __ATOMIC_RELEASE);

    uint64_t targets = 0;
    for (unsigned int index = 0; index < count && index < 64; ++index) {
        cpu_local_t *cpu = cpu_local(index);
        if (index == self || !cpu->online || cpu->active_space != address_space) continue;
        /* CPU ociosa não toca memória de usuário, e ao sair do ócio o
         * escalonador escreve o CR3, o que limpa o TLB inteiro (o mapa do
         * kernel não usa páginas globais). Estável: mudar de tarefa exige o
         * kernel lock, que o iniciador segura. */
        if (cpu_running_task(cpu) == CPU_NO_TASK) continue;
        __atomic_store_n(&cpu->tlb_pending, 1, __ATOMIC_RELEASE);
        if (lapic_send_ipi_vector(cpu->apic_id, TLB_SHOOTDOWN_VECTOR))
            targets |= 1ull << index;
        else
            cpu->tlb_pending = 0;
    }
    for (unsigned int index = 0; targets; ++index) {
        if (!(targets & (1ull << index))) continue;
        while (__atomic_load_n(&cpu_local(index)->tlb_pending, __ATOMIC_ACQUIRE))
            __asm__ volatile("pause");
        targets &= ~(1ull << index);
    }
    if (flags & 0x200) __asm__ volatile("sti" : : : "memory");
}
