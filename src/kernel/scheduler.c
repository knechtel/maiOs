#include <stdint.h>
#include "scheduler.h"
#include "linux_compat.h"
#include "memory.h"
#include "apic.h"
#include "klock.h"
#include "percpu.h"
#include "smp.h"
#include "tlb.h"
#include "fslock.h"


#define STACK_SIZE 1048576
#define TASK_UNUSED 0
#define TASK_READY 1
#define TASK_RUNNING 2
#define TASK_BLOCKED 3
#define TASK_EXITED 4
#define TASK_MAIN 0

typedef struct {
    uint64_t *stack;
    task_entry_t entry;
    void *argument;
    uint8_t state;
    uint8_t linux_user;
    uint8_t interruptible; /* a espera atual pode ser cortada por um sinal */
    uint64_t wait_key, fs_base, gs_base, kernel_gs_base, kernel_stack_top, address_space;
    uint64_t wait_deadline;
    uint32_t lock_depth;   /* profundidade do kernel lock ao sair da CPU */
    /* 1 enquanto alguma CPU executa (ou ainda está saindo da pilha de) esta
     * tarefa: nenhuma outra CPU a escolhe e o slot não é reaproveitado. */
    volatile uint8_t on_cpu;
    uint8_t fpu_state[512] __attribute__((aligned(16)));
    uint64_t storage[STACK_SIZE / sizeof(uint64_t)];
} task_t;

static task_t tasks[MAIOS_TASK_LIMIT];
uint32_t process_cpu_ticks[MAIOS_TASK_LIMIT];
uint32_t task_cpu_ticks[MAIOS_TASK_LIMIT];
static uint8_t slot_held[MAIOS_TASK_LIMIT];
static uint8_t linux_file_groups[MAIOS_TASK_LIMIT];
static uint8_t linux_file_group_refs[MAIOS_TASK_LIMIT];
static unsigned int next_id = 1;
/* Estado por CPU (percpu.h). Ler current_task só é estável com IF=0 ou com o
 * kernel lock: com IF=1 a tarefa pode ser preemptada e migrar entre o cálculo
 * de this_cpu() e a leitura do campo. */
#define current_task (this_cpu()->current_task)
#define critical_depth (this_cpu()->critical_depth)
#define critical_initial_flags (this_cpu()->critical_initial_flags)

static inline uint64_t irq_save(void)
{
    uint64_t flags;
    __asm__ volatile("pushfq; popq %0; cli" : "=r"(flags) : : "memory");
    return flags;
}

static inline void irq_restore(uint64_t flags)
{
    if (flags & 0x200) __asm__ volatile("sti" : : : "memory");
}
/* Relógio do escalonador em ticks de SCHEDULER_HZ. Vem do TSC quando ele foi
 * calibrado (tsc_per_tick != 0); `timer_ticks` guarda o maior valor já visto,
 * para que o relógio nunca volte mesmo se os TSCs das CPUs diferirem um
 * pouco. Sem TSC, o BSP incrementa timer_ticks a cada interrupção. */
static uint64_t timer_ticks;
static uint64_t tsc_base, tsc_per_tick;
/* Último tick cujos prazos já foram processados (com o kernel lock). */
static uint64_t deadlines_done;
static uint8_t initial_fpu_state[512] __attribute__((aligned(16)));

typedef struct __attribute__((packed)) {
    uint16_t offset_low;
    uint16_t selector;
    uint8_t ist;
    uint8_t attributes;
    uint16_t offset_middle;
    uint32_t offset_high;
    uint32_t reserved;
} idt_entry_t;

typedef struct __attribute__((packed)) {
    uint16_t limit;
    uint64_t base;
} idt_pointer_t;

static idt_entry_t idt[256];
extern void irq0_stub(void);
extern void yield_stub(void);
extern void interrupt_ignore_stub(void);
extern void resched_ipi_stub(void);
extern void tlb_ipi_stub(void);
extern void virtio_blk_irq_stub(void);
extern void net_irq_stub(void);
extern void *linux_exception_stub_table[];
extern uint8_t kernel_stack_top[];
extern void linux_scheduler_set_context(uint64_t fs_base, uint64_t gs_base,
                                       uint64_t kernel_gs_base,
                                       uint64_t kernel_stack);
extern void linux_timer_tick(uint64_t ticks);

#define MSR_FS_BASE 0xC0000100u
#define MSR_GS_BASE 0xC0000101u
#define MSR_KERNEL_GS_BASE 0xC0000102u

static uint64_t read_msr(uint32_t msr)
{
    uint32_t low, high;
    __asm__ volatile("rdmsr" : "=a"(low), "=d"(high) : "c"(msr));
    return ((uint64_t)high << 32) | low;
}

static void idt_set_gate(unsigned int vector, void (*entry)(void), uint8_t attributes)
{
    uint64_t address = (uint64_t)(uintptr_t)entry;
    idt[vector].offset_low = (uint16_t)address;
    idt[vector].selector = 0x18;
    idt[vector].ist = 0;
    idt[vector].attributes = attributes;
    idt[vector].offset_middle = (uint16_t)(address >> 16);
    idt[vector].offset_high = (uint32_t)(address >> 32);
    idt[vector].reserved = 0;
}

