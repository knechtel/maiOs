#include <stddef.h>
#include <stdint.h>
#include "linux_job.h"
#include "linux_signal.h"
#include "memory.h"
#include "scheduler.h"

#define EAGAIN 11
#define EFAULT 14
#define EINVAL 22
#define ENOMEM 12
#define EPERM 1

#define SIG_DFL 0u
#define SIG_IGN 1u
#define SA_NOCLDSTOP 0x00000001ull
#define SA_NOCLDWAIT 0x00000002ull
#define SA_RESTORER 0x04000000ull
#define SA_ONSTACK 0x08000000ull
#define SA_RESTART 0x10000000ull
#define SA_NODEFER 0x40000000ull
#define SA_RESETHAND 0x80000000ull
#define SS_ONSTACK 1u
#define SS_DISABLE 2u
#define SS_AUTODISARM 0x80000000u
#define MINIMUM_ALTSTACK 2048u

#define SIGNAL_COUNT 64u
#define FIRST_REALTIME 32u
#define QUEUE_SIZE 256u
#define BIT(number) (1ull << ((number) - 1u))
/* KILL e STOP nunca são bloqueados, ignorados nem tratados. */
#define UNBLOCKABLE (BIT(LINUX_SIGKILL) | BIT(LINUX_SIGSTOP))
/* Ação padrão de ignorar: CHLD, CONT (o efeito dele é no envio), URG, WINCH. */
#define DEFAULT_IGNORED (BIT(17) | BIT(18) | BIT(23) | BIT(28))
/* Ação padrão de parar o processo: STOP, TSTP, TTIN, TTOU. */
#define STOPPING (BIT(19) | BIT(20) | BIT(21) | BIT(22))
/* Bits de RFLAGS que o programa pode mudar por rt_sigreturn. */
#define USER_FLAGS 0x50DD5ull
#define FLAG_DIRECTION 0x400ull
#define FLAG_TRAP 0x100ull
#define FLAG_RESUME 0x10000ull

typedef struct { uint64_t handler, flags, restorer, mask; } signal_action_t;
typedef struct { uint64_t base; uint32_t flags, padding; uint64_t size; } signal_stack_t;
typedef struct {
    linux_siginfo_t info;
    uint32_t order;
    uint32_t pid;       /* destino: processo inteiro, ou 0 */
    uint16_t task;      /* destino: thread, se pid == 0 */
    uint8_t number;     /* 0: livre */
} queued_signal_t;

/* struct rt_sigframe do Linux x86-64. */
typedef struct {
    uint64_t r8, r9, r10, r11, r12, r13, r14, r15;
    uint64_t rdi, rsi, rbp, rbx, rdx, rax, rcx, rsp, rip, rflags;
    uint16_t cs, gs, fs, ss;
    uint64_t error, trap, old_mask, address, fpu, reserved[8];
} signal_registers_t;
typedef struct {
    uint64_t flags, link;
    signal_stack_t stack;
    signal_registers_t registers;
    uint64_t mask;
} signal_ucontext_t;
typedef struct {
    uint64_t restorer;
    signal_ucontext_t ucontext;
    uint8_t info[128];
} signal_frame_t;
_Static_assert(sizeof(signal_ucontext_t) == 304, "ucontext do kernel Linux");
_Static_assert(sizeof(signal_frame_t) == 440, "rt_sigframe");

/* Do processo: índice pid - 1, o slot do líder. */
static signal_action_t actions[MAIOS_TASK_LIMIT][SIGNAL_COUNT];
static uint64_t process_pending[MAIOS_TASK_LIMIT];
static volatile uint32_t stopped[MAIOS_TASK_LIMIT]; /* também é a chave de quem dorme parado */
/* Da thread. */
static uint64_t thread_pending[MAIOS_TASK_LIMIT];
static uint64_t blocked[MAIOS_TASK_LIMIT], saved_mask[MAIOS_TASK_LIMIT];
static uint64_t waited[MAIOS_TASK_LIMIT];     /* conjunto do rt_sigtimedwait */
static uint8_t restore_mask[MAIOS_TASK_LIMIT];
static signal_stack_t altstacks[MAIOS_TASK_LIMIT];
static volatile uint8_t work[MAIOS_TASK_LIMIT];
static queued_signal_t queue[QUEUE_SIZE];
static uint32_t queue_order;

