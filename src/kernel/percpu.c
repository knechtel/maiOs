#include <stdint.h>
#include "percpu.h"

extern uint64_t gdt[], gdt_end[];

#define IDLE_STACK_SIZE 16384u

static cpu_local_t cpus[MAIOS_MAX_CPUS];
/* Pilha do double fault (IST1): com a pilha do kernel inválida, relatar a falha
 * na mesma pilha viraria um triple fault, e a máquina reiniciaria sem aviso. */
#define FAULT_STACK_SIZE 8192u
static uint8_t fault_stacks[MAIOS_MAX_CPUS][FAULT_STACK_SIZE] __attribute__((aligned(16)));
static uint8_t idle_stacks[MAIOS_MAX_CPUS][IDLE_STACK_SIZE] __attribute__((aligned(16)));

static void tss_descriptor_set(uint64_t *descriptor, uint64_t base, uint32_t limit)
{
    uint64_t low = 0;
    low |= (uint64_t)(limit & 0xffffu);
    low |= (base & 0xffffffu) << 16;
    low |= (uint64_t)0x89u << 40; /* presente, TSS de 64 bits disponível */
    low |= (uint64_t)((limit >> 16) & 0x0fu) << 48;
    low |= ((base >> 24) & 0xffu) << 56;
    descriptor[0] = low;
    descriptor[1] = base >> 32;
}

void percpu_install(unsigned int index, uint64_t boot_stack_top)
{
    unsigned int slot = CPU_TSS_SELECTOR / 8u + 2u * index;
    if (index >= MAIOS_MAX_CPUS || gdt + slot + 2 > gdt_end) return;
    cpu_local_t *cpu = &cpus[index];
    cpu->index = index;
    cpu->boot_stack_top = boot_stack_top;
    cpu->idle_stack_top = (uint64_t)(uintptr_t)(idle_stacks[index] + IDLE_STACK_SIZE);
    cpu->switch_from = CPU_NO_TASK;
    uint64_t cr3;
    __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
    cpu->active_space = cr3 & 0x000ffffffffff000ull;
    cpu->tss.rsp0 = boot_stack_top;
    cpu->tss.ist1 = (uint64_t)(uintptr_t)(fault_stacks[index] + FAULT_STACK_SIZE);
    cpu->tss.iomap_base = sizeof(cpu->tss);
    tss_descriptor_set(&gdt[slot], (uint64_t)(uintptr_t)&cpu->tss, sizeof(cpu->tss) - 1);
    __asm__ volatile("ltr %0" : : "r"((uint16_t)(slot * 8u)) : "memory");
}

cpu_local_t *cpu_local(unsigned int index)
{
    return &cpus[index < MAIOS_MAX_CPUS ? index : 0];
}

void percpu_set_kernel_stack(uint64_t rsp0)
{
    cpu_local_t *cpu = this_cpu();
    cpu->tss.rsp0 = rsp0 ? rsp0 : cpu->boot_stack_top;
}