static void task_bootstrap(void)
{
    uint64_t flags = irq_save();
    task_t *task = &tasks[current_task];
    irq_restore(flags);
    task->entry(task->argument);
    task->state = TASK_UNUSED;
    task_yield();
    for (;;) kernel_lock_wait_interrupt();
}

void scheduler_load_idt(void)
{
    idt_pointer_t pointer = { sizeof(idt) - 1, (uint64_t)(uintptr_t)idt };
    __asm__ volatile("lidt %0" : : "m"(pointer));
}

void scheduler_init(void)
{
    task_linux_files_reset();
    idt_set_gate(TIMER_VECTOR, irq0_stub, 0x8E);
    for (unsigned int vector = PIC_SPURIOUS_FIRST; vector <= PIC_SPURIOUS_LAST; ++vector)
        idt_set_gate(vector, interrupt_ignore_stub, 0x8E);
    idt_set_gate(0x30, yield_stub, 0x8E);
    idt_set_gate(RESCHEDULE_VECTOR, resched_ipi_stub, 0x8E);
    idt_set_gate(TLB_SHOOTDOWN_VECTOR, tlb_ipi_stub, 0x8E);
    idt_set_gate(VIRTIO_BLK_VECTOR, virtio_blk_irq_stub, 0x8E);
    idt_set_gate(NET_VECTOR, net_irq_stub, 0x8E);
    idt_set_gate(LAPIC_SPURIOUS_VECTOR, interrupt_ignore_stub, 0x8E);
    for (unsigned int vector = 0; vector < 32; ++vector)
        idt_set_gate(vector, (void (*)(void))linux_exception_stub_table[vector], 0x8E);
    idt[8].ist = 1; /* double fault: pilha própria (percpu.c) */
    linux_compat_init();
    __asm__ volatile("fninit; fxsave %0" : "=m"(initial_fpu_state));
    for (unsigned int i = 0; i < MAIOS_TASK_LIMIT; ++i)
        for (unsigned int j = 0; j < sizeof(initial_fpu_state); ++j)
            tasks[i].fpu_state[j] = initial_fpu_state[j];
    scheduler_load_idt();

    /* LAPIC timer periódico; o PIT (IRQ0) só entra se não houver LAPIC. */
    timer_init(SCHEDULER_HZ);
    if (tsc_frequency()) {
        tsc_base = __builtin_ia32_rdtsc();
        tsc_per_tick = tsc_frequency() / SCHEDULER_HZ;
    }
    tasks[TASK_MAIN].state = TASK_RUNNING;
    tasks[TASK_MAIN].kernel_stack_top = (uint64_t)(uintptr_t)kernel_stack_top;
    tasks[TASK_MAIN].address_space = memory_current_address_space();
    tasks[TASK_MAIN].fs_base = read_msr(MSR_FS_BASE);
    tasks[TASK_MAIN].gs_base = read_msr(MSR_GS_BASE);
    tasks[TASK_MAIN].kernel_gs_base = read_msr(MSR_KERNEL_GS_BASE);
    tasks[TASK_MAIN].on_cpu = 1;
    current_task = TASK_MAIN;
    /* A tarefa 0 é código de kernel: a partir daqui ela segura o kernel lock
     * (ver klock.h) e só o solta ao esperar ou descer para o modo usuário. */
    kernel_lock_acquire();
    __asm__ volatile("sti" : : : "memory");
}

/* ---- IPIs de reescalonamento ---------------------------------------------- */

static void send_reschedule(unsigned int cpu)
{
    lapic_send_ipi_vector(cpu_local(cpu)->apic_id, RESCHEDULE_VECTOR);
}

/* Uma tarefa ficou pronta: acorda uma CPU ociosa (se houver) para pegá-la já,
 * em vez de esperar o próximo tick dela. Chamar com o kernel lock. */
static void kick_idle_cpu(void)
{
    unsigned int count = smp_cpu_count();
    if (count <= 1 || timer_source() != TIMER_SOURCE_LAPIC) return;
    unsigned int self = cpu_current_index();
    for (unsigned int cpu = 0; cpu < count; ++cpu) {
        const cpu_local_t *local = cpu_local(cpu);
        if (cpu == self || !local->online || cpu_running_task(local) != CPU_NO_TASK) continue;
        send_reschedule(cpu);
        return;
    }
}

/* A tarefa `id` foi encerrada: se outra CPU a executa, manda-a reescalonar
 * para que a abandone já. Chamar com o kernel lock. */
static void kick_cpu_running(unsigned int id)
{
    unsigned int count = smp_cpu_count();
    if (count <= 1 || timer_source() != TIMER_SOURCE_LAPIC) return;
    unsigned int self = cpu_current_index();
    for (unsigned int cpu = 0; cpu < count; ++cpu)
        if (cpu != self && cpu_local(cpu)->online && cpu_running_task(cpu_local(cpu)) == id)
            send_reschedule(cpu);
}