static int valid_pid(uint32_t pid) { return pid && pid <= MAIOS_TASK_LIMIT; }

static void update_work(unsigned int task)
{
    uint32_t pid = linux_task_pid(task);
    work[task] = valid_pid(pid) &&
        (stopped[pid - 1u] || ((thread_pending[task] | process_pending[pid - 1u]) & ~blocked[task]) != 0 ||
         restore_mask[task]);
}

static void update_process_work(uint32_t pid)
{
    for (unsigned int task = 0; task < MAIOS_TASK_LIMIT; ++task)
        if (linux_task_pid(task) == pid) update_work(task);
}

static int ignored(uint32_t pid, uint32_t number)
{
    if (UNBLOCKABLE & BIT(number)) return 0;
    uint64_t handler = actions[pid - 1u][number - 1u].handler;
    return handler == SIG_IGN || (handler == SIG_DFL && (DEFAULT_IGNORED & BIT(number)));
}

void linux_signal_masks(uint32_t pid, unsigned int task, uint64_t masks[5])
{
    for (unsigned int i = 0; i < 5; ++i) masks[i] = 0;
    if (!valid_pid(pid) || task >= MAIOS_TASK_LIMIT) return;
    masks[0] = thread_pending[task];
    masks[1] = process_pending[pid - 1u];
    masks[2] = blocked[task];
    for (unsigned int i = 0; i < SIGNAL_COUNT; ++i) {
        uint64_t handler = actions[pid - 1u][i].handler;
        if (handler == SIG_IGN) masks[3] |= 1ull << i;
        else if (handler != SIG_DFL) masks[4] |= 1ull << i;
    }
}

static void clear_thread(unsigned int task)
{
    thread_pending[task] = blocked[task] = saved_mask[task] = waited[task] = 0;
    restore_mask[task] = work[task] = 0;
    altstacks[task] = (signal_stack_t){ .flags = SS_DISABLE };
}

static void drop_queued(uint32_t pid, unsigned int task, uint64_t numbers)
{
    for (unsigned int i = 0; i < QUEUE_SIZE; ++i)
        if (queue[i].number && queue[i].pid == pid && (pid || queue[i].task == task) &&
            (numbers & BIT(queue[i].number))) queue[i].number = 0;
}

void linux_signal_reset(void)
{
    for (unsigned int task = 0; task < MAIOS_TASK_LIMIT; ++task) {
        clear_thread(task);
        process_pending[task] = stopped[task] = 0;
        for (unsigned int i = 0; i < SIGNAL_COUNT; ++i) actions[task][i] = (signal_action_t){0};
    }
    for (unsigned int i = 0; i < QUEUE_SIZE; ++i) queue[i].number = 0;
}

void linux_signal_clone_thread(unsigned int parent, unsigned int child)
{
    clear_thread(child);
    drop_queued(0, child, UINT64_MAX);
    blocked[child] = blocked[parent];
    update_work(child);
}

void linux_signal_fork(unsigned int parent, unsigned int child, int clear_handlers)
{
    uint32_t parent_pid = linux_task_pid(parent), child_pid = linux_task_pid(child);
    if (!valid_pid(parent_pid) || !valid_pid(child_pid)) return;
    process_pending[child_pid - 1u] = stopped[child_pid - 1u] = 0;
    drop_queued(child_pid, 0, UINT64_MAX);
    for (unsigned int i = 0; i < SIGNAL_COUNT; ++i) {
        signal_action_t action = actions[parent_pid - 1u][i];
        if (clear_handlers && action.handler != SIG_IGN) action = (signal_action_t){0};
        actions[child_pid - 1u][i] = action;
    }
    linux_signal_clone_thread(parent, child);
    altstacks[child] = altstacks[parent];
}

void linux_signal_exec(void)
{
    unsigned int task = task_current_id();
    uint32_t pid = linux_task_pid(task);
    if (!valid_pid(pid)) return;
    for (unsigned int i = 0; i < SIGNAL_COUNT; ++i)
        if (actions[pid - 1u][i].handler != SIG_IGN)
            actions[pid - 1u][i] = (signal_action_t){0};
    altstacks[task] = (signal_stack_t){ .flags = SS_DISABLE };
    update_work(task);
}

void linux_signal_task_exit(unsigned int task)
{
    clear_thread(task);
    drop_queued(0, task, UINT64_MAX);
}

