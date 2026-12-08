#include <stdint.h>
#include "scheduler.h"
#include "linux_compat.h"
#include "memory.h"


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
    uint64_t wait_key, fs_base, gs_base, kernel_gs_base, kernel_stack_top, address_space;
    uint64_t wait_deadline;
    uint8_t fpu_state[512] __attribute__((aligned(16)));
    uint64_t storage[STACK_SIZE / sizeof(uint64_t)];
} task_t;

static task_t tasks[MAIOS_TASK_LIMIT];
static uint8_t linux_file_groups[MAIOS_TASK_LIMIT];
static uint8_t linux_file_group_refs[MAIOS_TASK_LIMIT];
static unsigned int current_task;
static unsigned int next_id = 1;
static volatile unsigned int critical_depth;
static uint64_t critical_initial_flags;
static volatile uint64_t pit_ticks;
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

static inline void outb(uint16_t port, uint8_t value)
{
    __asm__ volatile("outb %0,%1" : : "a"(value), "Nd"(port));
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
    task_t *task = &tasks[current_task];
    task->entry(task->argument);
    task->state = TASK_UNUSED;
    task_yield();
    for (;;) __asm__ volatile("hlt");
}

void scheduler_init(void)
{
    task_linux_files_reset();
    idt_set_gate(0x20, irq0_stub, 0x8E);
    idt_set_gate(0x30, yield_stub, 0x8E);
    for (unsigned int vector = 0; vector < 32; ++vector)
        idt_set_gate(vector, (void (*)(void))linux_exception_stub_table[vector], 0x8E);
    linux_compat_init();
    __asm__ volatile("fninit; fxsave %0" : "=m"(initial_fpu_state));
    for (unsigned int i = 0; i < MAIOS_TASK_LIMIT; ++i)
        for (unsigned int j = 0; j < sizeof(initial_fpu_state); ++j)
            tasks[i].fpu_state[j] = initial_fpu_state[j];
    idt_pointer_t pointer = { sizeof(idt) - 1, (uint64_t)(uintptr_t)idt };
    __asm__ volatile("lidt %0" : : "m"(pointer));

    /* Remapeia o PIC e deixa habilitado somente o IRQ0 (PIT). */
    outb(0x20, 0x11); outb(0xA0, 0x11);
    outb(0x21, 0x20); outb(0xA1, 0x28);
    outb(0x21, 0x04); outb(0xA1, 0x02);
    outb(0x21, 0x01); outb(0xA1, 0x01);
    outb(0x21, 0xFE); outb(0xA1, 0xFF);

    outb(0x43, 0x36);
    outb(0x40, 11932 & 0xFF);
    outb(0x40, 11932 >> 8);
    tasks[TASK_MAIN].state = TASK_RUNNING;
    tasks[TASK_MAIN].kernel_stack_top = (uint64_t)(uintptr_t)kernel_stack_top;
    tasks[TASK_MAIN].address_space = memory_current_address_space();
    tasks[TASK_MAIN].fs_base = read_msr(MSR_FS_BASE);
    tasks[TASK_MAIN].gs_base = read_msr(MSR_GS_BASE);
    tasks[TASK_MAIN].kernel_gs_base = read_msr(MSR_KERNEL_GS_BASE);
    current_task = TASK_MAIN;
    __asm__ volatile("sti" : : : "memory");
}

int task_create(task_entry_t entry, void *argument)
{
    if (!entry) return -1;
    uint64_t flags;
    __asm__ volatile("pushfq; popq %0; cli" : "=r"(flags) : : "memory");
    int id = -1;
    for (unsigned int i = 1; i < MAIOS_TASK_LIMIT; ++i) {
        if (tasks[i].state == TASK_UNUSED) {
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
            task->wait_key = 0;
            task->wait_deadline = 0;
            task->fs_base = task->gs_base = task->kernel_gs_base = 0;
            task->kernel_stack_top = (uint64_t)(uintptr_t)kernel_stack_top;
            task->address_space = memory_kernel_address_space();
            for (unsigned int n = 0; n < sizeof(initial_fpu_state); ++n)
                task->fpu_state[n] = initial_fpu_state[n];
            task->state = TASK_READY;
            id = (int)next_id++;
            break;
        }
    }
    if (flags & 0x200) __asm__ volatile("sti" : : : "memory");
    return id;
}