int task_create(task_entry_t entry, void *argument)
{
    if (!entry) return -1;
    uint64_t flags = kernel_lock_irqsave();
    int id = -1;
    for (unsigned int i = 1; i < MAIOS_TASK_LIMIT; ++i) {
        if (tasks[i].state == TASK_UNUSED && !tasks[i].on_cpu) {
            task_t *task = &tasks[i];
            uint64_t *sp = task->storage + STACK_SIZE / sizeof(uint64_t) - 1;
            uint64_t initial_rsp = (uint64_t)(uintptr_t)sp;
            *--sp = 0x10;                     /* kernel data selector */
            *--sp = initial_rsp;              /* bootstrap stack, ABI aligned */
            *--sp = 0x202;                    /* RFLAGS with interrupts enabled */
            *--sp = 0x18;                     /* 64-bit kernel code selector */
            *--sp = (uint64_t)(uintptr_t)task_bootstrap;
            for (unsigned int n = 0; n < 15; ++n) *--sp = 0;
            task->stack = sp;
            task->entry = entry;
            task->argument = argument;
            task->linux_user = 0;
            task->interruptible = 0;
            task->wait_key = 0;
            task->wait_deadline = 0;
            task->lock_depth = 1; /* tarefa de kernel: nasce com o kernel lock */
            task->fs_base = task->gs_base = task->kernel_gs_base = 0;
            task->kernel_stack_top = (uint64_t)(uintptr_t)kernel_stack_top;
            task->address_space = memory_kernel_address_space();
            for (unsigned int n = 0; n < sizeof(initial_fpu_state); ++n)
                task->fpu_state[n] = initial_fpu_state[n];
            task->state = TASK_READY;
            id = (int)next_id++;
            kick_idle_cpu();
            break;
        }
    }
    kernel_lock_irqrestore(flags);
    return id;
}

int task_create_linux_user(unsigned int slot, const uint64_t registers[15], uint64_t rip,
                           uint64_t rsp, uint64_t rflags,
                           uint64_t fs_base, uint64_t gs_base,
                           uint64_t kernel_gs_base, uint64_t linux_kernel_stack,
                           uint64_t address_space)
{
    if (!registers || !linux_kernel_stack || !address_space) return -1;
    uint64_t flags = kernel_lock_irqsave();
    int id = -1;
    if (task_slot_available(slot)) {
        unsigned int group;
        for (group = 0; group < MAIOS_TASK_LIMIT; ++group)
            if (!linux_file_group_refs[group]) break;
        if (group == MAIOS_TASK_LIMIT) goto done;
        task_t *task = &tasks[slot];
        uint64_t *sp = task->storage + STACK_SIZE / sizeof(uint64_t);
        *--sp = 0x2b; *--sp = rsp; *--sp = rflags | 0x200;
        *--sp = 0x33; *--sp = rip;
        for (unsigned int n = 15; n > 0; --n) *--sp = registers[n - 1];
        task->stack = sp;
        task->linux_user = 1;
        task->interruptible = 0;
        task->wait_key = 0;
        task->wait_deadline = 0;
        task->lock_depth = 0;
        task->fs_base = fs_base;
        task->gs_base = gs_base;
        task->kernel_gs_base = kernel_gs_base;
        task->kernel_stack_top = linux_kernel_stack;
        task->address_space = address_space;
        linux_file_groups[slot] = (uint8_t)group;
        linux_file_group_refs[group] = 1;
        __asm__ volatile("fxsave %0" : "=m"(tasks[current_task].fpu_state));
        for (unsigned int n = 0; n < sizeof(initial_fpu_state); ++n)
            task->fpu_state[n] = tasks[current_task].fpu_state[n];
        task->state = TASK_READY;
        id = (int)slot;
        kick_idle_cpu();
    }
done:
    if (id < 0) {
        /* Every Linux thread is a task; say so instead of failing silently. */
        extern void maios_linux_console_write(const char *text, size_t length);
        static unsigned int reported;
        static const char message[] = "maiOS: limite de tarefas atingido (MAIOS_TASK_LIMIT)\n";
        if (reported++ < 4) maios_linux_console_write(message, sizeof(message) - 1);
    }
    kernel_lock_irqrestore(flags);
    return id;
}

