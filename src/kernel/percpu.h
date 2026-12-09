#ifndef MAIOS_PERCPU_H
#define MAIOS_PERCPU_H

#include <stdint.h>

/* Precisa bater com MAIOS_MAX_CPUS em src/arch/x86_64/boot.s, que reserva um
 * descritor de TSS na GDT para cada CPU. */
#define MAIOS_MAX_CPUS 64u

/* Valor de current_task numa CPU que ainda não roda tarefas (APs ociosos). */
#define CPU_NO_TASK 0xFFFFFFFFu

/* Seletor do TSS da CPU 0; a CPU i usa CPU_TSS_SELECTOR + 16 * i. */
#define CPU_TSS_SELECTOR 0x38u

typedef struct __attribute__((packed)) {
    uint32_t reserved0;
    uint64_t rsp0, rsp1, rsp2;
    uint64_t reserved1;
    uint64_t ist1, ist2, ist3, ist4, ist5, ist6, ist7;
    uint64_t reserved2;
    uint16_t reserved3;
    uint16_t iomap_base;
} x86_64_tss_t;

/* Estado que pertence a uma CPU, não a uma tarefa. O que pertence à tarefa
 * (área de syscall apontada pelo GS, FS/GS de usuário, pilha de kernel)
 * continua em task_t e é carregado na CPU pelo escalonador. */
typedef struct __attribute__((aligned(64))) {
    x86_64_tss_t tss;              /* rsp0 = pilha de kernel da tarefa atual */
    uint32_t index;
    uint32_t apic_id;
    volatile uint32_t online;
    uint32_t current_task;         /* tarefa rodando nesta CPU ou CPU_NO_TASK */
    uint32_t critical_depth;       /* scheduler_critical_enter aninhados */
    uint64_t critical_initial_flags;
    uint64_t boot_stack_top;       /* pilha própria da CPU (boot ou AP) */
    uint64_t idle_stack_top;       /* pilha do laço ocioso (sem tarefa) */
    /* Tarefa deixada no último tick: seu on_cpu só é zerado depois que a CPU
     * passa para a pilha da próxima (scheduler_switch_finish). */
    uint32_t switch_from;
    /* CR3 carregado nesta CPU (tlb.c decide a quem mandar shootdown). */
    volatile uint64_t active_space;
    /* Pedido de shootdown pendente para esta CPU (ver tlb.c). */
    volatile uint32_t tlb_pending;
    /* Estatísticas (comando `about`). */
    uint64_t context_switches;
    uint64_t busy_ticks, idle_ticks;
    volatile uint32_t halted;      /* tarefa esperando em kernel_lock_wait_interrupt */
    uint64_t ipis_received;
    uint64_t lock_wait_cycles;     /* TSC gasto esperando o kernel lock */
    /* Estado de FPU/SSE do contexto interrompido enquanto o tick chama código
     * que pode usar registradores xmm (ver scheduler_tick). */
    uint8_t fpu_scratch[512] __attribute__((aligned(16)));
} cpu_local_t;

/* Instala o TSS da CPU `index` na GDT e o carrega (ltr) na CPU que chama.
 * A partir daí cpu_current_index() identifica esta CPU. */
void percpu_install(unsigned int index, uint64_t boot_stack_top);

/* Índice da CPU que executa a chamada, lido do registrador TR. Com IF=1 a
 * tarefa pode migrar logo depois; quem precisa de um valor estável desliga
 * as interrupções ou segura o kernel lock. */
static inline unsigned int cpu_current_index(void)
{
    uint16_t selector;
    __asm__ volatile("str %0" : "=r"(selector));
    if (selector < CPU_TSS_SELECTOR) return 0;
    unsigned int index = (selector - CPU_TSS_SELECTOR) / 16u;
    return index < MAIOS_MAX_CPUS ? index : 0;
}

cpu_local_t *cpu_local(unsigned int index);

static inline cpu_local_t *this_cpu(void)
{
    return cpu_local(cpu_current_index());
}

/* Tarefa em execução numa CPU (estável só com o kernel lock). */
static inline uint32_t cpu_running_task(const cpu_local_t *cpu)
{
    return cpu->current_task;
}

/* Pilha usada pela CPU atual ao entrar no kernel vindo do ring 3. */
void percpu_set_kernel_stack(uint64_t rsp0);

#endif