int task_create_linux_user(const uint64_t registers[15], uint64_t rip,
                           uint64_t rsp, uint64_t rflags,
                           uint64_t fs_base, uint64_t gs_base,
                           uint64_t kernel_gs_base, uint64_t linux_kernel_stack,
                           uint64_t address_space)
{
    if (!registers || !linux_kernel_stack || !address_space) return -1;
    uint64_t flags;
    __asm__ volatile("pushfq; popq %0; cli" : "=r"(flags) : : "memory");
    int id = -1;
    for (unsigned int i = 1; i < MAIOS_TASK_LIMIT; ++i) {
        if (tasks[i].state != TASK_UNUSED) continue;
        unsigned int group;
        for (group = 0; group < MAIOS_TASK_LIMIT; ++group)
            if (!linux_file_group_refs[group]) break;
        if (group == MAIOS_TASK_LIMIT) break;
        task_t *task = &tasks[i];
        uint64_t *sp = task->storage + STACK_SIZE / sizeof(uint64_t);
        *--sp = 0x2b; *--sp = rsp; *--sp = rflags | 0x200;
        *--sp = 0x33; *--sp = rip;
        for (unsigned int n = 15; n > 0; --n) *--sp = registers[n - 1];
        task->stack = sp;
        task->linux_user = 1;
        task->wait_key = 0;
        task->wait_deadline = 0;
        task->fs_base = fs_base;
        task->gs_base = gs_base;
        task->kernel_gs_base = kernel_gs_base;
        task->kernel_stack_top = linux_kernel_stack;
        task->address_space = address_space;
        linux_file_groups[i] = (uint8_t)group;
        linux_file_group_refs[group] = 1;
        __asm__ volatile("fxsave %0" : "=m"(tasks[current_task].fpu_state));
        for (unsigned int n = 0; n < sizeof(initial_fpu_state); ++n)
            task->fpu_state[n] = tasks[current_task].fpu_state[n];
        task->state = TASK_READY;
        id = (int)i;
        break;
    }
    if (id < 0) {
        /* Every Linux thread is a task; say so instead of failing silently. */
        extern void maios_linux_console_write(const char *text, size_t length);
        static unsigned int reported;
        static const char message[] = "maiOS: limite de tarefas atingido (MAIOS_TASK_LIMIT)\n";
        if (reported++ < 4) maios_linux_console_write(message, sizeof(message) - 1);
    }
    if (flags & 0x200) __asm__ volatile("sti" : : : "memory");
    return id;
}

unsigned int task_current_id(void) { return current_task; }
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
    if (top) tasks[current_task].kernel_stack_top = top;
}
void task_set_current_address_space(uint64_t address_space)
{
    if (address_space) tasks[current_task].address_space = address_space;
}
void task_set_current_cpu_context(uint64_t fs_base, uint64_t gs_base,
                                 uint64_t kernel_gs_base)
{
    tasks[current_task].fs_base = fs_base;
    tasks[current_task].gs_base = gs_base;
    tasks[current_task].kernel_gs_base = kernel_gs_base;
}
int task_slot_available(unsigned int id)
{
    return id > 0 && id < MAIOS_TASK_LIMIT && tasks[id].state == TASK_UNUSED;
}
int task_is_linux_user(void) { return tasks[current_task].linux_user != 0; }

void task_block_on(uint64_t key)
{
    if (!key) return;
    tasks[current_task].wait_key = key;
    tasks[current_task].state = TASK_BLOCKED;
    task_yield();
}

int task_block_on_if_unchanged(uint64_t key, volatile uint64_t *generation,
                               uint64_t observed_generation)
{
    if (!key || !generation) return 0;
    uint64_t flags;
    __asm__ volatile("pushfq; popq %0; cli" : "=r"(flags) : : "memory");
    if (*generation != observed_generation) {
        if (flags & 0x200) __asm__ volatile("sti" : : : "memory");
        return 0;
    }
    tasks[current_task].wait_key = key;
    tasks[current_task].state = TASK_BLOCKED;
    if (flags & 0x200) __asm__ volatile("sti" : : : "memory");
    task_yield();
    return 1;
}

int task_block_on_if_u32_unchanged(uint64_t key, volatile uint32_t *value,
                                   uint32_t expected_value, uint64_t deadline)
{
    if (!key || !value) return 0;
    uint64_t flags;
    __asm__ volatile("pushfq; popq %0; cli" : "=r"(flags) : : "memory");
    if (*value != expected_value) {
        if (flags & 0x200) __asm__ volatile("sti" : : : "memory");
        return 0;
    }
    if (deadline <= pit_ticks) {
        if (flags & 0x200) __asm__ volatile("sti" : : : "memory");
        return -1;
    }
    task_t *task = &tasks[current_task];
    task->wait_key = key;
    task->wait_deadline = deadline;
    task->state = TASK_BLOCKED;
    if (flags & 0x200) __asm__ volatile("sti" : : : "memory");
    task_yield();
    int result = task->wait_deadline ? -1 : 1;
    task->wait_deadline = 0;
    return result;
}

unsigned int task_wake_key(uint64_t key, unsigned int maximum)
{
    unsigned int woke = 0;
    if (!key || !maximum) return 0;
    for (unsigned int i = 0; i < MAIOS_TASK_LIMIT && woke < maximum; ++i) {
        if (tasks[i].state == TASK_BLOCKED && tasks[i].wait_key == key) {
            tasks[i].wait_key = 0;
            tasks[i].wait_deadline = 0;
            tasks[i].state = TASK_READY;
            ++woke;
        }
    }
    return woke;
}