unsigned int task_current_id(void)
{
    uint64_t flags = irq_save();
    unsigned int id = current_task;
    irq_restore(flags);
    return id;
}
unsigned int task_linux_files_group(unsigned int task)
{
    if (task >= MAIOS_TASK_LIMIT) return MAIOS_TASK_LIMIT;
    unsigned int group = linux_file_groups[task];
    if (group >= MAIOS_TASK_LIMIT || !linux_file_group_refs[group]) return MAIOS_TASK_LIMIT;
    return group;
}
void task_linux_files_clone(unsigned int parent, unsigned int child, int share)
{
    if (parent >= MAIOS_TASK_LIMIT || child >= MAIOS_TASK_LIMIT) return;
    unsigned int parent_group = task_linux_files_group(parent);
    unsigned int child_group = task_linux_files_group(child);
    if (parent_group >= MAIOS_TASK_LIMIT || child_group >= MAIOS_TASK_LIMIT) return;
    if (!share) return;
    if (linux_file_group_refs[child_group]) --linux_file_group_refs[child_group];
    linux_file_groups[child] = (uint8_t)parent_group;
    if (linux_file_group_refs[parent_group] != UINT8_MAX)
        ++linux_file_group_refs[parent_group];
}
int task_linux_files_exit(unsigned int task, unsigned int *group)
{
    if (task >= MAIOS_TASK_LIMIT) return 1;
    unsigned int id = task_linux_files_group(task);
    if (id >= MAIOS_TASK_LIMIT) return 1;
    if (group) *group = id;
    linux_file_groups[task] = 0xffu;
    if (linux_file_group_refs[id]) --linux_file_group_refs[id];
    return linux_file_group_refs[id] == 0;
}
void task_linux_files_reset(void)
{
    for (unsigned int i = 0; i < MAIOS_TASK_LIMIT; ++i) {
        linux_file_groups[i] = 0xffu;
        linux_file_group_refs[i] = 0;
    }
    /* Linux ELF applications may run on a dedicated kernel task while the
     * desktop remains on task 0. Give the invoking task its own fd group. */
    if (current_task < MAIOS_TASK_LIMIT) {
        linux_file_groups[current_task] = 0;
        linux_file_group_refs[0] = 1;
    }
}
void task_set_current_kernel_stack(uint64_t top)
{
    if (!top) return;
    uint64_t flags = irq_save();
    tasks[current_task].kernel_stack_top = top;
    irq_restore(flags);
}
void task_set_current_address_space(uint64_t address_space)
{
    if (!address_space) return;
    /* Com o lock: pick_next() de outras CPUs lê este campo para não rodar
     * duas tarefas do mesmo espaço de endereçamento ao mesmo tempo. */
    uint64_t flags = kernel_lock_irqsave();
    tasks[current_task].address_space = address_space;
    kernel_lock_irqrestore(flags);
}
void task_set_current_cpu_context(uint64_t fs_base, uint64_t gs_base,
                                 uint64_t kernel_gs_base)
{
    uint64_t flags = irq_save();
    task_t *task = &tasks[current_task];
    task->fs_base = fs_base;
    task->gs_base = gs_base;
    task->kernel_gs_base = kernel_gs_base;
    irq_restore(flags);
}
int task_slot_available(unsigned int id)
{
    return id > 0 && id < MAIOS_TASK_LIMIT && tasks[id].state == TASK_UNUSED &&
           !tasks[id].on_cpu && !slot_held[id];
}
void task_hold_slot(unsigned int id, int held)
{
    if (id < MAIOS_TASK_LIMIT) slot_held[id] = held != 0;
}
int task_is_linux_user(void)
{
    uint64_t flags = irq_save();
    int linux_user = tasks[current_task].linux_user != 0;
    irq_restore(flags);
    return linux_user;
}

void task_block_on(uint64_t key)
{
    if (!key) return;
    uint64_t flags = kernel_lock_irqsave();
    tasks[current_task].wait_key = key;
    tasks[current_task].state = TASK_BLOCKED;
    kernel_lock_irqrestore(flags);
    task_yield();
}

int task_block_on_if_unchanged(uint64_t key, volatile uint64_t *generation,
                               uint64_t observed_generation)
{
    if (!key || !generation) return 0;
    uint64_t flags = kernel_lock_irqsave();
    if (*generation != observed_generation) {
        kernel_lock_irqrestore(flags);
        return 0;
    }
    tasks[current_task].wait_key = key;
    tasks[current_task].state = TASK_BLOCKED;
    kernel_lock_irqrestore(flags);
    task_yield();
    return 1;
}

int task_block_on_if_u32_unchanged(uint64_t key, volatile uint32_t *value,
                                   uint32_t expected_value, uint64_t deadline)
{
    if (!key || !value) return 0;
    uint64_t flags = kernel_lock_irqsave();
    if (*value != expected_value) {
        kernel_lock_irqrestore(flags);
        return 0;
    }
    if (deadline <= scheduler_ticks()) {
        kernel_lock_irqrestore(flags);
        return -1;
    }
    task_t *task = &tasks[current_task];
    task->wait_key = key;
    task->wait_deadline = deadline;
    task->state = TASK_BLOCKED;
    kernel_lock_irqrestore(flags);
    task_yield();
    /* task_wake_key zera chave e prazo; o prazo vencido zera só a chave. A
     * tarefa 0 também volta sem nenhum dos dois (rede de segurança do BSP em
     * select_task): isso é um acordar espúrio, não um timeout. Antes ele virava
     * ETIMEDOUT numa espera sem prazo, e o pthread_cond_wait do Ruby abortava
     * ("[BUG] pthread_cond_wait: ETIMEDOUT" no gem install). */
    flags = kernel_lock_irqsave();
    int result;
    if (!task->wait_deadline) result = 1;
    else if (!task->wait_key || scheduler_ticks() >= deadline) result = -1;
    else result = 2;
    task->wait_key = 0;
    task->wait_deadline = 0;
    kernel_lock_irqrestore(flags);
    return result;
}