void linux_signal_process_exit(uint32_t pid)
{
    if (!valid_pid(pid)) return;
    process_pending[pid - 1u] = stopped[pid - 1u] = 0;
    drop_queued(pid, 0, UINT64_MAX);
}

/* ---- Envio --------------------------------------------------------------- */

static int enqueue(uint32_t pid, unsigned int task, uint32_t number, const linux_siginfo_t *info)
{
    uint64_t *pending = pid ? &process_pending[pid - 1u] : &thread_pending[task];
    /* Sinais comuns não acumulam; os de tempo real, sim. */
    if (number < FIRST_REALTIME && (*pending & BIT(number))) return 0;
    for (unsigned int i = 0; i < QUEUE_SIZE; ++i) {
        if (queue[i].number) continue;
        queue[i] = (queued_signal_t){ .info = *info, .order = queue_order++, .pid = pid,
                                      .task = (uint16_t)task, .number = (uint8_t)number };
        *pending |= BIT(number);
        io_event_signal(); /* um signalfd pode estar esperando por ele */
        return 0;
    }
    if (number >= FIRST_REALTIME) return -EAGAIN;
    /* Fila cheia: o sinal chega mesmo assim, só sem os detalhes. */
    *pending |= BIT(number);
    io_event_signal();
    return 0;
}

static void drop_pending(uint32_t pid, uint64_t numbers)
{
    process_pending[pid - 1u] &= ~numbers;
    drop_queued(pid, 0, numbers);
    for (unsigned int task = 0; task < MAIOS_TASK_LIMIT; ++task) {
        if (linux_task_pid(task) != pid) continue;
        thread_pending[task] &= ~numbers;
        drop_queued(0, task, numbers);
    }
    update_process_work(pid);
}

/* O que acontece já no envio, mesmo com o sinal bloqueado ou ignorado: parar e
 * continuar se anulam, e SIGCONT e SIGKILL acordam um processo parado. */
static void prepare_send(uint32_t pid, uint32_t number)
{
    if (STOPPING & BIT(number)) drop_pending(pid, BIT(LINUX_SIGCONT));
    if (number == LINUX_SIGCONT) drop_pending(pid, STOPPING);
    if ((number != LINUX_SIGCONT && number != LINUX_SIGKILL) || !stopped[pid - 1u]) return;
    stopped[pid - 1u] = 0;
    update_process_work(pid);
    (void)task_wake_key((uint64_t)(uintptr_t)&stopped[pid - 1u], UINT32_MAX);
    if (number == LINUX_SIGCONT) linux_process_job_event(pid, 0);
}

static int wants(unsigned int task, uint32_t number)
{
    return !(blocked[task] & BIT(number)) || (waited[task] & BIT(number));
}

int linux_signal_send_thread(unsigned int task, uint32_t number, const linux_siginfo_t *info)
{
    uint32_t pid = task < MAIOS_TASK_LIMIT ? linux_task_pid(task) : 0;
    if (!valid_pid(pid) || !number || number > SIGNAL_COUNT) return -EINVAL;
    prepare_send(pid, number);
    if (ignored(pid, number) && !(blocked[task] & BIT(number)) && !(waited[task] & BIT(number)))
        return 0;
    int result = enqueue(0, task, number, info);
    update_work(task);
    if (!result && wants(task, number)) task_interrupt(task);
    return result;
}

int linux_signal_send_process(uint32_t pid, uint32_t number, const linux_siginfo_t *info)
{
    if (!valid_pid(pid) || !number || number > SIGNAL_COUNT) return -EINVAL;
    prepare_send(pid, number);
    unsigned int chosen = MAIOS_TASK_LIMIT;
    int held = 0; /* alguma thread bloqueia o sinal: ele fica guardado */
    for (unsigned int task = 0; task < MAIOS_TASK_LIMIT; ++task) {
        if (linux_task_pid(task) != pid) continue;
        if (blocked[task] & BIT(number)) held = 1;
        if (waited[task] & BIT(number)) { chosen = task; held = 1; break; }
        if (chosen == MAIOS_TASK_LIMIT && wants(task, number)) chosen = task;
    }
    if (!held && ignored(pid, number)) return 0;
    int result = enqueue(pid, 0, number, info);
    update_process_work(pid);
    if (!result && chosen < MAIOS_TASK_LIMIT) task_interrupt(chosen);
    return result;
}