void task_mark_exited(unsigned int id, int waitable)
{
    if (id == TASK_MAIN || id >= MAIOS_TASK_LIMIT) return;
    task_t *task = &tasks[id];
    task->state = waitable ? TASK_EXITED : TASK_UNUSED;
    task->wait_key = 0;
    task->wait_deadline = 0;
    if (!waitable) {
        task->linux_user = 0;
        task->address_space = 0;
    }
}

void task_reap(unsigned int id)
{
    if (id == TASK_MAIN || id >= MAIOS_TASK_LIMIT || tasks[id].state != TASK_EXITED) return;
    tasks[id].state = TASK_UNUSED;
    tasks[id].linux_user = 0;
    tasks[id].wait_key = 0;
    tasks[id].address_space = 0;
}

void task_kill_linux_threads(void)
{
    for (unsigned int i = 1; i < MAIOS_TASK_LIMIT; ++i) {
        if (!tasks[i].linux_user) continue;
        tasks[i].state = TASK_UNUSED;
        tasks[i].linux_user = 0;
        tasks[i].wait_key = 0;
    }
}

void task_yield(void)
{
    __asm__ volatile("int $0x30" : : : "memory");
}

void task_sleep_one_tick(void)
{
    uint64_t flags;
    __asm__ volatile("pushfq; popq %0; cli" : "=r"(flags) : : "memory");
    task_t *task = &tasks[current_task];
    task->wait_key = 0;
    task->wait_deadline = pit_ticks + 1;
    task->state = TASK_BLOCKED;
    task_yield();
    if (flags & 0x200) __asm__ volatile("sti" : : : "memory");
}

void scheduler_critical_enter(void)
{
    uint64_t flags;
    __asm__ volatile("pushfq; popq %0; cli" : "=r"(flags) : : "memory");
    if (critical_depth++ == 0) critical_initial_flags = flags;
    if (flags & 0x200) __asm__ volatile("sti" : : : "memory");
}

void scheduler_critical_leave(void)
{
    uint64_t flags;
    __asm__ volatile("pushfq; popq %0; cli" : "=r"(flags) : : "memory");
    if (critical_depth) --critical_depth;
    if (critical_depth == 0 && (critical_initial_flags & 0x200))
        __asm__ volatile("sti" : : : "memory");
    else if (critical_depth != 0 && (flags & 0x200))
        __asm__ volatile("sti" : : : "memory");
}

unsigned int task_count(void)
{
    unsigned int count = 0;
    for (unsigned int i = 1; i < MAIOS_TASK_LIMIT; ++i)
        if (tasks[i].state != TASK_UNUSED) ++count;
    return count;
}

uint64_t scheduler_ticks(void)
{
    return pit_ticks;
}

uint64_t *scheduler_tick(uint64_t *saved_stack, uint64_t hardware_irq)
{
    if (hardware_irq) {
        ++pit_ticks;
        linux_timer_tick(pit_ticks);
        for (unsigned int i = 0; i < MAIOS_TASK_LIMIT; ++i) {
            task_t *task = &tasks[i];
            if (task->state == TASK_BLOCKED && task->wait_deadline &&
                task->wait_deadline <= pit_ticks) {
                task->wait_key = 0;
                task->state = TASK_READY;
            }
        }
    }
    if (hardware_irq) outb(0x20, 0x20);
    if (critical_depth) return saved_stack;
    __asm__ volatile("fxsave %0" : "=m"(tasks[current_task].fpu_state));
    tasks[current_task].stack = saved_stack;
    if (tasks[current_task].state == TASK_RUNNING)
        tasks[current_task].state = TASK_READY;
    tasks[current_task].fs_base = read_msr(MSR_FS_BASE);
    tasks[current_task].gs_base = read_msr(MSR_GS_BASE);
    tasks[current_task].kernel_gs_base = read_msr(MSR_KERNEL_GS_BASE);

    for (unsigned int step = 1; step <= MAIOS_TASK_LIMIT; ++step) {
        unsigned int candidate = (current_task + step) % MAIOS_TASK_LIMIT;
        if (tasks[candidate].state == TASK_READY) {
            current_task = candidate;
            tasks[candidate].state = TASK_RUNNING;
            memory_switch_address_space(tasks[candidate].address_space);
            __asm__ volatile("fxrstor %0" : : "m"(tasks[candidate].fpu_state));
            linux_scheduler_set_context(tasks[candidate].fs_base,
                tasks[candidate].gs_base, tasks[candidate].kernel_gs_base,
                tasks[candidate].kernel_stack_top);
            return tasks[candidate].stack;
        }
    }
    current_task = TASK_MAIN;
    tasks[TASK_MAIN].state = TASK_RUNNING;
    memory_switch_address_space(tasks[TASK_MAIN].address_space);
    __asm__ volatile("fxrstor %0" : : "m"(tasks[TASK_MAIN].fpu_state));
    linux_scheduler_set_context(tasks[TASK_MAIN].fs_base,
        tasks[TASK_MAIN].gs_base, tasks[TASK_MAIN].kernel_gs_base,
        tasks[TASK_MAIN].kernel_stack_top);
    return tasks[TASK_MAIN].stack ? tasks[TASK_MAIN].stack : saved_stack;
}