unsigned int task_wake_key(uint64_t key, unsigned int maximum)
{
    unsigned int woke = 0;
    if (!key || !maximum) return 0;
    uint64_t flags = kernel_lock_irqsave();
    for (unsigned int i = 0; i < MAIOS_TASK_LIMIT && woke < maximum; ++i) {
        if (tasks[i].state == TASK_BLOCKED && tasks[i].wait_key == key) {
            tasks[i].wait_key = 0;
            tasks[i].wait_deadline = 0;
            tasks[i].state = TASK_READY;
            ++woke;
        }
    }
    if (woke) kick_idle_cpu();
    kernel_lock_irqrestore(flags);
    return woke;
}

void task_set_interruptible(int interruptible)
{
    uint64_t flags = irq_save();
    tasks[current_task].interruptible = interruptible != 0;
    irq_restore(flags);
}

void task_interrupt(unsigned int id)
{
    if (id >= MAIOS_TASK_LIMIT) return;
    uint64_t flags = kernel_lock_irqsave();
    task_t *task = &tasks[id];
    if (task->state == TASK_BLOCKED && task->interruptible) {
        /* A chave e o prazo ficam: quem dormia vê uma retomada espúria, não um
         * evento nem um timeout (ver task_block_on_if_u32_unchanged). */
        task->state = TASK_READY;
        kick_idle_cpu();
    } else if (task->on_cpu) {
        kick_cpu_running(id);
    }
    kernel_lock_irqrestore(flags);
}

void task_mark_exited(unsigned int id, int waitable)
{
    if (id == TASK_MAIN || id >= MAIOS_TASK_LIMIT) return;
    uint64_t flags = kernel_lock_irqsave();
    task_t *task = &tasks[id];
    task->state = waitable ? TASK_EXITED : TASK_UNUSED;
    task->wait_key = 0;
    task->wait_deadline = 0;
    if (!waitable) {
        task->linux_user = 0;
        task->address_space = 0;
    }
    if (task->on_cpu) kick_cpu_running(id);
    kernel_lock_irqrestore(flags);
}

void task_reap(unsigned int id)
{
    if (id == TASK_MAIN || id >= MAIOS_TASK_LIMIT) return;
    uint64_t flags = kernel_lock_irqsave();
    if (tasks[id].state == TASK_EXITED) {
        tasks[id].state = TASK_UNUSED;
        tasks[id].linux_user = 0;
        tasks[id].wait_key = 0;
        tasks[id].address_space = 0;
    }
    kernel_lock_irqrestore(flags);
}

void task_kill_linux_threads(void)
{
    uint64_t flags = kernel_lock_irqsave();
    /* Uma thread no meio de uma operação de arquivos (que solta o kernel
     * lock enquanto espera o disco) segura o fs lock: matá-la ali deixaria o
     * lock preso para sempre. Com o lock nas mãos de quem mata, nenhuma
     * vítima o segura. */
    kernel_lock_irqrestore(flags);
    fs_lock_enter();
    flags = kernel_lock_irqsave();
    for (unsigned int i = 1; i < MAIOS_TASK_LIMIT; ++i) {
        if (!tasks[i].linux_user) continue;
        tasks[i].state = TASK_UNUSED;
        tasks[i].linux_user = 0;
        tasks[i].wait_key = 0;
        if (tasks[i].on_cpu) kick_cpu_running(i);
    }
    kernel_lock_irqrestore(flags);
    fs_lock_leave();
}

void task_exit_if_killed(void)
{
    uint64_t flags = kernel_lock_irqsave();
    unsigned int id = current_task;
    int killed = id < MAIOS_TASK_LIMIT && id != TASK_MAIN &&
                 (tasks[id].state == TASK_UNUSED || tasks[id].state == TASK_EXITED);
    kernel_lock_irqrestore(flags);
    /* O escalonador nunca volta a escolher uma tarefa UNUSED/EXITED. */
    if (killed) for (;;) task_yield();
}

void task_yield(void)
{
    __asm__ volatile("int $0x30" : : : "memory");
}

void task_sleep_one_tick(void)
{
    uint64_t flags = kernel_lock_irqsave();
    task_t *task = &tasks[current_task];
    task->wait_key = 0;
    task->wait_deadline = scheduler_ticks() + 1;
    task->state = TASK_BLOCKED;
    task_yield();
    kernel_lock_irqrestore(flags);
}

/* Seção crítica com interrupções ligadas: segura o kernel lock e impede a
 * preempção (scheduler_tick não troca de tarefa enquanto critical_depth > 0). */
void scheduler_critical_enter(void)
{
    uint64_t flags = kernel_lock_irqsave();
    if (critical_depth++ == 0) critical_initial_flags = flags;
    if (flags & 0x200) __asm__ volatile("sti" : : : "memory");
}