int linux_signal_reaps_children(uint32_t pid)
{
    if (!valid_pid(pid)) return 0;
    const signal_action_t *action = &actions[pid - 1u][LINUX_SIGCHLD - 1u];
    return action->handler == SIG_IGN || (action->flags & SA_NOCLDWAIT);
}

int linux_signal_wants_stops(uint32_t pid)
{
    return valid_pid(pid) && !(actions[pid - 1u][LINUX_SIGCHLD - 1u].flags & SA_NOCLDSTOP);
}

int linux_signal_stopped(uint32_t pid) { return valid_pid(pid) && stopped[pid - 1u]; }

int linux_signal_refused(uint32_t number)
{
    unsigned int task = task_current_id();
    uint32_t pid = linux_task_pid(task);
    return !valid_pid(pid) || (blocked[task] & BIT(number)) || ignored(pid, number);
}

/* ---- Pendentes ------------------------------------------------------------ */

int linux_signal_work(void)
{
    unsigned int task = task_current_id();
    return task < MAIOS_TASK_LIMIT && work[task];
}

/* Tira da fila o pendente de menor número dentro de allowed: os da thread
 * antes dos do processo, e em ordem de chegada para o mesmo número. */
static uint32_t dequeue(unsigned int task, uint32_t pid, uint64_t allowed, linux_siginfo_t *info)
{
    for (unsigned int shared = 0; shared < 2; ++shared) {
        uint64_t *pending = shared ? &process_pending[pid - 1u] : &thread_pending[task];
        uint64_t ready = *pending & allowed;
        if (!ready) continue;
        uint32_t number = (uint32_t)__builtin_ctzll(ready) + 1u;
        unsigned int found = QUEUE_SIZE, matches = 0;
        for (unsigned int i = 0; i < QUEUE_SIZE; ++i) {
            if (queue[i].number != number || queue[i].pid != (shared ? pid : 0) ||
                (!shared && queue[i].task != task)) continue;
            ++matches;
            if (found == QUEUE_SIZE || (int32_t)(queue[i].order - queue[found].order) < 0) found = i;
        }
        *info = found < QUEUE_SIZE ? queue[found].info : (linux_siginfo_t){0};
        if (found < QUEUE_SIZE) queue[found].number = 0;
        if (matches <= 1) *pending &= ~BIT(number);
        if (shared) update_process_work(pid); else update_work(task);
        return number;
    }
    return 0;
}

static int stops(uint32_t pid, uint32_t number)
{
    return (STOPPING & BIT(number)) && (number == LINUX_SIGSTOP ||
        actions[pid - 1u][number - 1u].handler == SIG_DFL);
}

/* Ação padrão de SIGSTOP, SIGTSTP, SIGTTIN e SIGTTOU. Ninguém continuaria o
 * pid 1, cujo pai é o shell do maiOS, nem um grupo órfão. */
static void stop_process(uint32_t pid, uint32_t number)
{
    if (pid == 1 || stopped[pid - 1u] ||
        (number != LINUX_SIGSTOP && linux_job_orphaned(linux_job_group(pid)))) return;
    stopped[pid - 1u] = 1;
    update_process_work(pid);
    /* As outras threads param ao voltar para o modo usuário. */
    for (unsigned int task = 0; task < MAIOS_TASK_LIMIT; ++task)
        if (task != task_current_id() && linux_task_pid(task) == pid) task_interrupt(task);
    linux_process_job_event(pid, number);
}

static void wait_while_stopped(uint32_t pid)
{
    while (stopped[pid - 1u])
        (void)task_block_on_if_u32_unchanged((uint64_t)(uintptr_t)&stopped[pid - 1u],
                                             &stopped[pid - 1u], 1, UINT64_MAX);
}

int linux_signal_ready(void)
{
    unsigned int task = task_current_id();
    if (task >= MAIOS_TASK_LIMIT || !work[task]) return 0;
    uint32_t pid = linux_task_pid(task);
    if (!valid_pid(pid)) return 0;
    uint64_t ready = (thread_pending[task] | process_pending[pid - 1u]) & ~blocked[task];
    for (uint32_t number = 1; ready; ++number, ready >>= 1)
        if ((ready & 1u) && !ignored(pid, number)) return 1;
    return 0;
}

