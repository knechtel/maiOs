#include <stddef.h>
#include <stdint.h>
#include "smp.h"
#include "acpi.h"
#include "apic.h"
#include "scheduler.h"
#include "percpu.h"
#include "linux_compat.h"

/* Partida dos APs.
 *
 * O BSP copia o trampolim (src/arch/x86_64/ap_trampoline.s) para a memória
 * baixa e acorda um AP por vez com a sequência INIT / STARTUP / STARTUP do
 * SDM. Cada AP recebe uma pilha própria e o seu TSS (percpu.c), carrega a
 * mesma IDT do BSP, programa os MSRs de syscall, liga o LAPIC e o LAPIC
 * timer e fica em `hlt`: a cada tick o escalonador desta CPU procura
 * tarefas prontas (ver scheduler_tick). */

#define AP_TRAMPOLINE_BASE 0x8000u
#define AP_STACK_SIZE 32768u
#define MSR_EFER 0xC0000080u

extern uint8_t ap_trampoline_start[], ap_trampoline_end[];
extern uint8_t ap_gdt_pointer[], ap_cr3[], ap_efer[], ap_cpu_index[];
extern uint8_t ap_stack[], ap_entry[];
extern uint8_t gdt_descriptor[];
extern uint64_t pml4_table[];

static unsigned int cpu_count = 1;
static volatile unsigned int online_count = 1;
static uint64_t bsp_cr4;
static uint8_t ap_stacks[MAIOS_MAX_CPUS][AP_STACK_SIZE] __attribute__((aligned(16)));

static uint64_t read_msr(uint32_t msr)
{
    uint32_t low, high;
    __asm__ volatile("rdmsr" : "=a"(low), "=d"(high) : "c"(msr));
    return ((uint64_t)high << 32) | low;
}

/* Endereço, na cópia em memória baixa, de um campo do trampolim. */
static void *trampoline_field(uint8_t *symbol)
{
    return (void *)(uintptr_t)(AP_TRAMPOLINE_BASE + (uintptr_t)(symbol - ap_trampoline_start));
}

static void smp_ap_main(uint32_t index)
{
    /* O TSS primeiro: é por ele que cpu_current_index() reconhece esta CPU. */
    percpu_install(index, (uint64_t)(uintptr_t)(ap_stacks[index] + AP_STACK_SIZE));
    cpu_local_t *cpu = cpu_local(index);
    cpu->current_task = CPU_NO_TASK;
    scheduler_load_idt();
    __asm__ volatile("mov %0, %%cr4" : : "r"(bsp_cr4) : "memory");
    __asm__ volatile("fninit");
    linux_compat_cpu_init();
    lapic_init_ap();
    cpu->online = 1;
    __atomic_add_fetch(&online_count, 1, __ATOMIC_SEQ_CST);
    /* Com o timer ligado, cada tick roda o escalonador nesta CPU: ele pega
     * tarefas prontas e, sem nenhuma, volta para o laço ocioso. */
    if (timer_source() == TIMER_SOURCE_LAPIC) lapic_timer_start_local();
    for (;;) __asm__ volatile("sti; hlt" : : : "memory");
}

static int wait_online(unsigned int index, uint32_t microseconds)
{
    for (uint32_t waited = 0; waited < microseconds; waited += 100) {
        if (cpu_local(index)->online) return 1;
        pit_delay_us(100);
    }
    return cpu_local(index)->online != 0;
}

static int start_ap(unsigned int index)
{
    uint8_t *stack_top = ap_stacks[index] + AP_STACK_SIZE;
    *(volatile uint32_t *)trampoline_field(ap_cpu_index) = index;
    *(volatile uint64_t *)trampoline_field(ap_stack) = (uint64_t)(uintptr_t)stack_top;
    __asm__ volatile("mfence" : : : "memory");

    uint32_t apic_id = cpu_local(index)->apic_id;
    if (!lapic_send_init(apic_id)) return 0;
    pit_delay_us(10000);
    for (unsigned int attempt = 0; attempt < 2; ++attempt) {
        if (!lapic_send_startup(apic_id, (uint8_t)(AP_TRAMPOLINE_BASE >> 12))) return 0;
        if (wait_online(index, attempt ? 100000u : 1000u)) return 1;
    }
    return 0;
}

void smp_init(uint32_t boot_magic, uint32_t boot_info)
{
    uint32_t bsp_id = lapic_active() ? lapic_id() : 0;
    cpu_local(0)->apic_id = bsp_id;
    cpu_local(0)->online = 1;
    if (!lapic_active()) return;

    uint32_t ids[MAIOS_MAX_CPUS];
    unsigned int found = acpi_madt_cpus(boot_magic, boot_info, ids, MAIOS_MAX_CPUS);
    for (unsigned int i = 0; i < found && cpu_count < MAIOS_MAX_CPUS; ++i)
        if (ids[i] != bsp_id) cpu_local(cpu_count++)->apic_id = ids[i];
    if (cpu_count == 1) return;

    size_t size = (size_t)(ap_trampoline_end - ap_trampoline_start);
    if (size > 4096u) return;
    volatile uint8_t *low = (volatile uint8_t *)(uintptr_t)AP_TRAMPOLINE_BASE;
    for (size_t i = 0; i < size; ++i) low[i] = ap_trampoline_start[i];

    uint8_t *gdt_pointer = trampoline_field(ap_gdt_pointer);
    for (unsigned int i = 0; i < 6; ++i) gdt_pointer[i] = gdt_descriptor[i];
    *(volatile uint32_t *)trampoline_field(ap_cr3) = (uint32_t)(uintptr_t)pml4_table;
    *(volatile uint32_t *)trampoline_field(ap_efer) = (uint32_t)read_msr(MSR_EFER);
    *(volatile uint64_t *)trampoline_field(ap_entry) = (uint64_t)(uintptr_t)smp_ap_main;
    __asm__ volatile("mov %%cr4, %0" : "=r"(bsp_cr4));

    for (unsigned int index = 1; index < cpu_count; ++index)
        (void)start_ap(index);
}

unsigned int smp_cpu_count(void) { return cpu_count; }
unsigned int smp_online_count(void) { return online_count; }

uint32_t smp_cpu_apic_id(unsigned int index)
{
    return index < cpu_count ? cpu_local(index)->apic_id : 0;
}

int smp_cpu_online(unsigned int index)
{
    return index < cpu_count && cpu_local(index)->online;
}