void scheduler_critical_leave(void)
{
    /* Só desliga interrupções: a referência ao lock a soltar é a que
     * scheduler_critical_enter() pegou. (Pegar o lock aqui de novo deixava
     * uma referência sobrando a cada par enter/leave.) */
    uint64_t flags = irq_save();
    if (!critical_depth) {
        if (flags & 0x200) __asm__ volatile("sti" : : : "memory");
        return;
    }
    uint64_t initial = critical_initial_flags;
    unsigned int depth = --critical_depth;
    kernel_lock_release();
    if (depth == 0 && (initial & 0x200))
        __asm__ volatile("sti" : : : "memory");
    else if (depth != 0 && (flags & 0x200))
        __asm__ volatile("sti" : : : "memory");
}

char task_run_state(unsigned int id)
{
    if (id >= MAIOS_TASK_LIMIT || tasks[id].state == TASK_UNUSED) return 0;
    return tasks[id].state == TASK_READY || tasks[id].state == TASK_RUNNING ? 'R' : 'S';
}

uint64_t task_address_space(unsigned int id)
{
    return id < MAIOS_TASK_LIMIT && tasks[id].state != TASK_UNUSED ? tasks[id].address_space : 0;
}

uint64_t scheduler_tsc_hz(void) { return tsc_per_tick * SCHEDULER_HZ; }

unsigned int task_count(void)
{
    unsigned int count = 0;
    uint64_t flags = kernel_lock_irqsave();
    for (unsigned int i = 1; i < MAIOS_TASK_LIMIT; ++i)
        if (tasks[i].state != TASK_UNUSED) ++count;
    kernel_lock_irqrestore(flags);
    return count;
}