int linux_signal_interrupted(void)
{
    unsigned int task = task_current_id();
    uint32_t pid = task < MAIOS_TASK_LIMIT && work[task] ? linux_task_pid(task) : 0;
    if (!valid_pid(pid)) return 0;
    for (;;) {
        wait_while_stopped(pid);
        uint64_t ready = (thread_pending[task] | process_pending[pid - 1u]) & ~blocked[task];
        uint32_t stopping = 0;
        for (uint32_t number = 1; ready; ++number, ready >>= 1) {
            if (!(ready & 1u) || ignored(pid, number)) continue;
            if (!stops(pid, number)) return 1;
            stopping = number;
        }
        if (!stopping) return 0;
        linux_siginfo_t info;
        (void)dequeue(task, pid, BIT(stopping), &info);
        stop_process(pid, stopping);
    }
}

static void put32(uint8_t *bytes, uint32_t value)
{
    for (unsigned int i = 0; i < 4; ++i) bytes[i] = (uint8_t)(value >> (8u * i));
}

/* Sinal de uma falha da CPU, com o endereço em value. */
static int is_fault(uint32_t number, const linux_siginfo_t *info)
{
    return info->code > 0 && (number == LINUX_SIGSEGV || number == LINUX_SIGBUS ||
        number == LINUX_SIGILL || number == LINUX_SIGFPE || number == LINUX_SIGTRAP);
}

static void build_info(uint8_t bytes[128], uint32_t number, const linux_siginfo_t *info)
{
    for (unsigned int i = 0; i < 128; ++i) bytes[i] = 0;
    put32(bytes, number);
    put32(bytes + 8, (uint32_t)info->code);
    if (is_fault(number, info)) { /* si_addr */
        put32(bytes + 16, (uint32_t)info->value);
        put32(bytes + 20, (uint32_t)(info->value >> 32));
        return;
    }
    put32(bytes + 16, (uint32_t)info->pid); /* si_pid ou si_timerid; si_uid = 0 */
    if (number == LINUX_SIGCHLD) {
        put32(bytes + 24, (uint32_t)info->status);
        return;
    }
    put32(bytes + 24, (uint32_t)info->value);
    put32(bytes + 28, (uint32_t)(info->value >> 32));
}

/* ---- Entrega --------------------------------------------------------------- */

static int on_altstack(const signal_stack_t *stack, uint64_t rsp)
{
    return !(stack->flags & SS_DISABLE) && rsp > stack->base && rsp - stack->base <= stack->size;
}

static int push_frame(linux_user_context_t *context, unsigned int task, uint32_t pid,
                      uint32_t number, const linux_siginfo_t *info)
{
    signal_action_t *action = &actions[pid - 1u][number - 1u];
    if (!(action->flags & SA_RESTORER) || action->handler >= MAIOS_USER_LIMIT) return 0;
    signal_stack_t *alternate = &altstacks[task];
    uint64_t rsp = context->rsp - 128u; /* red zone da ABI */
    if ((action->flags & SA_ONSTACK) && !(alternate->flags & SS_DISABLE) &&
        !on_altstack(alternate, context->rsp)) rsp = alternate->base + alternate->size;
    if (rsp < MAIOS_USER_BASE + 8192u || rsp > MAIOS_USER_LIMIT) return 0;
    uint64_t fpu = (rsp - 512u) & ~63ull;
    uint64_t address = ((fpu - sizeof(signal_frame_t)) & ~15ull) - 8u;

    const uint64_t *r = context->registers;
    signal_frame_t frame = {
        .restorer = action->restorer,
        .ucontext = {
            .stack = *alternate,
            .registers = {
                .r8 = r[7], .r9 = r[6], .r10 = r[5], .r11 = r[4], .r12 = r[3], .r13 = r[2],
                .r14 = r[1], .r15 = r[0], .rdi = r[8], .rsi = r[9], .rbp = r[10], .rbx = r[13],
                .rdx = r[11], .rax = r[14], .rcx = r[12], .rsp = context->rsp,
                .rip = context->rip, .rflags = context->rflags, .cs = 0x33, .ss = 0x2b,
                .error = context->error, .trap = context->trap, .address = context->address,
                .old_mask = blocked[task], .fpu = fpu
            },
            .mask = restore_mask[task] ? saved_mask[task] : blocked[task]
        }
    };
    if (on_altstack(alternate, context->rsp)) frame.ucontext.stack.flags |= SS_ONSTACK;
    build_info(frame.info, number, info);
    /* Os últimos 48 bytes são do software: zero diz que não há estado XSAVE. */
    for (unsigned int i = 464; i < 512; ++i) context->fpu[i] = 0;
    if (!memory_copy_to_user(fpu, context->fpu, 512) ||
        !memory_copy_to_user(address, &frame, sizeof(frame))) return 0;

    context->registers[8] = number;
    context->registers[9] = address + offsetof(signal_frame_t, info);
    context->registers[11] = address + offsetof(signal_frame_t, ucontext);
    context->registers[14] = 0;
    context->rip = action->handler;
    context->rsp = address;
    context->rflags &= ~(FLAG_DIRECTION | FLAG_TRAP | FLAG_RESUME);

    restore_mask[task] = 0;
    blocked[task] |= action->mask;
    if (!(action->flags & SA_NODEFER)) blocked[task] |= BIT(number);
    blocked[task] &= ~UNBLOCKABLE;
    if (alternate->flags & SS_AUTODISARM) *alternate = (signal_stack_t){ .flags = SS_DISABLE };
    if (action->flags & SA_RESETHAND) action->handler = SIG_DFL;
    update_work(task);
    return 1;
}

static void finish_syscall(linux_user_context_t *context, int64_t *result, uint64_t number,
                           int restart)
{
    if (*result == -LINUX_ERESTARTSYS) {
        if (restart) {
            *result = (int64_t)number;
            context->rip -= 2u; /* de volta à instrução syscall */
        } else *result = -LINUX_EINTR;
    }
    context->registers[14] = (uint64_t)*result;
}

int linux_signal_deliver(linux_user_context_t *context, int64_t *result,
                         uint64_t number, uint32_t *fatal)
{
    unsigned int task = task_current_id();
    uint32_t pid = task < MAIOS_TASK_LIMIT ? linux_task_pid(task) : 0;
    int delivered = 0;
    if (valid_pid(pid)) {
        linux_siginfo_t info;
        uint32_t signal;
        for (;;) {
            wait_while_stopped(pid);
            if (!(signal = dequeue(task, pid, ~blocked[task], &info))) break;
            if (ignored(pid, signal)) continue;
            if (stops(pid, signal)) { stop_process(pid, signal); continue; }
            const signal_action_t *action = &actions[pid - 1u][signal - 1u];
            if (action->handler == SIG_DFL) { *fatal = signal; return LINUX_DELIVER_FATAL; }
            if (result && !delivered)
                finish_syscall(context, result, number, (action->flags & SA_RESTART) != 0);
            if (!push_frame(context, task, pid, signal, &info)) {
                *fatal = LINUX_SIGSEGV;
                return LINUX_DELIVER_FATAL;
            }
            delivered = 1;
        }
        if (restore_mask[task]) {
            restore_mask[task] = 0;
            blocked[task] = saved_mask[task];
            update_work(task);
            /* A máscara original pode liberar o que a temporária segurava. */
            if (work[task]) {
                int more = linux_signal_deliver(context, result, number, fatal);
                if (more != LINUX_DELIVER_NONE) return more;
            }
        }
    }
    if (delivered) return LINUX_DELIVER_HANDLER;
    if (result) finish_syscall(context, result, number, 1);
    return LINUX_DELIVER_NONE;
}

int linux_signal_force(linux_user_context_t *context, uint32_t number,
                       const linux_siginfo_t *info)
{
    unsigned int task = task_current_id();
    uint32_t pid = task < MAIOS_TASK_LIMIT ? linux_task_pid(task) : 0;
    if (!valid_pid(pid) || (blocked[task] & BIT(number)) ||
        actions[pid - 1u][number - 1u].handler <= SIG_IGN ||
        !push_frame(context, task, pid, number, info)) return LINUX_DELIVER_FATAL;
    return LINUX_DELIVER_HANDLER;
}