uint64_t scheduler_ticks(void)
{
    uint64_t seen = __atomic_load_n(&timer_ticks, __ATOMIC_RELAXED);
    if (!tsc_per_tick) return seen;
    uint64_t now = (__builtin_ia32_rdtsc() - tsc_base) / tsc_per_tick;
    while (now > seen &&
           !__atomic_compare_exchange_n(&timer_ticks, &seen, now, 1,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
    return now > seen ? now : seen;
}

uint64_t scheduler_time_ns(void)
{
    if (!tsc_per_tick) return scheduler_ticks() * (1000000000u / SCHEDULER_HZ);
    static uint64_t last_ns;
    uint64_t hz = tsc_per_tick * SCHEDULER_HZ;
    uint64_t delta = __builtin_ia32_rdtsc() - tsc_base;
    uint64_t ns = delta / hz * 1000000000u + delta % hz * 1000000000u / hz;
    /* Nunca volta, mesmo se os TSCs das CPUs diferirem um pouco. */
    uint64_t seen = __atomic_load_n(&last_ns, __ATOMIC_RELAXED);
    while (ns > seen &&
           !__atomic_compare_exchange_n(&last_ns, &seen, ns, 1,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
    return ns > seen ? ns : seen;
}

int scheduler_can_block(void)
{
    uint64_t flags = irq_save();
    int can = (tsc_per_tick || timer_ticks) ? 1 : 0;
    if (current_task >= MAIOS_TASK_LIMIT) can = 0;
    irq_restore(flags);
    return can;
}

/* ---- Evento de E/S -------------------------------------------------------
 * Um contador global que muda sempre que algo que poll/epoll/read podem
 * esperar muda (dado num pipe ou socket, eventfd, pacote recebido...). Quem
 * espera guarda o valor, confere o que quer e dorme se nada mudou; quem
 * produz incrementa e acorda todos os que esperam. */
#define IO_EVENT_KEY 0x494f455600000001ull /* "IOEV" */
static volatile uint32_t io_generation;
static volatile uint32_t io_waiters;

uint32_t io_event_generation(void)
{
    return __atomic_load_n(&io_generation, __ATOMIC_ACQUIRE);
}

void io_event_signal(void)
{
    __atomic_add_fetch(&io_generation, 1, __ATOMIC_ACQ_REL);
    if (__atomic_load_n(&io_waiters, __ATOMIC_ACQUIRE))
        (void)task_wake_key(IO_EVENT_KEY, MAIOS_TASK_LIMIT);
}

/* Estatísticas: esperas que terminaram por evento e por prazo. */
static uint64_t io_stat_woken, io_stat_timeout, io_stat_immediate;

void io_event_stats(uint64_t *woken, uint64_t *timed_out)
{
    *woken = io_stat_woken + io_stat_immediate;
    *timed_out = io_stat_timeout;
}

int io_event_wait(uint32_t seen, uint64_t deadline)
{
    __atomic_add_fetch(&io_waiters, 1, __ATOMIC_ACQ_REL);
    task_set_interruptible(1);
    int result = task_block_on_if_u32_unchanged(IO_EVENT_KEY, &io_generation, seen, deadline);
    task_set_interruptible(0);
    __atomic_sub_fetch(&io_waiters, 1, __ATOMIC_ACQ_REL);
    if (result > 0) ++io_stat_woken;
    else if (result < 0) ++io_stat_timeout;
    else ++io_stat_immediate;
    return result;
}

uint64_t scheduler_critical_suspend(void)
{
    uint64_t flags = irq_save();
    uint64_t saved = ((uint64_t)critical_depth << 32) | (uint32_t)critical_initial_flags;
    critical_depth = 0;
    irq_restore(flags);
    return saved;
}

void scheduler_critical_resume(uint64_t saved)
{
    uint64_t flags = irq_save();
    critical_depth = (uint32_t)(saved >> 32);
    critical_initial_flags = (uint32_t)saved;
    irq_restore(flags);
}

/* ---- Troca de tarefa ----------------------------------------------------- */

/* Daqui em diante o estado por CPU é acessado explicitamente via `cpu->`. */
#undef current_task
#undef critical_depth
#undef critical_initial_flags

/* Laço da CPU sem tarefa. Não segura o kernel lock. */
static void cpu_idle_loop(void)
{
    for (;;) __asm__ volatile("sti; hlt" : : : "memory");
}

/* Quadro de interrupção novo, no topo da pilha ociosa da CPU, que retoma
 * cpu_idle_loop(). O contexto ocioso não tem estado a preservar. */
static uint64_t *idle_frame(const cpu_local_t *cpu)
{
    uint64_t *sp = (uint64_t *)(uintptr_t)cpu->idle_stack_top;
    uint64_t top = (uint64_t)(uintptr_t)sp;
    *--sp = 0x10;                              /* SS */
    *--sp = top;                               /* RSP */
    *--sp = 0x202;                             /* RFLAGS: IF */
    *--sp = 0x18;                              /* CS */
    *--sp = (uint64_t)(uintptr_t)cpu_idle_loop; /* RIP */
    for (unsigned int n = 0; n < 15; ++n) *--sp = 0;
    return sp;
}

static unsigned int pick_next(const cpu_local_t *cpu, unsigned int previous,
                              uint64_t hardware_irq)
{
    unsigned int start = previous < MAIOS_TASK_LIMIT ? previous : cpu->index;
    for (unsigned int step = 1; step <= MAIOS_TASK_LIMIT; ++step) {
        unsigned int id = (start + step) % MAIOS_TASK_LIMIT;
        const task_t *task = &tasks[id];
        if (task->state != TASK_READY) continue;
        if (task->on_cpu && id != previous) continue;
        return id;
    }
    /* Rede de segurança herdada do escalonador de uma CPU: sem nada pronto, o
     * BSP retoma a tarefa 0 mesmo bloqueada (acordar espúrio), para esperas
     * sem quem as acorde. Agora só no tick de hardware, e só se a tarefa 0
     * não estiver em outra CPU; no task_yield o BSP fica ocioso até o tick. */
    const task_t *main_task = &tasks[TASK_MAIN];
    if (cpu->index == 0 && hardware_irq &&
        (main_task->state == TASK_BLOCKED || main_task->state == TASK_READY) &&
        (!main_task->on_cpu || previous == TASK_MAIN))
        return TASK_MAIN;
    return CPU_NO_TASK;
}

/* Prazos vencidos (timers POSIX e tarefas dormindo), com o kernel lock. */
static void wake_expired_tasks(uint64_t now)
{
    linux_timer_tick(now);
    unsigned int woke = 0;
    for (unsigned int i = 0; i < MAIOS_TASK_LIMIT; ++i) {
        task_t *task = &tasks[i];
        if (task->state == TASK_BLOCKED && task->wait_deadline &&
            task->wait_deadline <= now) {
            task->wait_key = 0;
            task->state = TASK_READY;
            ++woke;
        }
    }
    if (woke) kick_idle_cpu();
}

/* Chamado pelos stubs de interrupção com IF=0, na pilha da tarefa
 * interrompida.
 *
 * Tick de hardware: tenta pegar o kernel lock; se outra CPU o segura, a
 * tarefa atual simplesmente continua (tipicamente código de usuário).
 * task_yield(): espera pelo lock, porque quem cede a CPU pode ter acabado
 * de se marcar como bloqueado.
 *
 * Ao trocar, a profundidade do lock passa da tarefa que sai para a que entra
 * (o lock acompanha a tarefa como o IF), e a tarefa que sai continua com
 * on_cpu = 1 até scheduler_switch_finish(), já na pilha da próxima. */
uint64_t *scheduler_tick(uint64_t *saved_stack, uint64_t hardware_irq)
{
    cpu_local_t *cpu = this_cpu();
    cpu->switch_from = CPU_NO_TASK;
    /* Lido antes de zerar: o tick que acorda um `hlt` conta como ocioso. */
    uint32_t was_halted = cpu->halted;
    cpu->halted = 0; /* a tarefa pode trocar; quem dorme marca de novo */
    if (hardware_irq == 2) {
        /* IPI de reescalonamento: se o lock está ocupado, pede para ser
         * cutucado de novo quando ele for solto e tenta mais uma vez (o
         * dono pode ter soltado entre as duas tentativas). */
        ++cpu->ipis_received;
        lapic_eoi();
        if (!kernel_lock_try_acquire()) {
            kernel_lock_kick_when_free(cpu->index);
            if (!kernel_lock_try_acquire()) return saved_stack;
        }
    } else if (hardware_irq) {
        if (!tsc_per_tick && cpu->index == 0)
            __atomic_add_fetch(&timer_ticks, 1, __ATOMIC_RELAXED);
        uint64_t now = scheduler_ticks();
        if (cpu->current_task < MAIOS_TASK_LIMIT && !was_halted) {
            ++cpu->busy_ticks;
            uint32_t pid = linux_process_pids[cpu->current_task];
            if (pid) {
                __atomic_add_fetch(&process_cpu_ticks[pid - 1u], 1, __ATOMIC_RELAXED);
                ++task_cpu_ticks[cpu->current_task];
            }
        }
        else ++cpu->idle_ticks;
        timer_eoi();
        if (!kernel_lock_try_acquire()) return saved_stack;
        /* Qualquer CPU que pegue o lock processa os prazos vencidos. */
        if (now != deadlines_done) {
            deadlines_done = now;
            /* linux_timer_tick() é compilado com SSE e roda antes de o estado
             * da tarefa interrompida ser salvo: preserva os registradores. */
            __asm__ volatile("fxsave %0" : "=m"(cpu->fpu_scratch));
            wake_expired_tasks(now);
            __asm__ volatile("fxrstor %0" : : "m"(cpu->fpu_scratch));
        }
    } else {
        kernel_lock_acquire();
    }
    if (cpu->critical_depth) {
        kernel_lock_release();
        return saved_stack;
    }

    unsigned int previous = cpu->current_task;
    task_t *outgoing = previous < MAIOS_TASK_LIMIT ? &tasks[previous] : 0;
    if (outgoing) {
        __asm__ volatile("fxsave %0" : "=m"(outgoing->fpu_state));
        outgoing->stack = saved_stack;
        /* O CR3 em uso é o da tarefa: execve troca para o espaço novo antes
         * de terminar a carga e pode dormir no meio (esperando o disco). */
        outgoing->address_space = memory_current_address_space();
        outgoing->lock_depth = kernel_lock_depth() - 1; /* sem a referência deste tick */
        if (outgoing->state == TASK_RUNNING)
            outgoing->state = TASK_READY;
        outgoing->fs_base = read_msr(MSR_FS_BASE);
        outgoing->gs_base = read_msr(MSR_GS_BASE);
        outgoing->kernel_gs_base = read_msr(MSR_KERNEL_GS_BASE);
    }

    unsigned int next = pick_next(cpu, previous, hardware_irq == 1);
    if (next == previous) {
        if (outgoing) outgoing->state = TASK_RUNNING;
        /* Uma tarefa de kernel roda com o lock; sozinha nesta CPU, nunca o
         * soltava, e as chamadas de sistema nas outras esperavam para sempre. */
        if (hardware_irq == 1) kernel_lock_pass();
        kernel_lock_release();
        return saved_stack;
    }
    cpu->switch_from = previous;
    ++cpu->context_switches;

    if (next == CPU_NO_TASK) {
        cpu->current_task = CPU_NO_TASK;
        /* O espaço da tarefa que saiu pode ser destruído enquanto a CPU dorme. */
        memory_switch_address_space(memory_kernel_address_space());
        linux_scheduler_set_context(0, 0, 0, 0);
        kernel_lock_set_depth(1); /* o ocioso roda sem o lock */
        kernel_lock_release();
        return idle_frame(cpu);
    }

    /* A tarefa que saiu continua pronta: uma CPU ociosa pode pegá-la. */
    if (outgoing && outgoing->state == TASK_READY) kick_idle_cpu();

    task_t *incoming = &tasks[next];
    incoming->on_cpu = 1;
    incoming->state = TASK_RUNNING;
    cpu->current_task = next;
    memory_switch_address_space(incoming->address_space);
    __asm__ volatile("fxrstor %0" : : "m"(incoming->fpu_state));
    linux_scheduler_set_context(incoming->fs_base, incoming->gs_base,
        incoming->kernel_gs_base, incoming->kernel_stack_top);
    uint64_t *stack = incoming->stack ? incoming->stack : saved_stack;
    kernel_lock_set_depth(incoming->lock_depth + 1);
    kernel_lock_release();
    return stack;
}

/* Chamado pelo stub (boot.s) logo depois de trocar para a pilha da tarefa
 * que entra: a anterior já pode ser escolhida por outra CPU. */
void scheduler_switch_finish(void)
{
    cpu_local_t *cpu = this_cpu();
    unsigned int previous = cpu->switch_from;
    cpu->switch_from = CPU_NO_TASK;
    if (previous < MAIOS_TASK_LIMIT && previous != cpu->current_task)
        __atomic_store_n(&tasks[previous].on_cpu, 0, __ATOMIC_RELEASE);
}