int linux_signal_return(linux_user_context_t *context)
{
    unsigned int task = task_current_id();
    signal_ucontext_t saved;
    /* O ret do handler já tirou o endereço do restorer da pilha. */
    if (!memory_copy_from_user(&saved, context->rsp, sizeof(saved))) return 0;
    const signal_registers_t *s = &saved.registers;
    if (s->rip >= MAIOS_USER_LIMIT || s->rsp >= MAIOS_USER_LIMIT) return 0;
    if (s->fpu) {
        uint32_t valid = 0, control = 0;
        for (unsigned int i = 0; i < 4; ++i) valid |= (uint32_t)context->fpu[28 + i] << (8u * i);
        if (!valid) valid = 0xFFBFu;
        if (!memory_copy_from_user(context->fpu, s->fpu, 512)) return 0;
        /* Bits reservados do MXCSR fariam o fxrstor falhar dentro do kernel. */
        for (unsigned int i = 0; i < 4; ++i) control |= (uint32_t)context->fpu[24 + i] << (8u * i);
        put32(context->fpu + 24, control & valid);
    }
    uint64_t *r = context->registers;
    r[0] = s->r15; r[1] = s->r14; r[2] = s->r13; r[3] = s->r12; r[4] = s->r11;
    r[5] = s->r10; r[6] = s->r9; r[7] = s->r8; r[8] = s->rdi; r[9] = s->rsi;
    r[10] = s->rbp; r[11] = s->rdx; r[12] = s->rcx; r[13] = s->rbx; r[14] = s->rax;
    context->rip = s->rip;
    context->rsp = s->rsp;
    context->rflags = (s->rflags & USER_FLAGS) | 0x202u;
    blocked[task] = saved.mask & ~UNBLOCKABLE;
    saved.stack.flags &= ~SS_ONSTACK;
    altstacks[task] = saved.stack;
    update_work(task);
    return 1;
}

/* ---- Syscalls -------------------------------------------------------------- */

int64_t linux_signal_action(uint64_t number, uint64_t user_new, uint64_t user_old, uint64_t size)
{
    uint32_t pid = linux_task_pid(task_current_id());
    if (size != 8 || !number || number > SIGNAL_COUNT || !valid_pid(pid)) return -EINVAL;
    signal_action_t *action = &actions[pid - 1u][number - 1u], replacement, previous = *action;
    if (user_new) {
        if (UNBLOCKABLE & BIT(number)) return -EINVAL;
        if (!memory_copy_from_user(&replacement, user_new, sizeof(replacement))) return -EFAULT;
    }
    if (user_old && !memory_copy_to_user(user_old, &previous, sizeof(previous))) return -EFAULT;
    if (!user_new) return 0;
    replacement.mask &= ~UNBLOCKABLE;
    *action = replacement;
    if (ignored(pid, (uint32_t)number)) { /* pendentes de um sinal ignorado somem */
        drop_pending(pid, BIT(number));
    }
    return 0;
}

int64_t linux_signal_mask(uint64_t how, uint64_t user_new, uint64_t user_old, uint64_t size)
{
    unsigned int task = task_current_id();
    uint64_t set = 0, previous = blocked[task];
    if (size != 8) return -EINVAL;
    if (user_new) {
        if (!memory_copy_from_user(&set, user_new, sizeof(set))) return -EFAULT;
        if (how > 2) return -EINVAL;
    }
    if (user_old && !memory_copy_to_user(user_old, &previous, sizeof(previous))) return -EFAULT;
    if (!user_new) return 0;
    if (how == 0) blocked[task] |= set;            /* SIG_BLOCK */
    else if (how == 1) blocked[task] &= ~set;      /* SIG_UNBLOCK */
    else blocked[task] = set;                      /* SIG_SETMASK */
    blocked[task] &= ~UNBLOCKABLE;
    update_work(task);
    return 0;
}

int64_t linux_signal_temporary_mask(uint64_t user_mask, uint64_t size)
{
    unsigned int task = task_current_id();
    uint64_t set;
    if (size != 8) return -EINVAL;
    if (!memory_copy_from_user(&set, user_mask, sizeof(set))) return -EFAULT;
    saved_mask[task] = blocked[task];
    restore_mask[task] = 1;
    blocked[task] = set & ~UNBLOCKABLE;
    update_work(task);
    return 0;
}

int64_t linux_signal_pending_set(uint64_t user_set, uint64_t size)
{
    unsigned int task = task_current_id();
    uint32_t pid = linux_task_pid(task);
    if (size > 8 || !valid_pid(pid)) return -EINVAL;
    uint64_t set = (thread_pending[task] | process_pending[pid - 1u]) & blocked[task];
    return memory_copy_to_user(user_set, &set, (size_t)size) ? 0 : -EFAULT;
}

int64_t linux_signal_altstack(uint64_t user_new, uint64_t user_old, uint64_t stack_pointer)
{
    signal_stack_t *stack = &altstacks[task_current_id()], replacement, previous = *stack;
    int active = on_altstack(stack, stack_pointer);
    if (active) previous.flags |= SS_ONSTACK;
    if (user_new) {
        if (!memory_copy_from_user(&replacement, user_new, sizeof(replacement))) return -EFAULT;
        if (active) return -EPERM;
        uint32_t mode = replacement.flags & ~SS_AUTODISARM;
        if (mode != 0 && mode != SS_ONSTACK && mode != SS_DISABLE) return -EINVAL;
        if (mode == SS_DISABLE) replacement = (signal_stack_t){ .flags = SS_DISABLE };
        else {
            if (replacement.size < MINIMUM_ALTSTACK) return -ENOMEM;
            if (replacement.base >= MAIOS_USER_LIMIT ||
                replacement.size > MAIOS_USER_LIMIT - replacement.base) return -EINVAL;
            replacement.flags &= SS_AUTODISARM;
            replacement.padding = 0;
        }
    }
    if (user_old && !memory_copy_to_user(user_old, &previous, sizeof(previous))) return -EFAULT;
    if (user_new) *stack = replacement;
    return 0;
}

int linux_signal_waiting(uint64_t set)
{
    unsigned int task = task_current_id();
    uint32_t pid = linux_task_pid(task);
    return valid_pid(pid) && ((thread_pending[task] | process_pending[pid - 1u]) & set) != 0;
}

int linux_signal_take(uint64_t set, uint8_t record[LINUX_SIGNALFD_RECORD])
{
    unsigned int task = task_current_id();
    uint32_t pid = linux_task_pid(task);
    linux_siginfo_t info;
    uint32_t number = valid_pid(pid) ? dequeue(task, pid, set, &info) : 0;
    if (!number) return 0;
    for (unsigned int i = 0; i < LINUX_SIGNALFD_RECORD; ++i) record[i] = 0;
    put32(record, number);                      /* ssi_signo */
    put32(record + 8, (uint32_t)info.code);
    if (is_fault(number, &info)) {
        put32(record + 72, (uint32_t)info.value); /* ssi_addr */
        put32(record + 76, (uint32_t)(info.value >> 32));
        return 1;
    }
    put32(record + (info.code == -2 ? 24 : 12), (uint32_t)info.pid); /* ssi_tid (SI_TIMER) ou ssi_pid */
    if (number == LINUX_SIGCHLD) {
        put32(record + 40, (uint32_t)info.status);
        return 1;
    }
    put32(record + 44, (uint32_t)info.value);   /* ssi_int e ssi_ptr: o mesmo sigval */
    put32(record + 48, (uint32_t)info.value);
    put32(record + 52, (uint32_t)(info.value >> 32));
    return 1;
}

int64_t linux_signal_wait(uint64_t user_set, uint64_t user_info, uint64_t deadline, uint64_t size)
{
    static uint8_t wait_keys[MAIOS_TASK_LIMIT];
    static volatile uint32_t unchanged;
    unsigned int task = task_current_id();
    uint32_t pid = linux_task_pid(task);
    uint64_t set;
    if (size != 8 || !valid_pid(pid)) return -EINVAL;
    if (!memory_copy_from_user(&set, user_set, sizeof(set))) return -EFAULT;
    set &= ~UNBLOCKABLE;
    int64_t result;
    waited[task] = set;
    for (;;) {
        linux_siginfo_t info;
        uint32_t number = dequeue(task, pid, set, &info);
        if (number) {
            uint8_t bytes[128];
            build_info(bytes, number, &info);
            result = user_info && !memory_copy_to_user(user_info, bytes, sizeof(bytes))
                ? -EFAULT : (int64_t)number;
            break;
        }
        if (linux_signal_interrupted()) { result = -LINUX_EINTR; break; }
        if (scheduler_ticks() >= deadline) { result = -EAGAIN; break; }
        task_set_interruptible(1);
        (void)task_block_on_if_u32_unchanged((uint64_t)(uintptr_t)&wait_keys[task],
                                             &unchanged, 0, deadline);
        task_set_interruptible(0);
    }
    waited[task] = 0;
    return result;
}
