#include <stdint.h>
#include <string.h>
#include "percpu.h"
#include "klock.h"
#include "fslock.h"
#include "linux_compat.h"
#include "maios_display.h"
#include "memory.h"
#include "linux_fs.h"
#include "linux_proc.h"
#include "linux_elf.h"
#include "linux_socket.h"
#include "linux_pty.h"
#include "linux_memfd.h"
#include "linux_job.h"
#include "linux_signal.h"
#include "linux_object.h"
#include "linux_console.h"

#include "scheduler.h"

extern int maios_ssh_django_runserver(void);
extern int maios_ssh_django_stop(void);
static void linux_print_hex64(uint64_t value);
static void linux_trace_write(const char *text, size_t length);
static void linux_trace_hex64(uint64_t value);
extern void maios_debug_write(const char *text, size_t length);

#define LINUX_ENOSYS 38
#define LINUX_EBADF 9
#define LINUX_AT_FDCWD ((uint64_t)(int64_t)-100)
/* Volta ao usuário pelos campos iret_* e fpu da área de syscall (boot.s). */
#define LINUX_IRET_SENTINEL ((int64_t)0x8000000000000001ull)
#define MSR_EFER 0xC0000080u
#define MSR_FS_BASE 0xC0000100u
#define MSR_STAR 0xC0000081u
#define MSR_LSTAR 0xC0000082u
#define MSR_FMASK 0xC0000084u
#define MSR_GS_BASE 0xC0000101u
#define MSR_KERNEL_GS_BASE 0xC0000102u
#define ARCH_SET_GS 0x1001u
#define ARCH_SET_FS 0x1002u
#define ARCH_GET_FS 0x1003u
#define ARCH_GET_GS 0x1004u

/* Área de syscall de cada TAREFA (o nome é histórico): o GS base aponta para
 * a da tarefa atual e o escalonador o troca junto com a tarefa, então ela não
 * serve como dado por CPU. O estado por CPU fica em percpu.h. */
typedef struct {
    uint64_t user_rsp, kernel_rsp, unused[3];
    uint64_t iret_rip, iret_rflags, padding;
    uint8_t fpu[512] __attribute__((aligned(64)));
    uint64_t fault_vector, fault_error, fault_address;
} syscall_cpu_t;
/* Deslocamentos usados em boot.s. */
_Static_assert(offsetof(syscall_cpu_t, iret_rip) == 40 && offsetof(syscall_cpu_t, iret_rflags) == 48 &&
               offsetof(syscall_cpu_t, fpu) == 64 && offsetof(syscall_cpu_t, fault_vector) == 576 &&
               offsetof(syscall_cpu_t, fault_error) == 584 &&
               offsetof(syscall_cpu_t, fault_address) == 592, "boot.s");
#define LINUX_THREAD_STACK_SIZE 65536u
static syscall_cpu_t syscall_cpus[MAIOS_TASK_LIMIT];
static uint8_t linux_thread_stacks[MAIOS_TASK_LIMIT][LINUX_THREAD_STACK_SIZE]
    __attribute__((aligned(16)));
static uint64_t linux_thread_clear_tid[MAIOS_TASK_LIMIT];
static uint32_t linux_timer_ids[16];
typedef struct {
    uint32_t id, clock_id, notify, signal_number, target_tid, owner_pid;
    uint64_t signal_value, deadline, interval;
    uint8_t active;
} linux_posix_timer_t;
typedef struct {
    uint64_t address_space;
    uint64_t vfork_generation;
    uint32_t parent_pid;
    uint32_t exit_status;
    uint32_t job_status; /* parou ou continuou, no formato do wait; 0: já relatado */
    uint8_t used;
    uint8_t exited;
    uint8_t leader_exited;
    uint8_t vfork_active;
    uint8_t launched;   /* de linux_launch(): quem o recolhe é uma tarefa do kernel */
    uint8_t console;
    uint8_t owner;
} linux_process_t;
static linux_posix_timer_t linux_timers[16];
/* setitimer(ITIMER_REAL) e alarm, por processo (índice pid - 1), em ticks. */
static struct { uint64_t deadline, interval; } linux_alarms[MAIOS_TASK_LIMIT];
/* Índice pid - 1. O pid 1 é um init sem programa: existe sempre, e os órfãos são
 * dele. A tarefa 0 nunca roda um programa Linux. */
static linux_process_t linux_processes[MAIOS_TASK_LIMIT];
static uint8_t linux_wait_keys[MAIOS_TASK_LIMIT];
static volatile uint64_t linux_wait_generations[MAIOS_TASK_LIMIT];
uint32_t linux_process_pids[MAIOS_TASK_LIMIT];
static uint32_t linux_children_ticks[MAIOS_TASK_LIMIT]; /* CPU dos filhos já recolhidos */
static unsigned int linux_lifecycle_trace_count;
static unsigned int linux_wait_trace_count;
static unsigned int linux_clone_trace_count;
static unsigned int linux_resource_path_trace_count;
typedef struct {
    uint64_t program_break;
    uint64_t mmap_cursor;
} linux_vm_layout_t;

static linux_vm_layout_t linux_vm_layouts[MAIOS_TASK_LIMIT];

static linux_vm_layout_t *linux_vm_layout(unsigned int task)
{
    uint32_t pid = linux_process_pids[task];
    return &linux_vm_layouts[pid ? pid - 1 : task];
}
#define TTY_ISIG 0x1u
#define TTY_ICANON 0x2u
#define TTY_ECHO 0x8u
#define TTY_NOFLSH 0x80u
#define TTY_TOSTOP 0x100u
#define TTY_INTR 3u
#define TTY_QUIT 28u
#define TTY_SUSP 26u
#define TTY_LFLAG (TTY_ECHO | TTY_ICANON | TTY_ISIG)
#define TTY_IFLAG 0x500u /* ICRNL | IXON */
extern int maios_background_ssh_context(void);

typedef struct {
    uint32_t lflag, iflag;
    uint8_t input[1024];  /* teclas que nenhum programa consumiu ainda */
    size_t head, count;
    uint8_t line[1024];
    size_t length, offset;
    uint8_t ready;        /* a linha terminou (Enter ou Ctrl+D) */
} console_tty_t;
/* O último é o dos programas sem terminal. */
static console_tty_t console_ttys[LINUX_CONSOLES + 1];

unsigned int linux_task_console(unsigned int task)
{
    uint32_t pid = task < MAIOS_TASK_LIMIT ? linux_process_pids[task] : 0;
    return pid ? linux_processes[pid - 1u].console : LINUX_CONSOLE_NONE;
}

unsigned int linux_task_owner(unsigned int task)
{
    uint32_t pid = task < MAIOS_TASK_LIMIT ? linux_process_pids[task] : 0;
    return pid ? linux_processes[pid - 1u].owner : LINUX_OWNER_NONE;
}

unsigned int linux_group_console(unsigned int group)
{
    for (unsigned int task = 1; task < MAIOS_TASK_LIMIT; ++task)
        if (linux_process_pids[task] && task_linux_files_group(task) == group) return linux_task_console(task);
    return LINUX_CONSOLE_NONE;
}

static unsigned int tty_index(void)
{
    unsigned int console = linux_task_console(task_current_id());
    return console < LINUX_CONSOLES ? console : LINUX_CONSOLES;
}

linux_tty_t *linux_process_tty(void) { return &linux_console_ttys[tty_index()]; }

static void tty_flush(console_tty_t *tty)
{
    tty->head = tty->count = 0;
    tty->length = tty->offset = 0;
    tty->ready = 0;
}

static void tty_push(console_tty_t *tty, uint8_t byte)
{
    if (tty->count == sizeof(tty->input)) return;
    tty->input[(tty->head + tty->count++) % sizeof(tty->input)] = byte;
}

size_t linux_console_room(unsigned int console)
{
    return sizeof(console_ttys[0].input) - console_ttys[console].count;
}

void linux_console_input(unsigned int console, const uint8_t *text, size_t length)
{
    console_tty_t *tty = &console_ttys[console];
    for (size_t i = 0; i < length; ++i) {
        uint8_t key = text[i];
        if ((tty->lflag & TTY_ISIG) && (key == TTY_INTR || key == TTY_QUIT || key == TTY_SUSP)) {
            char echo[2] = {'^', (char)(key + '@')};
            if (!(tty->lflag & TTY_NOFLSH)) tty_flush(tty);
            if (tty->lflag & TTY_ECHO) maios_console_write(console, echo, sizeof(echo));
            const linux_siginfo_t info = { .code = 0x80 }; /* SI_KERNEL */
            (void)linux_job_signal(linux_console_ttys[console].foreground, key == TTY_INTR ? LINUX_SIGINT :
                                   key == TTY_QUIT ? LINUX_SIGQUIT : LINUX_SIGTSTP, &info);
        } else tty_push(tty, key);
    }
    if (length) io_event_signal();
}

void linux_console_reply(unsigned int console, const char *text, size_t length)
{
    for (size_t i = 0; i < length; ++i) tty_push(&console_ttys[console], (uint8_t)text[i]);
    if (length) io_event_signal();
}

int linux_console_take(unsigned int console)
{
    console_tty_t *tty = &console_ttys[console];
    if (!tty->count) return -1;
    int byte = tty->input[tty->head];
    tty->head = (tty->head + 1u) % sizeof(tty->input);
    --tty->count;
    return byte;
}

void linux_console_restart(unsigned int console)
{
    tty_flush(&console_ttys[console]);
    console_ttys[console].lflag = TTY_LFLAG;
    console_ttys[console].iflag = TTY_IFLAG;
}

void linux_console_resized(unsigned int console)
{
    const linux_siginfo_t info = { .code = 0x80 }; /* SI_KERNEL */
    scheduler_critical_enter();
    (void)linux_job_signal(linux_console_ttys[console].foreground, LINUX_SIGWINCH, &info);
    scheduler_critical_leave();
}

void linux_console_hangup(unsigned int console)
{
    scheduler_critical_enter();
    linux_tty_hangup(&linux_console_ttys[console]);
    /* Quem continuar roda sem terminal: o console vai ser de outra janela. */
    for (unsigned int i = 0; i < MAIOS_TASK_LIMIT; ++i)
        if (linux_processes[i].used && linux_processes[i].console == console)
            linux_processes[i].console = LINUX_CONSOLE_NONE;
    tty_flush(&console_ttys[console]);
    io_event_signal();
    scheduler_critical_leave();
}

/* The Enter key is a carriage return, as on a real terminal; like Linux, the
 * tty turns it into '\n' only while ICRNL is set. Raw-mode programs (nano)
 * clear ICRNL and expect '\r': '\n' would be Ctrl+J. -1: nothing typed. */
static int tty_next_char(unsigned int console)
{
    const console_tty_t *tty = &console_ttys[console];
    int ch;
    while ((ch = linux_console_take(console)) >= 0) {
        if (ch == '\n') ch = '\r';
        if (ch == '\r' && (tty->iflag & 0x80u)) continue;      /* IGNCR */
        if (ch == '\r' && (tty->iflag & 0x100u)) ch = '\n';   /* ICRNL */
        return ch;
    }
    return -1;
}

static void tty_echo(unsigned int console, int ch)
{
    char text[2] = {(char)ch, 0};
    size_t length = 1;
    if (!(console_ttys[console].lflag & TTY_ECHO)) return;
    if (ch == 0x1b) { text[0] = '^'; text[1] = '['; length = 2; }
    else if (ch == 0x7f) text[0] = '\b';
    else if (ch < 0x20 && ch != '\n' && ch != '\r' && ch != '\b' && ch != '\t') return;
    maios_console_write(console, text, length);
}

static int tty_input_ready(void)
{
    unsigned int console = tty_index();
    return console_ttys[console].count || console_ttys[console].ready || console == LINUX_CONSOLES;
}

/* read() do console: dorme até chegar uma tecla ou um sinal. */
static int64_t tty_read(uint64_t address, uint64_t count)
{
    unsigned int console = tty_index();
    console_tty_t *tty = &console_ttys[console];
    if (!count || console == LINUX_CONSOLES) return 0;
    for (;;) {
        int64_t allowed = linux_tty_access(&linux_console_ttys[console], LINUX_SIGTTIN);
        if (allowed) return allowed;
        uint32_t seen = io_event_generation();
        int ch;
        if (!(tty->lflag & TTY_ICANON)) {
            if ((ch = tty_next_char(console)) >= 0) {
                uint8_t byte = (uint8_t)ch;
                tty_echo(console, ch);
                return memory_copy_to_user(address, &byte, 1) ? 1 : -14;
            }
        } else {
            while (!tty->ready && (ch = tty_next_char(console)) >= 0) {
                if (ch == '\b' || ch == 0x7f) {
                    if (!tty->length) continue;
                    while (tty->length > 1u && (tty->line[tty->length - 1u] & 0xc0u) == 0x80u) --tty->length;
                    --tty->length;
                    tty_echo(console, ch);
                    continue;
                }
                if (ch == 4) { tty->ready = 1; break; }
                tty_echo(console, ch);
                tty->line[tty->length++] = (uint8_t)ch;
                if (ch == '\n' || tty->length == sizeof(tty->line)) tty->ready = 1;
            }
            if (tty->ready) {
                size_t length = tty->length - tty->offset;
                if (length > count) length = (size_t)count;
                if (!memory_copy_to_user(address, tty->line + tty->offset, length)) return -14;
                tty->offset += length;
                if (tty->offset == tty->length) {
                    tty->length = tty->offset = 0;
                    tty->ready = 0;
                }
                return (int64_t)length;
            }
        }
        if (linux_signal_interrupted()) return -LINUX_ERESTARTSYS;
        (void)io_event_wait(seen, UINT64_MAX);
    }
}

static int64_t tty_write(uint64_t address, uint64_t count)
{
    unsigned int console = tty_index();
    if (console_ttys[console].lflag & TTY_TOSTOP) {
        int64_t allowed = linux_tty_access(&linux_console_ttys[console], LINUX_SIGTTOU);
        if (allowed) return allowed;
    }
    char buffer[256];
    uint64_t done = 0;
    while (done < count) {
        size_t size = count - done < sizeof(buffer) ? (size_t)(count - done) : sizeof(buffer);
        if (!memory_copy_from_user(buffer, address + done, size)) return done ? (int64_t)done : -14;
        maios_console_write(linux_task_console(task_current_id()), buffer, size);
        done += size;
    }
    return (int64_t)done;
}
static void wrmsr64(uint32_t msr, uint64_t value);
static uint64_t rdmsr64(uint32_t msr);

static int linux_cpu_has_rdrand(void)
{
    uint32_t eax = 1, ebx, ecx, edx;
    __asm__ volatile("cpuid" : "+a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx));
    (void)ebx;
    (void)edx;
    return (ecx & (1u << 30)) != 0;
}

static int linux_random_u64(uint64_t *value)
{
    for (unsigned int retry = 0; retry < 10; ++retry) {
        unsigned char ready;
        uint64_t result;
        __asm__ volatile("rdrand %0; setc %1" : "=r"(result), "=qm"(ready));
        if (ready) {
            *value = result;
            return 1;
        }
    }
    return 0;
}

static uint64_t linux_fallback_random(void)
{
    /* splitmix64 over a state perturbed by the TSC on every call. */
    static uint64_t state = 0x9e3779b97f4a7c15ull;
    uint32_t low, high;
    __asm__ volatile("rdtsc" : "=a"(low), "=d"(high));
    state += 0x9e3779b97f4a7c15ull ^ (((uint64_t)high << 32) | low);
    uint64_t z = state;
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
    return z ^ (z >> 31);
}

void linux_random_bytes(uint8_t *buffer, size_t length)
{
    static int has_rdrand = -1;
    if (has_rdrand < 0) has_rdrand = linux_cpu_has_rdrand();
    size_t done = 0;
    while (done < length) {
        uint64_t value;
        if (!has_rdrand || !linux_random_u64(&value)) value = linux_fallback_random();
        size_t count = length - done < sizeof(value) ? length - done : sizeof(value);
        for (size_t i = 0; i < count; ++i) buffer[done + i] = (uint8_t)(value >> (8u * i));
        done += count;
    }
}

/* Nonblocking event counters used by the curl multi event loop. */
#define EVENTFD_FIRST 128u
#define EVENTFD_COUNT 8u
#define EVENTFD_OBJECT_COUNT 64u
#define EVENTFD_NONBLOCK 0x800u
#define EVENTFD_CLOEXEC 0x80000u
static struct {
    uint64_t value;
    uint16_t references;
    uint8_t used, nonblock;
} eventfds[EVENTFD_OBJECT_COUNT];
static uint8_t task_event_fds[MAIOS_TASK_LIMIT][EVENTFD_COUNT];

#define EPOLL_FD_FIRST 136u
#define EPOLL_COUNT 8u
#define EPOLL_OBJECT_COUNT 64u
#define EPOLL_WATCH_COUNT 256u
#define EPOLL_DISARMED 0x40000000u /* só EPOLLONESHOT: já avisou, espera EPOLL_CTL_MOD */
static int linux_fd_valid(uint64_t fd);
static int eventfd_index(uint64_t fd);
typedef struct __attribute__((packed)) { uint32_t events; uint64_t data; } linux_epoll_event_t;
typedef struct { int32_t fd; uint32_t events; uint64_t data; uint8_t used, owner; } linux_epoll_watch_t;
typedef struct {
    linux_epoll_watch_t watches[EPOLL_WATCH_COUNT];
    uint16_t references;
    uint8_t used, cloexec;
} linux_epoll_t;
static linux_epoll_t epolls[EPOLL_OBJECT_COUNT];
static uint8_t task_epoll_fds[MAIOS_TASK_LIMIT][EPOLL_COUNT];

static int epoll_index(uint64_t fd)
{
    if (fd < EPOLL_FD_FIRST || fd >= EPOLL_FD_FIRST + EPOLL_COUNT) return -1;
    unsigned int task = task_linux_files_group(task_current_id()), slot = (unsigned int)fd - EPOLL_FD_FIRST;
    if (task >= MAIOS_TASK_LIMIT || !task_epoll_fds[task][slot]) return -1;
    unsigned int index = task_epoll_fds[task][slot] - 1u;
    return epolls[index].used ? (int)index : -1;
}

static int64_t epoll_create_linux(uint64_t flags)
{
    if (flags & ~0x80000ull) return -22;
    unsigned int task = task_linux_files_group(task_current_id());
    if (task >= MAIOS_TASK_LIMIT) return -24;
    unsigned int slot = 0;
    while (slot < EPOLL_COUNT && task_epoll_fds[task][slot]) ++slot;
    if (slot == EPOLL_COUNT) return -24;
    for (unsigned int i = 0; i < EPOLL_OBJECT_COUNT; ++i) {
        if (epolls[i].used) continue;
        epolls[i] = (linux_epoll_t){ .references = 1, .used = 1,
                                     .cloexec = (flags & 0x80000u) != 0 };
        task_epoll_fds[task][slot] = (uint8_t)(i + 1u);
        return EPOLL_FD_FIRST + slot;
    }
    return -24;
}

static void epoll_process_fork(unsigned int parent, unsigned int child)
{
    if (parent >= MAIOS_TASK_LIMIT || child >= MAIOS_TASK_LIMIT) return;
    parent = task_linux_files_group(parent);
    child = task_linux_files_group(child);
    if (parent >= MAIOS_TASK_LIMIT || child >= MAIOS_TASK_LIMIT) return;
    for (unsigned int i = 0; i < EPOLL_COUNT; ++i) {
        uint8_t reference = task_epoll_fds[parent][i];
        task_epoll_fds[child][i] = reference;
        if (reference && epolls[reference - 1u].references != UINT16_MAX)
            ++epolls[reference - 1u].references;
    }
}

static void epoll_process_exit(unsigned int task, int last_group_reference)
{
    if (task >= MAIOS_TASK_LIMIT || !last_group_reference) return;
    for (unsigned int i = 0; i < EPOLL_COUNT; ++i) {
        uint8_t reference = task_epoll_fds[task][i];
        task_epoll_fds[task][i] = 0;
        if (reference && epolls[reference - 1u].references &&
            --epolls[reference - 1u].references == 0)
            epolls[reference - 1u] = (linux_epoll_t){0};
    }
}

static int64_t epoll_close_linux(uint64_t fd)
{
    int index = epoll_index(fd);
    if (index < 0) return -LINUX_EBADF;
    unsigned int task = task_linux_files_group(task_current_id()), slot = (unsigned int)fd - EPOLL_FD_FIRST;
    task_epoll_fds[task][slot] = 0;
    if (epolls[index].references && --epolls[index].references == 0)
        epolls[index] = (linux_epoll_t){0};
    return 0;
}

/* Um descritor fechado sai dos epolls em que este processo o registrou; a cópia
 * herdada por um filho não conta (owner). */
static void epoll_forget(uint64_t fd)
{
    unsigned int group = task_linux_files_group(task_current_id());
    for (unsigned int e = 0; e < EPOLL_OBJECT_COUNT; ++e) {
        if (!epolls[e].used) continue;
        for (unsigned int i = 0; i < EPOLL_WATCH_COUNT; ++i) {
            linux_epoll_watch_t *watch = &epolls[e].watches[i];
            if (watch->used && watch->owner == group && watch->fd == (int32_t)fd) watch->used = 0;
        }
    }
}

static int epoll_fd_event(uint64_t fd, uint32_t requested, uint32_t *ready)
{
    *ready = 0;
    if (!linux_fd_valid(fd)) { *ready = 0x20u; return 1; }
    int event = eventfd_index(fd);
    if (event >= 0) {
        if (eventfds[event].value) *ready |= 0x001u;
        if (eventfds[event].value < UINT64_MAX - 1u) *ready |= 0x004u;
    } else if (linux_socket_fd_valid(fd)) {
        *ready = linux_socket_poll(fd);
    } else if (linux_pty_fd_valid(fd)) {
        if (linux_pty_read_ready(fd)) *ready |= 0x001u;
        if (linux_pty_write_ready(fd)) *ready |= 0x004u;
    } else if (linux_memfd_fd_valid(fd) || linux_fs_fd_redirected(fd)) {
        *ready |= 0x005u;
    } else if (linux_fs_fd_console(fd)) {
        *ready |= 0x004u;
        if (tty_input_ready()) *ready |= 0x001u;
    } else if (linux_fs_fd_valid(fd)) {
        *ready |= 0x005u;
    }
    *ready &= requested | 0x038u;
    return *ready != 0;
}

static int64_t epoll_ctl_linux(uint64_t epfd, uint64_t operation,
                               uint64_t fd, uint64_t event_address)
{
    int index = epoll_index(epfd);
    if (index < 0 || epoll_index(fd) >= 0 || (int32_t)fd < 0 || !linux_fd_valid(fd))
        return -LINUX_EBADF;
    linux_epoll_t *epoll = &epolls[index];
    int found = -1, free_slot = -1;
    for (unsigned int i = 0; i < EPOLL_WATCH_COUNT; ++i) {
        if (epoll->watches[i].used && epoll->watches[i].fd == (int32_t)fd) found = (int)i;
        if (!epoll->watches[i].used && free_slot < 0) free_slot = (int)i;
    }
    if (operation == 2) { /* EPOLL_CTL_DEL */
        if (found < 0) return -2;
        epoll->watches[found].used = 0;
        return 0;
    }
    if (!event_address) return -14;
    linux_epoll_event_t event;
    if (!memory_copy_from_user(&event, event_address, sizeof(event))) return -14;
    if (operation == 1) { /* EPOLL_CTL_ADD */
        if (found >= 0) return -17;
        if (free_slot < 0) return -28;
        found = free_slot;
    } else if (operation != 3) return -22; /* EPOLL_CTL_MOD */
    else if (found < 0) return -2;
    epoll->watches[found] = (linux_epoll_watch_t){
        .fd = (int32_t)fd, .events = event.events, .data = event.data, .used = 1,
        .owner = (uint8_t)task_linux_files_group(task_current_id())
    };
    return 0;
}

static int64_t epoll_wait_linux(uint64_t epfd, uint64_t output, uint64_t maximum,
                                int64_t timeout_ms)
{
    int index = epoll_index(epfd);
    if (index < 0) return -LINUX_EBADF;
    if (!output || (int32_t)maximum <= 0) return -22;
    if (maximum > EPOLL_WATCH_COUNT) maximum = EPOLL_WATCH_COUNT;
    uint64_t start = scheduler_ticks();
    uint64_t timeout_ticks = timeout_ms < 0 ? UINT64_MAX : ((uint64_t)timeout_ms + 9u) / 10u;
    for (;;) {
        uint32_t seen = io_event_generation();
        linux_epoll_event_t ready_events[EPOLL_WATCH_COUNT];
        uint16_t reported[EPOLL_WATCH_COUNT];
        unsigned int count = 0;
        linux_epoll_t *epoll = &epolls[index];
        for (unsigned int i = 0; i < EPOLL_WATCH_COUNT && count < maximum; ++i) {
            linux_epoll_watch_t *watch = &epoll->watches[i];
            if (!watch->used || watch->events == EPOLL_DISARMED) continue;
            uint32_t ready;
            if (!epoll_fd_event((uint32_t)watch->fd, watch->events, &ready)) continue;
            reported[count] = (uint16_t)i;
            ready_events[count++] = (linux_epoll_event_t){ .events = ready, .data = watch->data };
        }
        if (count) {
            size_t bytes = count * sizeof(ready_events[0]);
            if (!memory_copy_to_user(output, ready_events, bytes)) return -14;
            for (unsigned int i = 0; i < count; ++i) /* EPOLLONESHOT: até o próximo CTL_MOD */
                if (epoll->watches[reported[i]].events & 0x40000000u)
                    epoll->watches[reported[i]].events = EPOLL_DISARMED;
            return count;
        }
        if (!timeout_ticks || (timeout_ticks != UINT64_MAX &&
            scheduler_ticks() - start >= timeout_ticks)) return 0;
        if (linux_signal_interrupted()) return -LINUX_EINTR;
        /* Dorme até um evento de E/S (ou um tick, para fontes que não avisam
         * e para o prazo); o valor lido antes da varredura evita perder um
         * evento que chegou no meio dela. */
        (void)io_event_wait(seen, scheduler_ticks() + 1u);
    }
}

static int eventfd_index(uint64_t fd)
{
    if (fd < EVENTFD_FIRST || fd >= EVENTFD_FIRST + EVENTFD_COUNT) return -1;
    unsigned int task = task_linux_files_group(task_current_id()), slot = (unsigned int)fd - EVENTFD_FIRST;
    if (task >= MAIOS_TASK_LIMIT || !task_event_fds[task][slot]) return -1;
    unsigned int index = task_event_fds[task][slot] - 1u;
    return eventfds[index].used ? (int)index : -1;
}

static int64_t eventfd_create(uint64_t initial, uint64_t flags)
{
    if (flags & ~(EVENTFD_NONBLOCK | EVENTFD_CLOEXEC)) return -22;
    unsigned int task = task_linux_files_group(task_current_id());
    if (task >= MAIOS_TASK_LIMIT) return -24;
    unsigned int slot = 0, object = 0;
    while (slot < EVENTFD_COUNT && task_event_fds[task][slot]) ++slot;
    while (object < EVENTFD_OBJECT_COUNT && eventfds[object].used) ++object;
    if (slot == EVENTFD_COUNT || object == EVENTFD_OBJECT_COUNT) return -24;
    eventfds[object] = (__typeof__(eventfds[0])){
        .value = (uint32_t)initial, .references = 1, .used = 1,
        .nonblock = (flags & EVENTFD_NONBLOCK) != 0
    };
    task_event_fds[task][slot] = (uint8_t)(object + 1);
    return EVENTFD_FIRST + slot;
}

static int64_t eventfd_dup_min(uint64_t fd, uint64_t minimum)
{
    int index = eventfd_index(fd);
    unsigned int task = task_linux_files_group(task_current_id());
    if (index < 0) return -LINUX_EBADF;
    for (unsigned int slot = 0; slot < EVENTFD_COUNT; ++slot) {
        uint64_t candidate = EVENTFD_FIRST + slot;
        if (candidate < minimum || task_event_fds[task][slot]) continue;
        if (eventfds[index].references == UINT16_MAX) return -24;
        task_event_fds[task][slot] = (uint8_t)(index + 1);
        ++eventfds[index].references;
        return (int64_t)candidate;
    }
    return -24;
}

static int64_t eventfd_dup_to(uint64_t fd, uint64_t target)
{
    int index = eventfd_index(fd);
    unsigned int task = task_linux_files_group(task_current_id());
    if (index < 0) return -LINUX_EBADF;
    if (target < EVENTFD_FIRST || target >= EVENTFD_FIRST + EVENTFD_COUNT) return -LINUX_EBADF;
    if (target == fd) return (int64_t)target;
    unsigned int slot = (unsigned int)target - EVENTFD_FIRST;
    if (task_event_fds[task][slot]) {
        unsigned int old = task_event_fds[task][slot] - 1u;
        task_event_fds[task][slot] = 0;
        if (eventfds[old].references && --eventfds[old].references == 0)
            eventfds[old] = (__typeof__(eventfds[0])){0};
    }
    if (eventfds[index].references == UINT16_MAX) return -24;
    task_event_fds[task][slot] = (uint8_t)(index + 1);
    ++eventfds[index].references;
    return (int64_t)target;
}

static int64_t eventfd_close(uint64_t fd)
{
    if (fd < EVENTFD_FIRST || fd >= EVENTFD_FIRST + EVENTFD_COUNT) return -LINUX_EBADF;
    unsigned int task = task_linux_files_group(task_current_id()), slot = (unsigned int)fd - EVENTFD_FIRST;
    if (task >= MAIOS_TASK_LIMIT || !task_event_fds[task][slot]) return -LINUX_EBADF;
    unsigned int index = task_event_fds[task][slot] - 1u;
    task_event_fds[task][slot] = 0;
    if (eventfds[index].references && --eventfds[index].references == 0)
        eventfds[index] = (__typeof__(eventfds[0])){0};
    return 0;
}

static void eventfd_process_fork(unsigned int parent, unsigned int child)
{
    if (parent >= MAIOS_TASK_LIMIT || child >= MAIOS_TASK_LIMIT) return;
    parent = task_linux_files_group(parent);
    child = task_linux_files_group(child);
    if (parent >= MAIOS_TASK_LIMIT || child >= MAIOS_TASK_LIMIT) return;
    for (unsigned int slot = 0; slot < EVENTFD_COUNT; ++slot) {
        uint8_t reference = task_event_fds[parent][slot];
        task_event_fds[child][slot] = reference;
        if (reference && eventfds[reference - 1u].references != UINT16_MAX)
            ++eventfds[reference - 1u].references;
    }
}

static void eventfd_process_exit(unsigned int task, int last_group_reference)
{
    if (task >= MAIOS_TASK_LIMIT || !last_group_reference) return;
    for (unsigned int slot = 0; slot < EVENTFD_COUNT; ++slot) {
        uint8_t reference = task_event_fds[task][slot];
        task_event_fds[task][slot] = 0;
        if (reference && eventfds[reference - 1u].references &&
            --eventfds[reference - 1u].references == 0)
            eventfds[reference - 1u] = (__typeof__(eventfds[0])){0};
    }
}

static int64_t eventfd_io(int index, uint64_t address, uint64_t size, int write)
{
    if (size < sizeof(uint64_t)) return -22;
    uint64_t value = eventfds[index].value;
    if (write) {
        uint64_t increment;
        if (!memory_copy_from_user(&increment, address, sizeof(increment))) return -14;
        if (increment == UINT64_MAX) return -22;
        if (increment > UINT64_MAX - 1u - value) return -11;
        eventfds[index].value += increment;
        io_event_signal();
    } else {
        while (!value && !eventfds[index].nonblock && eventfds[index].used) {
            uint32_t seen = io_event_generation();
            value = eventfds[index].value;
            if (value) break;
            if (linux_signal_interrupted()) return -LINUX_ERESTARTSYS;
            io_event_wait(seen, scheduler_ticks() + 1u);
            value = eventfds[index].value;
        }
        if (!eventfds[index].used) return -LINUX_EBADF;
        if (!value) return -11;
        if (!memory_copy_to_user(address, &value, sizeof(value))) return -14;
        eventfds[index].value = 0;
    }
    return sizeof(value);
}

static int linux_fd_valid(uint64_t fd)
{
    return fd < 3 || eventfd_index(fd) >= 0 || epoll_index(fd) >= 0 ||
           linux_socket_fd_valid(fd) || linux_pty_fd_valid(fd) ||
           linux_memfd_fd_valid(fd) || linux_fs_fd_valid(fd);
}

static int64_t linux_fstat(uint64_t fd, uint64_t user_stat)
{
    if (linux_pty_fd_valid(fd)) return linux_pty_fstat(fd, user_stat);
    if (linux_memfd_fd_valid(fd)) return linux_memfd_fstat(fd, user_stat);
    if (linux_socket_fd_valid(fd) || eventfd_index(fd) >= 0 || epoll_index(fd) >= 0) {
        uint64_t stat[18] = {0}; /* struct stat do x86-64 */
        int socket = linux_socket_fd_valid(fd);
        unsigned int object = linux_socket_object(fd);
        if (object) { /* FIFO: o inode do arquivo; os outros são anônimos */
            linux_object_stat_t info;
            linux_object_stat(object, &info);
            stat[0] = info.device;
            stat[1] = info.inode;
            stat[2] = 1;
            stat[3] = info.mode | (uint64_t)info.uid << 32;
            stat[4] = info.gid;
            stat[7] = 4096;
            return memory_copy_to_user(user_stat, stat, sizeof(stat)) ? 0 : -14;
        }
        stat[0] = 3;
        stat[1] = socket ? linux_socket_inode(fd) : 0x7fe00000u + fd;
        stat[2] = 1;
        stat[3] = !socket ? 0600u : linux_socket_is_pipe(fd) ? 0010600u : 0140777u; /* st_mode */
        stat[7] = 4096;
        return memory_copy_to_user(user_stat, stat, sizeof(stat)) ? 0 : -14;
    }
    return linux_fs_fstat(fd, user_stat);
}

static int64_t linux_duplicate_fd(uint64_t source, uint64_t target)
{
    int source_memfd = linux_memfd_fd_valid(source);
    int source_socket = linux_socket_fd_valid(source);
    int source_pty = linux_pty_fd_valid(source);
    int source_eventfd = eventfd_index(source);
    if (source == target && linux_fd_valid(source)) return (int64_t)source;
    if (linux_fd_valid(source)) epoll_forget(target);
    if (source_eventfd >= 0) return eventfd_dup_to(source, target);
    if (!source_memfd && !source_socket && !source_pty) return linux_fs_dup_to(source, target);
    if ((source_memfd && !linux_memfd_dup_target_valid(target)) ||
        (source_socket && target >= 128) ||
        (source_pty && ((target >= 3 && target < 35) || target >= 64)))
        return -LINUX_EBADF;
    if (linux_memfd_fd_valid(target)) (void)linux_memfd_close(target);
    else if (linux_socket_fd_valid(target)) (void)linux_socket_close(target);
    else if (linux_pty_fd_valid(target)) (void)linux_pty_close(target);
    else if (linux_fs_fd_valid(target)) (void)linux_fs_close(target);
    if (source_memfd) return linux_memfd_dup_to(source, target);
    if (source_socket) return linux_socket_dup_to(source, target);
    return linux_pty_dup_to(source, target);
}
extern void linux_syscall_entry(void);
extern void maios_linux_console_write(const char *text, size_t length);
extern int64_t maios_realtime_offset(void);


static syscall_cpu_t *current_syscall_cpu(void)
{
    return (syscall_cpu_t *)(uintptr_t)rdmsr64(MSR_GS_BASE);
}

static uint64_t timespec_to_ticks(int64_t seconds, int64_t nanoseconds)
{
    if (seconds < 0 || nanoseconds < 0 || nanoseconds >= 1000000000ll) return UINT64_MAX;
    if ((uint64_t)seconds > UINT64_MAX / 100u) return UINT64_MAX;
    uint64_t ticks = (uint64_t)seconds * 100u;
    uint64_t fraction = ((uint64_t)nanoseconds + 9999999u) / 10000000u;
    return ticks > UINT64_MAX - fraction ? UINT64_MAX : ticks + fraction;
}

uint32_t linux_task_pid(unsigned int task)
{
    if (task >= MAIOS_TASK_LIMIT) return 0;
    uint32_t pid = linux_process_pids[task];
    if (!pid) return 0;
    const linux_process_t *process = &linux_processes[pid - 1u];
    /* O slot do líder guarda o pid até o pai fazer wait. */
    if (process->used && (process->exited || (task == pid - 1u && process->leader_exited))) return 0;
    return pid;
}

int linux_process_exists(uint64_t pid)
{
    if (!pid || pid > MAIOS_TASK_LIMIT) return 0;
    if (pid == 1) return 1;
    /* Encerrado e sem pai: ninguém vai fazer wait, já não existe. */
    const linux_process_t *process = &linux_processes[pid - 1u];
    return process->used && (!process->exited || process->parent_pid || process->launched);
}

int linux_process_alive(uint32_t pid)
{
    return pid != 1u && linux_process_exists(pid) && !linux_processes[pid - 1u].exited;
}

uint32_t linux_process_parent(uint32_t pid) { return linux_processes[pid - 1u].parent_pid; }

/* ---- Para /proc (linux_proc.h) ---- */

uint32_t linux_thread_id(uint32_t pid, unsigned int task)
{
    if (pid == 1u) return task ? 0 : 1u; /* o init */
    return task < MAIOS_TASK_LIMIT && pid && linux_process_pids[task] == pid ? task + 1u : 0;
}

unsigned int linux_thread_task(uint32_t pid, uint32_t tid)
{
    if (!tid || tid > MAIOS_TASK_LIMIT) return MAIOS_TASK_LIMIT;
    if (pid == 1u) return tid == 1u ? 0 : MAIOS_TASK_LIMIT;
    return linux_process_pids[tid - 1u] == pid ? tid - 1u : MAIOS_TASK_LIMIT;
}

int linux_process_info(uint32_t pid, linux_process_info_t *info)
{
    if (!linux_process_exists(pid)) return 0;
    const linux_process_t *process = &linux_processes[pid - 1u];
    *info = (linux_process_info_t){ .task = pid - 1u,
        .cpu_ticks = process_cpu_ticks[pid - 1u], .children_ticks = linux_children_ticks[pid - 1u] };
    if (pid != 1u) {
        info->parent = process->parent_pid ? process->parent_pid : 1u;
        info->exited = process->exited;
        info->exit_status = process->exited ? process->exit_status : 0;
    }
    for (unsigned int task = 0; task < MAIOS_TASK_LIMIT; ++task) {
        if (linux_task_pid(task) != pid) continue;
        if (!info->threads++ && !linux_task_pid(info->task)) info->task = task;
    }
    if (!info->threads) info->threads = 1;
    return 1;
}

int linux_fd_describe(unsigned int group, unsigned int fd, char *text, size_t capacity)
{
    char pty[16];
    const char *name = pty;
    uint64_t inode = 0;
    if (group >= MAIOS_TASK_LIMIT || fd >= LINUX_FD_NUMBERS || !capacity) return 0;
    if (!linux_pty_fd_name(group, fd, pty) && !(name = linux_socket_fd_kind(group, fd, &inode))) {
        if (linux_memfd_fd_used(group, fd)) name = "/memfd: (deleted)";
        else if (fd >= EVENTFD_FIRST && fd < EVENTFD_FIRST + EVENTFD_COUNT && task_event_fds[group][fd - EVENTFD_FIRST])
            name = "anon_inode:[eventfd]";
        else if (fd >= EPOLL_FD_FIRST && fd < EPOLL_FD_FIRST + EPOLL_COUNT && task_epoll_fds[group][fd - EPOLL_FD_FIRST])
            name = "anon_inode:[eventpoll]";
        else return linux_fs_fd_path(group, fd, text, capacity);
    }
    size_t used = 0;
    while (*name && used + 1 < capacity) text[used++] = *name++;
    if (inode) { /* pipe:[123] */
        char digits[24];
        size_t count = 0;
        digits[count++] = ']';
        do { digits[count++] = (char)('0' + inode % 10u); inode /= 10u; } while (inode);
        digits[count++] = '[';
        digits[count++] = ':';
        while (count && used + 1 < capacity) text[used++] = digits[--count];
    }
    text[used] = 0;
    return 1;
}

/* kill e rt_sigqueueinfo (com info). */
static int64_t linux_kill(int64_t pid, uint64_t number, const linux_siginfo_t *info)
{
    if (number > 64) return -22;
    uint32_t self = linux_process_pids[task_current_id()];
    linux_siginfo_t sender = { .code = 0, .pid = (int32_t)self };
    if (!info) info = &sender;
    if (pid == -1) { /* todos menos o pid 1 e quem chama */
        int64_t result = -3;
        for (uint32_t other = 2; other <= MAIOS_TASK_LIMIT; ++other) {
            if (other == self || !linux_process_alive(other)) continue;
            result = 0;
            if (number) (void)linux_signal_send_process(other, (uint32_t)number, info);
        }
        return result;
    }
    if (pid <= 0) return linux_job_signal(pid ? (uint32_t)-pid : linux_job_group(self),
                                          (uint32_t)number, info);
    if (!linux_process_exists((uint64_t)pid)) return -3;
    if (!number || pid == 1 || linux_processes[pid - 1].exited) return 0; /* o init ignora todos */
    return linux_signal_send_process((uint32_t)pid, (uint32_t)number, info);
}

/* tkill (process == 0), tgkill e rt_tgsigqueueinfo. */
static int64_t linux_thread_kill(uint64_t process, uint64_t tid, uint64_t number,
                                 const linux_siginfo_t *info)
{
    if (number > 64 || (int32_t)tid <= 0) return -22;
    uint32_t pid = tid <= MAIOS_TASK_LIMIT ? linux_task_pid((unsigned int)tid - 1u) : 0;
    if (!pid || (process && process != pid)) return -3;
    if (!number) return 0;
    linux_siginfo_t sender = { .code = -6, /* SI_TKILL */
                               .pid = (int32_t)linux_process_pids[task_current_id()] };
    return linux_signal_send_thread((unsigned int)tid - 1u, (uint32_t)number, info ? info : &sender);
}

static int linux_queued_info(uint64_t address, linux_siginfo_t *info)
{
    struct { int32_t number, error, code, padding, pid, uid; uint64_t value; } raw;
    if (!memory_copy_from_user(&raw, address, sizeof(raw))) return -14;
    if (raw.code >= 0 || raw.code == -6) return -1; /* só o kernel usa esses códigos */
    *info = (linux_siginfo_t){ .code = raw.code, .pid = raw.pid, .value = raw.value };
    return 0;
}

/* Arredonda para cima, em ticks. */
static uint64_t ns_to_ticks(uint64_t ns)
{
    const uint64_t tick = 1000000000u / SCHEDULER_HZ;
    return ns / tick + (ns % tick != 0);
}

/* nanosleep e clock_nanosleep. */
static int64_t linux_sleep(uint64_t clock, int absolute, uint64_t request, uint64_t remaining)
{
    static uint8_t sleep_keys[MAIOS_TASK_LIMIT];
    static volatile uint32_t unchanged;
    int64_t time[2];
    if (clock != 0 && clock != 1 && clock != 7) return clock > 11 ? -22 : -95;
    if (!memory_copy_from_user(time, request, sizeof(time))) return -14;
    if (time[0] < 0 || time[1] < 0 || time[1] >= 1000000000ll) return -22;
    if (absolute && clock == 0) {
        time[0] -= maios_realtime_offset();
        if (time[0] < 0) return 0;
    }
    if (time[0] > INT64_MAX / 1000000000ll - 1) time[0] = INT64_MAX / 1000000000ll - 1;
    uint64_t target = (uint64_t)time[0] * 1000000000u + (uint64_t)time[1];
    if (!absolute) target += scheduler_time_ns();
    for (;;) {
        uint64_t now = scheduler_time_ns();
        if (now >= target) return 0;
        if (linux_signal_interrupted()) {
            time[0] = (int64_t)((target - now) / 1000000000u);
            time[1] = (int64_t)((target - now) % 1000000000u);
            if (!absolute && remaining &&
                !memory_copy_to_user(remaining, time, sizeof(time))) return -14;
            return -LINUX_EINTR;
        }
        task_set_interruptible(1);
        (void)task_block_on_if_u32_unchanged(
            (uint64_t)(uintptr_t)&sleep_keys[task_current_id()], &unchanged, 0,
            scheduler_ticks() + ns_to_ticks(target - now));
        task_set_interruptible(0);
    }
}

/* setitimer(ITIMER_REAL); valores e intervalos em microssegundos. */
static int64_t linux_set_alarm(uint64_t user_new, uint64_t user_old)
{
    __typeof__(linux_alarms[0]) *alarm = &linux_alarms[linux_process_pids[task_current_id()] - 1u];
    int64_t value[4], old[4]; /* intervalo e valor, cada um em s e us */
    uint64_t now = scheduler_ticks();
    uint64_t left = alarm->deadline > now ? alarm->deadline - now : alarm->deadline ? 1 : 0;
    old[0] = (int64_t)(alarm->interval / SCHEDULER_HZ);
    old[1] = (int64_t)(alarm->interval % SCHEDULER_HZ * (1000000u / SCHEDULER_HZ));
    old[2] = (int64_t)(left / SCHEDULER_HZ);
    old[3] = (int64_t)(left % SCHEDULER_HZ * (1000000u / SCHEDULER_HZ));
    if (user_new) {
        if (!memory_copy_from_user(value, user_new, sizeof(value))) return -14;
        if (value[1] < 0 || value[1] >= 1000000 || value[3] < 0 || value[3] >= 1000000) return -22;
        uint64_t interval = timespec_to_ticks(value[0], value[1] * 1000);
        uint64_t initial = timespec_to_ticks(value[2], value[3] * 1000);
        if (interval == UINT64_MAX || initial == UINT64_MAX) return -22;
        alarm->interval = interval;
        alarm->deadline = initial ? now + initial : 0;
    }
    if (user_old && !memory_copy_to_user(user_old, old, sizeof(old))) return -14;
    return 0;
}

static void linux_process_drop_timers(uint32_t pid)
{
    for (unsigned int i = 0; i < 16; ++i) {
        if (!linux_timers[i].id || linux_timers[i].owner_pid != pid) continue;
        linux_timers[i] = (linux_posix_timer_t){0};
        linux_timer_ids[i] = 0;
    }
}

void linux_timer_tick(uint64_t now)
{
    linux_proc_tick(now);
    for (unsigned int i = 0; i < 16; ++i) {
        linux_posix_timer_t *timer = &linux_timers[i];
        if (!timer->id || !timer->active || !timer->deadline || now < timer->deadline) continue;
        if (timer->notify != 1 && timer->signal_number) {
            linux_siginfo_t info = { .code = -2, .pid = (int32_t)timer->id, /* SI_TIMER */
                                     .value = timer->signal_value };
            if (timer->notify == 4)
                (void)linux_signal_send_thread(timer->target_tid - 1u, timer->signal_number, &info);
            else (void)linux_signal_send_process(timer->owner_pid, timer->signal_number, &info);
        }
        if (timer->interval) {
            do { timer->deadline += timer->interval; }
            while (timer->deadline <= now && timer->deadline <= UINT64_MAX - timer->interval);
        } else {
            timer->deadline = 0;
            timer->active = 0;
        }
    }
    for (unsigned int i = 0; i < MAIOS_TASK_LIMIT; ++i) {
        if (!linux_alarms[i].deadline || now < linux_alarms[i].deadline) continue;
        const linux_siginfo_t info = { .code = 0x80 }; /* SI_KERNEL */
        linux_alarms[i].deadline = linux_alarms[i].interval ? now + linux_alarms[i].interval : 0;
        (void)linux_signal_send_process(i + 1u, LINUX_SIGALRM, &info);
    }
}

/* MSRs de syscall/sysret: cada CPU tem os seus, então os APs também chamam
 * esta função. O TSS de cada CPU fica em percpu.c. */
void linux_compat_cpu_init(void)
{
    uint32_t efer_low, efer_high;
    uint64_t star = ((uint64_t)0x23 << 48) | ((uint64_t)0x18 << 32);
    __asm__ volatile("rdmsr" : "=a"(efer_low), "=d"(efer_high) : "c"(MSR_EFER));
    uint64_t efer = (((uint64_t)efer_high << 32) | efer_low) | 1;
    __asm__ volatile("wrmsr" : : "c"(MSR_EFER), "a"((uint32_t)efer), "d"((uint32_t)(efer >> 32)));
    uint64_t lstar = (uint64_t)(uintptr_t)linux_syscall_entry;
    __asm__ volatile("wrmsr" : : "c"(MSR_STAR), "a"((uint32_t)star), "d"((uint32_t)(star >> 32)));
    __asm__ volatile("wrmsr" : : "c"(MSR_LSTAR), "a"((uint32_t)lstar), "d"((uint32_t)(lstar >> 32)));
    __asm__ volatile("wrmsr" : : "c"(MSR_FMASK), "a"(0x4700u), "d"(0));
    /* Seletores de usuário já no kernel: o iretq para o ring 3 não os troca. */
    __asm__ volatile("movw %w0, %%ds; movw %w0, %%es; movw %w0, %%fs; movw %w0, %%gs" : : "r"(0x2b));
    wrmsr64(MSR_GS_BASE, 0);
    wrmsr64(MSR_KERNEL_GS_BASE, 0);
}

void linux_compat_init(void)
{
    linux_compat_cpu_init();
    linux_fs_init();
    linux_job_hold_ids();
    for (unsigned int i = 0; i <= LINUX_CONSOLES; ++i) linux_console_restart(i);
    /* A tarefa 0 (kernel_main) começa com a sua área de syscall no GS. */
    wrmsr64(MSR_GS_BASE, (uint64_t)(uintptr_t)&syscall_cpus[0]);
}

void linux_scheduler_set_context(uint64_t fs_base, uint64_t gs_base,
                                 uint64_t kernel_gs_base,
                                 uint64_t kernel_stack)
{
    wrmsr64(MSR_FS_BASE, fs_base);
    wrmsr64(MSR_GS_BASE, gs_base);
    wrmsr64(MSR_KERNEL_GS_BASE, kernel_gs_base);
    percpu_set_kernel_stack(kernel_stack);
}

void linux_set_program_break(uint64_t address)
{
    *linux_vm_layout(task_current_id()) = (linux_vm_layout_t){
        .program_break = (address + 4095u) & ~4095ull,
        .mmap_cursor = MAIOS_USER_BASE + 0x20000000ull
    };
}

void linux_exec_set_state(uint64_t user_stack)
{
    current_syscall_cpu()->user_rsp = user_stack;
    wrmsr64(MSR_FS_BASE, 0);
    wrmsr64(MSR_KERNEL_GS_BASE, 0);
}

void linux_process_set_address_space(uint64_t address_space)
{
    unsigned int id = task_current_id();
    if (id >= MAIOS_TASK_LIMIT) return;
    /* O espaço é do processo: quem chama pode ser uma thread, não o líder. */
    unsigned int leader = linux_process_pids[id] ? linux_process_pids[id] - 1 : id;
    if (linux_processes[leader].used)
        linux_processes[leader].address_space = address_space;
}

/* Libera um filho já encerrado: slot, pid e espaço de endereçamento. */
static void linux_reap_child(unsigned int slot)
{
    uint32_t parent = linux_processes[slot].parent_pid;
    if (parent && parent <= MAIOS_TASK_LIMIT)
        linux_children_ticks[parent - 1u] += process_cpu_ticks[slot] + linux_children_ticks[slot];
    uint64_t child_space = linux_processes[slot].address_space;
    linux_processes[slot] = (linux_process_t){0};
    syscall_cpus[slot].kernel_rsp = 0;
    linux_process_pids[slot] = 0;
    linux_job_reap(slot + 1u);
    task_reap(slot);
    memory_destroy_address_space(child_space);
}

/* Recolhe os encerrados que ninguém vai esperar: os que perderam o pai (todos os
 * do init) e os filhos de parent, se ele ignora SIGCHLD. */
static void linux_reap_unwanted(uint32_t parent)
{
    int reaps = parent && linux_signal_reaps_children(parent);
    for (unsigned int i = 1; i < MAIOS_TASK_LIMIT; ++i)
        if (linux_processes[i].used && linux_processes[i].exited && !linux_processes[i].launched &&
            (!linux_processes[i].parent_pid || (reaps && linux_processes[i].parent_pid == parent)))
            linux_reap_child(i);
}

void linux_init_service(void)
{
    static uint64_t next;
    if (scheduler_ticks() < next) return;
    next = scheduler_ticks() + SCHEDULER_HZ / 2u;
    scheduler_critical_enter();
    linux_reap_unwanted(0);
    scheduler_critical_leave();
}

/* Uma vaga para um processo de parent (0: o kernel), ou MAIOS_TASK_LIMIT. */
static unsigned int linux_free_slot(uint32_t parent)
{
    linux_reap_unwanted(parent);
    linux_job_hold_ids();
    for (unsigned int slot = 1; slot < MAIOS_TASK_LIMIT; ++slot)
        if (task_slot_available(slot) && !syscall_cpus[slot].kernel_rsp && !linux_processes[slot].used) return slot;
    return MAIOS_TASK_LIMIT;
}

static uint64_t linux_kernel_stack(unsigned int slot)
{
    return (uint64_t)(uintptr_t)(linux_thread_stacks[slot] + LINUX_THREAD_STACK_SIZE);
}

static void linux_trace_lifecycle(const char *event, uint32_t pid, uint32_t parent)
{
    if (linux_lifecycle_trace_count++ >= 48) return;
    linux_trace_write("maiOS Linux: ", 13);
    linux_trace_write(event, strlen(event));
    linux_trace_write(" pid=0x", 7);
    linux_trace_hex64(pid);
    linux_trace_write(" parent=0x", 10);
    linux_trace_hex64(parent);
    linux_trace_write("\n", 1);
}

/* ---- Programas iniciados pelo kernel (linux_console.h) ---- */

static uint8_t linux_launch_keys[MAIOS_TASK_LIMIT];
static volatile uint32_t linux_launch_generations[MAIOS_TASK_LIMIT];

int64_t linux_process_start(const linux_start_t *start)
{
    const linux_launch_t *launch = start->launch;
    linux_lifecycle_trace_count = linux_wait_trace_count = 0;
    unsigned int slot = linux_free_slot(0);
    if (slot == MAIOS_TASK_LIMIT) return -11;
    const uint64_t registers[15] = {0};
    if (task_create_linux_user(slot, registers, start->entry, start->stack, 0x202, 0, 0,
                               (uint64_t)(uintptr_t)&syscall_cpus[slot], linux_kernel_stack(slot),
                               start->address_space) < 0) return -11;
    task_reset_fpu(slot);
    syscall_cpus[slot].kernel_rsp = linux_kernel_stack(slot);
    linux_processes[slot] = (linux_process_t){ .address_space = start->address_space, .used = 1, .launched = 1,
                                               .console = launch->console, .owner = launch->owner };
    uint32_t pid = linux_process_pids[slot] = slot + 1u;
    process_cpu_ticks[slot] = linux_children_ticks[slot] = 0;
    linux_alarms[slot].deadline = linux_alarms[slot].interval = 0;
    linux_thread_clear_tid[slot] = 0;
    linux_vm_layouts[slot] = (linux_vm_layout_t){ .program_break = (start->program_break + 4095u) & ~4095ull,
                                                  .mmap_cursor = MAIOS_USER_BASE + 0x20000000ull };
    linux_signal_start(slot);
    if (launch->console < LINUX_CONSOLES) linux_console_restart(launch->console);
    linux_job_start(pid, launch->console < LINUX_CONSOLES ? &linux_console_ttys[launch->console] : 0);
    linux_fs_process_start(slot, start->path, start->directory);
    linux_proc_task_started(0, slot, 1);
    linux_proc_exec(slot, launch->arguments[0], start->arguments, start->argument_count);
    linux_trace_lifecycle("start", pid, 0);
    return pid;
}

int linux_launch_poll(uint32_t pid, int *status)
{
    int finished = 0;
    scheduler_critical_enter();
    const linux_process_t *process = &linux_processes[pid - 1u];
    if (process->used && process->launched && process->exited) {
        uint32_t code = process->exit_status;
        *status = (code & 0x7fu) ? 128 + (int)(code & 0x7fu) : (int)(code >> 8 & 0xffu);
        finished = 1;
        linux_reap_child(pid - 1u);
    }
    scheduler_critical_leave();
    return finished;
}

int linux_launch_wait(uint32_t pid, uint64_t deadline, int *status)
{
    for (;;) {
        uint32_t seen = linux_launch_generations[pid - 1u];
        if (linux_launch_poll(pid, status)) return 1;
        if (scheduler_ticks() >= deadline) return 0;
        uint64_t critical = scheduler_critical_suspend();
        (void)task_block_on_if_u32_unchanged((uint64_t)(uintptr_t)&linux_launch_keys[pid - 1u],
                                             &linux_launch_generations[pid - 1u], seen, deadline);
        scheduler_critical_resume(critical);
    }
}

void linux_launch_forget(uint32_t pid)
{
    scheduler_critical_enter();
    linux_process_t *process = &linux_processes[pid - 1u];
    if (process->used && process->launched) {
        process->launched = 0;
        if (process->exited) linux_reap_child(pid - 1u);
    }
    scheduler_critical_leave();
}

void linux_launch_signal(uint32_t pid, uint32_t number)
{
    const linux_siginfo_t info = { .code = 0x80 }; /* SI_KERNEL */
    scheduler_critical_enter();
    if (linux_process_alive(pid)) (void)linux_job_signal(linux_job_group(pid), number, &info);
    scheduler_critical_leave();
}

void linux_owner_kill(unsigned int owner)
{
    const linux_siginfo_t info = { .code = 0x80 }; /* SI_KERNEL */
    scheduler_critical_enter();
    for (uint32_t pid = 2; pid <= MAIOS_TASK_LIMIT; ++pid)
        if (linux_process_alive(pid) && linux_processes[pid - 1u].owner == owner)
            (void)linux_signal_send_process(pid, LINUX_SIGKILL, &info);
    scheduler_critical_leave();
}

/* O Dropbear ainda usa a pilha TCP antiga (net.c); os outros programas, o netsock. */
int maios_ssh_server_context(void)
{
    uint32_t pid = linux_process_pids[task_current_id()];
    return pid && linux_processes[pid - 1u].launched && linux_processes[pid - 1u].owner == LINUX_OWNER_SSH;
}

static int64_t linux_fork_process(uint64_t *saved_registers, uint64_t child_stack,
                                  int wait_for_exec, int clear_handlers)
{
    unsigned int parent_task = task_current_id();
    if (parent_task >= MAIOS_TASK_LIMIT) return -11;
    /* O fs lock vem antes de criar o filho: copiar as tabelas de arquivos
     * (linux_fs_process_fork) pode esperar por ele, e a criança já estaria
     * pronta para rodar em outra CPU sem seus descritores. Solto antes da
     * espera do vfork, porque o execve do filho precisa dele. */
    fs_lock_enter();
    scheduler_critical_enter();
    unsigned int slot = linux_free_slot(linux_process_pids[parent_task]);
    if (slot == MAIOS_TASK_LIMIT) {
        scheduler_critical_leave();
        fs_lock_leave();
        return -11;
    }
    uint64_t child_address_space;
    if (!memory_clone_address_space(&child_address_space)) {
        scheduler_critical_leave();
        fs_lock_leave();
        return -12;
    }
    uint64_t registers[15];
    for (unsigned int i = 0; i < 15; ++i) registers[i] = saved_registers[i];
    registers[14] = 0; /* fork returns zero in the child */
    uint64_t child_user_stack = child_stack ? child_stack : current_syscall_cpu()->user_rsp;
    uint64_t child_kernel_stack = linux_kernel_stack(slot);
    uint64_t child_user_gs = rdmsr64(MSR_KERNEL_GS_BASE);
    int child_task = task_create_linux_user(slot, registers, saved_registers[12],
        child_user_stack, saved_registers[4],
        rdmsr64(MSR_FS_BASE), child_user_gs,
        (uint64_t)(uintptr_t)&syscall_cpus[slot], child_kernel_stack,
        child_address_space);
    if (child_task < 0) {
        memory_destroy_address_space(child_address_space);
        scheduler_critical_leave();
        fs_lock_leave();
        return -11;
    }
    syscall_cpus[child_task].kernel_rsp = child_kernel_stack;
    linux_processes[child_task] = (linux_process_t){
        .address_space = child_address_space,
        .vfork_generation = wait_for_exec ? 1 : 0,
        .parent_pid = linux_process_pids[parent_task]
            ? linux_process_pids[parent_task] : parent_task + 1,
        .used = 1,
        .console = (uint8_t)linux_task_console(parent_task),
        .owner = (uint8_t)linux_task_owner(parent_task),
        .vfork_active = wait_for_exec != 0
    };
    linux_process_pids[child_task] = child_task + 1;
    process_cpu_ticks[child_task] = linux_children_ticks[child_task] = 0;
    linux_alarms[child_task].deadline = linux_alarms[child_task].interval = 0;
    linux_job_fork(linux_processes[child_task].parent_pid, (uint32_t)child_task + 1u);
    linux_signal_fork(parent_task, (unsigned int)child_task, clear_handlers);
    linux_proc_task_started(parent_task, (unsigned int)child_task, 1);
    *linux_vm_layout((unsigned int)child_task) = *linux_vm_layout(parent_task);
    linux_trace_lifecycle("fork", (uint32_t)child_task + 1u, linux_processes[child_task].parent_pid);
    task_linux_files_clone(parent_task, (unsigned int)child_task, 0);
    linux_socket_process_fork(parent_task, (unsigned int)child_task);
    linux_fs_process_fork(parent_task, (unsigned int)child_task);
    linux_memfd_process_fork(parent_task, (unsigned int)child_task);
    eventfd_process_fork(parent_task, (unsigned int)child_task);
    epoll_process_fork(parent_task, (unsigned int)child_task);
    linux_pty_process_fork(parent_task, (unsigned int)child_task);
    scheduler_critical_leave();
        fs_lock_leave();
    if (wait_for_exec) {
        linux_process_t *child = &linux_processes[child_task];
        volatile uint64_t *generation = &child->vfork_generation;
        while (child->used && child->vfork_active) {
            uint64_t observed = *generation;
            (void)task_block_on_if_unchanged((uint64_t)(uintptr_t)generation,
                                             generation, observed);
        }
        linux_trace_write("maiOS Linux: vfork parent resumed child=0x", 42);
        linux_trace_hex64((uint64_t)child_task + 1);
        linux_trace_write("\n", 1);
    }
    return (int64_t)child_task + 1;
}

static void linux_vfork_complete(unsigned int child_task)
{
    if (child_task >= MAIOS_TASK_LIMIT) return;
    linux_process_t *child = &linux_processes[child_task];
    if (!child->used || !child->vfork_active) return;
    child->vfork_active = 0;
    ++child->vfork_generation;
    linux_trace_write("maiOS Linux: vfork exec complete pid=0x", 39);
    linux_trace_hex64((uint64_t)child_task + 1);
    linux_trace_write("\n", 1);
    (void)task_wake_key((uint64_t)(uintptr_t)&child->vfork_generation, UINT32_MAX);
}

enum { LINUX_WNOHANG = 1, LINUX_WSTOPPED = 2, LINUX_WEXITED = 4, LINUX_WCONTINUED = 8,
       LINUX_WNOWAIT = 0x01000000 };

/* Acorda quem espera pelos filhos de pid. */
static void linux_wake_waiters(uint32_t pid)
{
    ++linux_wait_generations[pid - 1u];
    (void)task_wake_key((uint64_t)(uintptr_t)&linux_wait_keys[pid - 1u], UINT32_MAX);
}

void linux_process_job_event(uint32_t pid, uint32_t number)
{
    linux_process_t *process = &linux_processes[pid - 1u];
    if (!process->used || process->exited || !process->parent_pid) return;
    process->job_status = number ? (number << 8) | 0x7fu : 0xffffu;
    const linux_siginfo_t info = { .code = number ? 5 : 6, /* CLD_STOPPED ou CLD_CONTINUED */
        .pid = (int32_t)pid, .status = (int32_t)(number ? number : LINUX_SIGCONT) };
    if (linux_signal_wants_stops(process->parent_pid))
        (void)linux_signal_send_process(process->parent_pid, LINUX_SIGCHLD, &info);
    linux_wake_waiters(process->parent_pid);
}

/* requested como em waitpid: um pid, -1 (qualquer filho) ou -grupo; o grupo 1,
 * que se confundiria com -1, tem um valor próprio. */
#define LINUX_WAIT_GROUP_ONE INT64_MIN
/* struct rusage: só o tempo de CPU, todo ele como tempo de usuário. */
static void linux_fill_usage(uint64_t usage[18], uint32_t ticks)
{
    for (unsigned int i = 0; i < 18; ++i) usage[i] = 0;
    usage[0] = ticks / SCHEDULER_HZ;
    usage[1] = ticks % SCHEDULER_HZ * (1000000u / SCHEDULER_HZ);
}

static int64_t linux_wait_child(int64_t requested, uint64_t result_address,
                                uint64_t options, uint64_t usage_address, int waitid)
{
    unsigned int task = task_current_id();
    if (task >= MAIOS_TASK_LIMIT) return -10;
    uint32_t parent_pid = linux_process_pids[task] ? linux_process_pids[task] : task + 1;
    unsigned int wait_slot = parent_pid - 1;
    for (;;) {
        uint64_t generation = linux_wait_generations[wait_slot];
        int matching_child = 0;
        scheduler_critical_enter();
        for (unsigned int i = 1; i < MAIOS_TASK_LIMIT; ++i) {
            linux_process_t *child = &linux_processes[i];
            if (!child->used || child->parent_pid != parent_pid ||
                (requested > 0 && requested != (int64_t)i + 1) ||
                (requested < -1 && linux_job_group(i + 1u) !=
                    (requested == LINUX_WAIT_GROUP_ONE ? 1u : (uint32_t)-requested))) continue;
            matching_child = 1;
            uint32_t job_status = child->exited ? 0 : child->job_status;
            if (job_status && !(options & (job_status == 0xffffu ? LINUX_WCONTINUED
                                                                 : LINUX_WSTOPPED))) job_status = 0;
            if (!job_status && (!child->exited || !(options & LINUX_WEXITED))) continue;
            uint32_t status = job_status ? job_status : child->exit_status;
            uint32_t child_pid = i + 1;
            if (!job_status && linux_signal_reaps_children(parent_pid)) {
                linux_reap_child(i);
                matching_child = 0;
                i = 0; /* recomeça: talvez haja outros */
                continue;
            }
            /* Linux x86-64 siginfo_t, using the SIGCHLD member of its union. */
            uint32_t info[32] = {
                [0] = 17, /* SIGCHLD */
                [2] = (status & 0x7f) ? 2 : 1, /* CLD_KILLED or CLD_EXITED */
                [4] = child_pid,
                [6] = (status & 0x7f) ? (status & 0x7f) : (status >> 8)
            };
            if (job_status) { /* CLD_STOPPED or CLD_CONTINUED */
                info[2] = status == 0xffffu ? 6 : 5;
                info[6] = status == 0xffffu ? LINUX_SIGCONT : status >> 8;
            }
            uint64_t usage[18];
            linux_fill_usage(usage, process_cpu_ticks[i] + linux_children_ticks[i]);
            if ((result_address && !memory_copy_to_user(result_address,
                    waitid ? (const void *)info : (const void *)&status,
                    waitid ? sizeof(info) : sizeof(status))) ||
                (usage_address && !memory_copy_to_user(usage_address, usage, sizeof(usage)))) {
                scheduler_critical_leave();
                return -14;
            }
            if (!(options & LINUX_WNOWAIT)) {
                if (job_status) child->job_status = 0;
                else linux_reap_child(i);
            }
            scheduler_critical_leave();
            return waitid ? 0 : (int64_t)child_pid;
        }
        scheduler_critical_leave();
        if (!matching_child) return -10; /* ECHILD */
        if (options & LINUX_WNOHANG) {
            uint32_t info[32] = {0};
            if (waitid && result_address &&
                !memory_copy_to_user(result_address, info, sizeof(info))) return -14;
            return 0;
        }
        if (linux_signal_interrupted()) return -LINUX_ERESTARTSYS;
        task_set_interruptible(1);
        (void)task_block_on_if_unchanged(
            (uint64_t)(uintptr_t)&linux_wait_keys[wait_slot],
            &linux_wait_generations[wait_slot], generation);
        task_set_interruptible(0);
    }
}

static int64_t linux_wait4(uint64_t requested_pid, uint64_t status_address,
                           uint64_t options, uint64_t usage_address)
{
    int64_t requested = (int32_t)requested_pid;
    if (options & ~((uint64_t)LINUX_WNOHANG | LINUX_WSTOPPED | LINUX_WCONTINUED)) return -22;
    if (!requested) requested = -(int64_t)linux_job_group(linux_process_pids[task_current_id()]);
    if (requested == -1 && (int32_t)requested_pid == 0) {
        /* O grupo 1 em waitpid(0): -1 significaria "qualquer filho". */
        requested = LINUX_WAIT_GROUP_ONE;
    }
    return linux_wait_child(requested, status_address, options | LINUX_WEXITED, usage_address, 0);
}

static int64_t linux_waitid(uint64_t id_type, uint64_t id, uint64_t info_address,
                            uint64_t options, uint64_t usage_address)
{
    const uint64_t events = LINUX_WEXITED | LINUX_WSTOPPED | LINUX_WCONTINUED;
    if (!(options & events) || (options & ~(events | LINUX_WNOHANG | LINUX_WNOWAIT))) return -22;
    if (id_type > 2 || (id_type == 1 && !id) || (id_type && id > INT32_MAX)) return -22;
    int64_t requested = id_type == 1 ? (int64_t)id : -1; /* P_PID ou P_ALL */
    if (id_type == 2) { /* P_PGID */
        requested = -(int64_t)(id ? id : linux_job_group(linux_process_pids[task_current_id()]));
        if (requested == -1) requested = LINUX_WAIT_GROUP_ONE;
    }
    return linux_wait_child(requested, info_address, options, usage_address, 1);
}

static void linux_stop_task(unsigned int id, int waitable)
{
    linux_signal_task_exit(id);
    uint64_t clear_tid = linux_thread_clear_tid[id];
    if (clear_tid) {
        uint32_t zero = 0;
        if (memory_copy_to_user(clear_tid, &zero, sizeof(zero)))
            (void)task_wake_key(clear_tid, UINT32_MAX);
        linux_thread_clear_tid[id] = 0;
    }
    unsigned int files_group = id;
    int last_files_reference = task_linux_files_exit(id, &files_group);
    linux_socket_process_exit(files_group, last_files_reference);
    linux_fs_process_exit(files_group, last_files_reference);
    linux_memfd_process_exit(files_group, last_files_reference);
    eventfd_process_exit(files_group, last_files_reference);
    epoll_process_exit(files_group, last_files_reference);
    linux_pty_process_exit(files_group, last_files_reference);
    if (!waitable) {
        syscall_cpus[id].kernel_rsp = 0;
        linux_process_pids[id] = 0;
    }
    task_mark_exited(id, waitable);
}

/* execve: só a thread que chamou sobrevive. As irmãs ainda usam o espaço
 * antigo, que vai ser destruído; se continuassem, rodariam sobre tabelas de
 * página já liberadas. Chamar com o fs lock (ver linux_process_exit), em seção
 * crítica e ainda no espaço antigo, onde estão os clear_tid. */
void linux_process_exec_stop_threads(void)
{
    unsigned int id = task_current_id();
    linux_thread_clear_tid[id] = 0;
    unsigned int pid = linux_process_pids[id];
    if (!pid) return;
    unsigned int leader = pid - 1;
    linux_process_t *process = &linux_processes[leader];
    for (unsigned int i = 1; i < MAIOS_TASK_LIMIT; ++i) {
        if (i == id || linux_process_pids[i] != pid) continue;
        if (i == leader && process->used) {
            /* O slot do líder guarda o pid até o pai fazer wait. */
            if (process->leader_exited) continue;
            process->leader_exited = 1;
            linux_stop_task(i, 1);
        } else {
            linux_stop_task(i, 0);
        }
    }
}

/* Encerra a thread ou o processo atual (wait_status como em wait4). Não volta. */
__attribute__((noreturn)) static void linux_process_exit(uint32_t wait_status, int group_exit)
{
    unsigned int id = task_current_id();
    unsigned int pid = linux_process_pids[id];
    unsigned int leader = pid ? pid - 1 : id;
    linux_process_t *process = &linux_processes[leader];
    /* Antes de parar threads irmãs: com o fs lock aqui, nenhuma delas está no
     * meio de uma operação de arquivos (esperando o disco sem o kernel lock),
     * que ficaria com o lock preso se a thread nunca mais rodasse. */
    fs_lock_enter();
    scheduler_critical_enter();
    linux_stop_task(id, process->used && id == leader);
    if (!process->used) goto exit_task;

    if (id == leader || group_exit)
        process->exit_status = wait_status;
    if (id == leader) process->leader_exited = 1;

    /* The parent may free the address space as soon as it can reap the child. */
    for (unsigned int i = 1; i < MAIOS_TASK_LIMIT; ++i) {
        if (i == id || linux_process_pids[i] != pid ||
            (i == leader && process->leader_exited)) continue;
        if (!group_exit) goto exit_task;
        linux_stop_task(i, i == leader);
    }
    linux_trace_lifecycle(process->exit_status & 0x7fu ? "killed" : "exit", pid, process->parent_pid);
    linux_vfork_complete(leader);
    process->exited = 1;
    linux_job_exit(pid);
    /* Órfãos ficam sem pai: o próximo fork recolhe os que terminarem. */
    for (unsigned int i = 1; i < MAIOS_TASK_LIMIT; ++i)
        if (linux_processes[i].used && linux_processes[i].parent_pid == pid)
            linux_processes[i].parent_pid = 0;
    linux_signal_process_exit(pid);
    linux_process_drop_timers(pid);
    linux_alarms[leader].deadline = linux_alarms[leader].interval = 0;
    uint32_t child_status = process->exit_status;
    const linux_siginfo_t child_info = {
        .code = (child_status & 0x7fu) ? 2 : 1, /* CLD_KILLED ou CLD_EXITED */
        .pid = (int32_t)pid,
        .status = (int32_t)((child_status & 0x7fu) ? (child_status & 0x7fu) : child_status >> 8)
    };
    if (process->parent_pid) {
        (void)linux_signal_send_process(process->parent_pid, LINUX_SIGCHLD, &child_info);
        linux_wake_waiters(process->parent_pid);
    }
    if (process->launched) {
        ++linux_launch_generations[leader];
        (void)task_wake_key((uint64_t)(uintptr_t)&linux_launch_keys[leader], UINT32_MAX);
    }

exit_task:
    scheduler_critical_leave();
    fs_lock_leave();
    task_yield();
    for (;;) __asm__ volatile("cli; hlt");
}

static uint64_t rdmsr64(uint32_t msr)
{
    uint32_t low, high;
    __asm__ volatile("rdmsr" : "=a"(low), "=d"(high) : "c"(msr));
    return ((uint64_t)high << 32) | low;
}

static void wrmsr64(uint32_t msr, uint64_t value)
{
    __asm__ volatile("wrmsr" : : "c"(msr), "a"((uint32_t)value),
                     "d"((uint32_t)(value >> 32)));
}

static void linux_print_hex64(uint64_t value)
{
    static const char digits[] = "0123456789abcdef";
    char text[16];
    for (size_t i = 0; i < sizeof(text); ++i) {
        text[sizeof(text) - 1 - i] = digits[value & 0xfu];
        value >>= 4;
    }
    maios_linux_console_write(text, sizeof(text));
}

/* Diagnostics go to the serial log only: on the console they would land in
 * the middle of a full-screen program such as Vim. */
static void linux_trace_write(const char *text, size_t length)
{
    maios_debug_write(text, length);
}

static void linux_trace_hex64(uint64_t value)
{
    static const char digits[] = "0123456789abcdef";
    char text[16];
    for (size_t i = 0; i < sizeof(text); ++i) {
        text[sizeof(text) - 1 - i] = digits[value & 0xfu];
        value >>= 4;
    }
    linux_trace_write(text, sizeof(text));
}

static void linux_trace_thread_clone(uint64_t flags, int64_t result)
{
    if (linux_clone_trace_count >= 64) return;
    linux_trace_write("maiOS Linux clone thread flags=0x",
                              sizeof("maiOS Linux clone thread flags=0x") - 1);
    linux_trace_hex64(flags);
    linux_trace_write(" result=0x", sizeof(" result=0x") - 1);
    linux_trace_hex64((uint64_t)result);
    linux_trace_write("\n", 1);
    ++linux_clone_trace_count;
}

static void linux_report_exception(const char *kind, uint64_t vector, uint64_t error,
                                   uint64_t rip, uint64_t address)
{
    static const char prefix[] = "\nmaiOS: excecao ";
    static const char vector_label[] = " vetor=0x";
    static const char rip_label[] = " RIP=0x";
    static const char address_label[] = " CR2=0x";
    static const char error_label[] = " erro=0x";
    static const char suffix[] = "\n";
    maios_linux_console_write(prefix, sizeof(prefix) - 1);
    maios_linux_console_write(kind, __builtin_strlen(kind));
    maios_linux_console_write(vector_label, sizeof(vector_label) - 1);
    linux_print_hex64(vector);
    maios_linux_console_write(rip_label, sizeof(rip_label) - 1);
    linux_print_hex64(rip);
    maios_linux_console_write(address_label, sizeof(address_label) - 1);
    linux_print_hex64(address);
    maios_linux_console_write(error_label, sizeof(error_label) - 1);
    linux_print_hex64(error);
    maios_linux_console_write(suffix, sizeof(suffix) - 1);
    /* Cópia na serial: com uma janela gráfica por cima, o terminal some. */
    linux_trace_write("maiOS: excecao ", 15);
    linux_trace_write(kind, __builtin_strlen(kind));
    linux_trace_write(" pid=0x", 7);
    linux_trace_hex64(task_current_id());
    linux_trace_write(" vetor=0x", 9);
    linux_trace_hex64(vector);
    linux_trace_write(" RIP=0x", 7);
    linux_trace_hex64(rip);
    linux_trace_write(" CR2=0x", 7);
    linux_trace_hex64(address);
    linux_trace_write(" erro=0x", 8);
    linux_trace_hex64(error);
    linux_trace_write("\n", 1);
}

/* Quadro montado pelos stubs de boot.s: 15 registradores e o iretq. */
enum { FRAME_RIP = 15, FRAME_CS, FRAME_RFLAGS, FRAME_RSP, FRAME_SS };

static linux_user_context_t frame_context(uint64_t *frame, uint8_t *fpu)
{
    return (linux_user_context_t){ .registers = frame, .rip = frame[FRAME_RIP],
        .rflags = frame[FRAME_RFLAGS], .rsp = frame[FRAME_RSP], .fpu = fpu };
}

static void frame_finish(uint64_t *frame, const linux_user_context_t *context, int outcome,
                         uint32_t fatal)
{
    if (outcome == LINUX_DELIVER_FATAL) {
        linux_process_exit(fatal, 1);
    } else if (outcome == LINUX_DELIVER_HANDLER) {
        frame[FRAME_RIP] = context->rip;
        frame[FRAME_RFLAGS] = context->rflags;
        frame[FRAME_RSP] = context->rsp;
    }
}

/* Volta de uma interrupção ao modo usuário com sinais pendentes (boot.s). */
void linux_interrupt_signals(uint64_t *frame, uint8_t *fpu)
{
    kernel_lock_acquire();
    task_exit_if_killed();
    linux_user_context_t context = frame_context(frame, fpu);
    uint32_t fatal = 0;
    int outcome = linux_signal_deliver(&context, 0, 0, &fatal);
    frame_finish(frame, &context, outcome, fatal);
    kernel_lock_release();
}

/* Exceção da CPU em modo usuário (IF=0). Se o processo morrer, a tarefa não
 * volta e a profundidade do lock some junto com ela. */
void linux_user_exception(uint64_t *frame, uint8_t *fpu)
{
    const syscall_cpu_t *cpu = current_syscall_cpu();
    uint64_t vector = cpu->fault_vector, error = cpu->fault_error;
    uint64_t address = vector == 14 ? cpu->fault_address : 0;
    kernel_lock_acquire();
    /* Thread de um processo já encerrado (ex.: expulsa do espaço destruído
     * por TLB_EVICT): sai sem relatar nada. */
    task_exit_if_killed();
    uint32_t signal = LINUX_SIGSEGV;
    linux_siginfo_t info = { .code = 0x80 }; /* SI_KERNEL */
    if (vector == 14) {
        /* SEGV_ACCERR ou SEGV_MAPERR. Abaixo de MAIOS_USER_BASE há páginas do
         * kernel, mas para o programa nada existe ali (ponteiro nulo). */
        info.code = (error & 1u) && address >= MAIOS_USER_BASE ? 2 : 1;
        info.value = address;
    } else if (vector == 0 || vector == 16 || vector == 19) {
        signal = LINUX_SIGFPE;
        info.code = vector ? 7 : 1; /* FPE_FLTINV ou FPE_INTDIV */
        info.value = frame[FRAME_RIP];
    } else if (vector == 1 || vector == 3) {
        signal = LINUX_SIGTRAP;
        info.code = vector == 1 ? 2 : 0x80; /* TRAP_TRACE */
        info.value = vector == 1 ? frame[FRAME_RIP] : 0;
    } else if (vector == 6) {
        signal = LINUX_SIGILL;
        info.code = 2; /* ILL_ILLOPN */
        info.value = frame[FRAME_RIP];
    } else if (vector == 17) {
        signal = LINUX_SIGBUS;
        info.code = 1; /* BUS_ADRALN */
    }
    linux_user_context_t context = frame_context(frame, fpu);
    context.trap = vector;
    context.error = error;
    context.address = address;
    int outcome = linux_signal_force(&context, signal, &info);
    if (outcome == LINUX_DELIVER_FATAL) {
        linux_report_exception("usuario Linux", vector, error, frame[FRAME_RIP], address);
        if (vector == 13) {
            maios_linux_console_write("R13=0x", 6);
            linux_print_hex64(frame[2]);
            maios_linux_console_write(" R15=0x", 7);
            linux_print_hex64(frame[0]);
            maios_linux_console_write("\n", 1);
        }
    }
    frame_finish(frame, &context, outcome, signal);
    kernel_lock_release();
}

void linux_report_kernel_exception(uint64_t vector, uint64_t error, uint64_t rip, uint64_t address)
{
    /* O stub para a CPU logo depois; o lock fica preso de propósito. */
    kernel_lock_acquire();
    linux_report_exception("kernel", vector, error, rip, address);
}

typedef struct { char fields[6][65]; } linux_utsname_t;

/* 0 se o caminho (relativo a dirfd, como no *at) existe; senão o erro do open. */
static int64_t linux_close_any(uint64_t fd);

/* /dev/fd/N, /dev/std* e /proc/PID/fd/N do próprio processo (self, thread-self ou
 * o número): devolve N, ou -1. Sem follow, o nome em /proc é o do link. */
static int64_t linux_fd_path(uint64_t user_path, int follow)
{
    static const struct { const char *text; int fd; } names[] = {
        { "/dev/stdin", 0 }, { "/dev/stdout", 1 }, { "/dev/stderr", 2 },
        { "/dev/fd/", -1 }, { "/fd/", -1 } };
    char path[32];
    size_t length = 0;
    for (; length < sizeof(path); ++length) {
        if (!memory_copy_from_user(&path[length], user_path + length, 1)) return -1;
        if (!path[length]) break;
    }
    if (length == sizeof(path)) return -1;
    size_t start = 0; /* depois de /proc/PID */
    if (!strncmp(path, "/proc/", 6)) {
        if (!follow) return -1;
        uint32_t pid = 0;
        start = 6;
        if (!strncmp(path + start, "self/", 5)) start += 4;
        else if (!strncmp(path + start, "thread-self/", 12)) start += 11;
        else {
            while (path[start] >= '0' && path[start] <= '9' && pid <= MAIOS_TASK_LIMIT)
                pid = pid * 10u + (uint32_t)(path[start++] - '0');
            if (!pid || pid != linux_process_pids[task_current_id()]) return -1;
        }
    }
    for (size_t i = start ? 4 : 0; i < (start ? 5u : 4u); ++i) {
        size_t n = start;
        while (names[i].text[n - start] && names[i].text[n - start] == path[n]) ++n;
        if (names[i].text[n - start]) continue;
        if (names[i].fd >= 0) return path[n] ? -1 : names[i].fd;
        if (!path[n]) return -1;
        int64_t fd = 0;
        for (; path[n]; ++n) {
            if (path[n] < '0' || path[n] > '9' || fd > 1024) return -1;
            fd = fd * 10 + (path[n] - '0');
        }
        return linux_fd_valid((uint64_t)fd) ? fd : -1;
    }
    return -1;
}

static int64_t linux_duplicate_any(uint64_t fd)
{
    if (linux_memfd_fd_valid(fd)) return linux_memfd_dup_min(fd, 0);
    if (linux_socket_fd_valid(fd)) return linux_socket_dup_min(fd, 64);
    if (linux_pty_fd_valid(fd)) return linux_pty_dup_min(fd, 35);
    if (eventfd_index(fd) >= 0) return eventfd_dup_min(fd, 0);
    return linux_fs_fcntl(fd, 0, 0); /* F_DUPFD */
}

static int64_t linux_open(uint64_t dirfd, uint64_t user_path, uint64_t flags, uint64_t mode)
{
    int64_t fd = linux_fd_path(user_path, 1);
    /* linux_memfd_reopen trata os memfds, que podem ser reabertos só para leitura. */
    if (fd >= 0 && !linux_memfd_fd_valid((uint64_t)fd)) return linux_duplicate_any((uint64_t)fd);
    return linux_fs_openat(dirfd, user_path, flags, mode);
}

/* fstatat: flags AT_SYMLINK_NOFOLLOW 0x100 e AT_EMPTY_PATH 0x1000. */
static int64_t linux_stat_at(uint64_t dirfd, uint64_t user_path, uint64_t flags, uint64_t user_stat)
{
    if (flags & 0x1000u) {
        char first = 0;
        if (user_path && !memory_copy_from_user(&first, user_path, 1)) return -14;
        if (!first) return linux_fstat(dirfd, user_stat);
    }
    int64_t same = linux_fd_path(user_path, !(flags & 0x100u));
    if (same >= 0) return linux_fstat((uint64_t)same, user_stat);
    int64_t result = linux_fs_stat_path(dirfd, user_path, !(flags & 0x100u), user_stat);
    if (result != -LINUX_ENOSYS) return result;
    int64_t fd = linux_fs_openat(dirfd, user_path, 0, 0); /* dispositivo ou arquivo gerado */
    if (fd < 0) return fd;
    result = linux_fstat((uint64_t)fd, user_stat);
    (void)linux_close_any((uint64_t)fd);
    return result;
}

static int64_t linux_access_at(uint64_t dirfd, uint64_t user_path, uint64_t mode, uint64_t flags)
{
    if ((mode & ~7ull) || (flags & ~0x1300ull)) return -22;
    if (linux_pty_path_is_virtual(user_path) || linux_fd_path(user_path, !(flags & 0x100u)) >= 0) return 0;
    int64_t result = linux_fs_access(dirfd, user_path, mode, !(flags & 0x100u));
    if (result != -LINUX_ENOSYS) return result;
    int64_t fd = linux_fs_openat(dirfd, user_path, 0, 0);
    if (fd < 0) return fd;
    (void)linux_close_any((uint64_t)fd);
    return mode & 1u ? -13 : 0;
}

/* chmod/chown/utimens em qualquer descritor: só arquivos guardam atributos. */
static int64_t linux_set_attributes(uint64_t dirfd, uint64_t user_path, int follow,
                                    unsigned int which, const ext4_info_t *info)
{
    if (user_path ? linux_pty_path_is_virtual(user_path)
                  : linux_fd_valid(dirfd) && !linux_fs_fd_valid(dirfd)) return 0;
    return linux_fs_set_attributes(dirfd, user_path, follow, which, info);
}

static int64_t linux_change_owner(uint64_t dirfd, uint64_t user_path, int follow,
                                  uint64_t uid, uint64_t gid)
{
    ext4_info_t info = { .uid = (uint32_t)uid, .gid = (uint32_t)gid };
    unsigned int which = ((uint32_t)uid != UINT32_MAX ? EXT4_SET_UID : 0u) |
                         ((uint32_t)gid != UINT32_MAX ? EXT4_SET_GID : 0u);
    return linux_set_attributes(dirfd, user_path, follow, which, &info);
}

/* times: dois {segundos, fração}; divisor é o de tv_nsec ou tv_usec. */
static int64_t linux_set_times(uint64_t dirfd, uint64_t user_path, uint64_t user_times,
                               int follow, int64_t limit)
{
    const int64_t utime_now = 0x3fffffff, utime_omit = 0x3ffffffe;
    int64_t times[4] = { 0, utime_now, 0, utime_now };
    if (user_times && !memory_copy_from_user(times, user_times, sizeof(times))) return -14;
    uint32_t values[2], now = ext4_time();
    unsigned int which = 0;
    for (unsigned int i = 0; i < 2; ++i) {
        int64_t seconds = times[2 * i], fraction = times[2 * i + 1];
        int special = !user_times || limit == 1000000000;
        if (special && fraction == utime_omit) continue;
        which |= i ? EXT4_SET_MTIME : EXT4_SET_ATIME;
        if (special && fraction == utime_now) { values[i] = now; continue; }
        if (fraction < 0 || fraction >= limit) return -22;
        values[i] = seconds < 0 ? 0 : seconds > UINT32_MAX ? UINT32_MAX : (uint32_t)seconds;
    }
    if (!which) return 0;
    ext4_info_t info = { .atime = which & EXT4_SET_ATIME ? values[0] : 0,
                         .mtime = which & EXT4_SET_MTIME ? values[1] : 0 };
    return linux_set_attributes(dirfd, user_path, follow, which, &info);
}

/* F_GETFD e F_SETFD dos sockets e pipes. */
static int64_t linux_socket_descriptor_flags(uint64_t fd, uint64_t command, uint64_t argument)
{
    if (command == 1) return linux_socket_cloexec(fd);
    linux_socket_set_cloexec(fd, (argument & 1u) != 0);
    return 0;
}

/* capget/capset. Tudo roda como root e nada confere permissões: toda tarefa tem
 * todas as capacidades, e abrir mão delas é aceito sem efeito. */
static int64_t linux_capabilities(uint64_t user_header, uint64_t user_data, int set)
{
    struct { uint32_t version; int32_t pid; } header;
    uint32_t data[2][3] = {{0}}; /* efetivas, permitidas, herdáveis: 32 bits por vez */
    if (!memory_copy_from_user(&header, user_header, sizeof(header))) return -14;
    size_t words = header.version == 0x19980330u ? 1 :
                   header.version == 0x20071026u || header.version == 0x20080522u ? 2 : 0;
    if (!words) {
        header.version = 0x20080522u; /* quem chama descobre assim a versão atual */
        if (!memory_copy_to_user(user_header, &header, sizeof(header))) return -14;
        return !set && !user_data ? 0 : -22;
    }
    if (header.pid < 0) return -22;
    unsigned int current = task_current_id(), task = current;
    if (header.pid) task = linux_thread_task(linux_process_pids[current], (uint32_t)header.pid);
    if (set) {
        if (task != current) return -1; /* só as da própria thread */
        return memory_copy_from_user(data, user_data, words * sizeof(data[0])) ? 0 : -14;
    }
    if (task >= MAIOS_TASK_LIMIT && !linux_process_exists((uint32_t)header.pid)) return -3;
    if (!user_data) return 0;
    for (size_t i = 0; i < words; ++i) data[i][0] = data[i][1] = (uint32_t)(LINUX_ALL_CAPABILITIES >> (32u * i));
    return memory_copy_to_user(user_data, data, words * sizeof(data[0])) ? 0 : -14;
}

static int64_t linux_uname(uint64_t destination)
{
    linux_utsname_t name = {{
        /* O sistema se diz Linux: o config.guess dos ./configure e outros
         * programas escolhem o que fazer por este nome. */
        "Linux", LINUX_HOSTNAME, LINUX_RELEASE, LINUX_VERSION, "x86_64", "(none)"
    }};
    return memory_copy_to_user(destination, &name, sizeof(name)) ? 0 : -14;
}

typedef struct {
    uint32_t iflag, oflag, cflag, lflag;
    uint8_t line, cc[19];
} linux_kernel_termios_t;

typedef struct {
    uint32_t iflag, oflag, cflag, lflag;
    uint8_t line, cc[19];
    uint32_t ispeed, ospeed;
} linux_kernel_termios2_t;

typedef struct { uint16_t rows, columns, xpixel, ypixel; } linux_winsize_t;
typedef struct { uint64_t base, length; } linux_iovec_t;

static int64_t linux_readv(uint64_t fd, uint64_t vector, uint64_t count)
{
    if (count > 64) return -22;
    int64_t total = 0;
    for (uint64_t i = 0; i < count; ++i) {
        linux_iovec_t item;
        if (!memory_copy_from_user(&item, vector + i * sizeof(item), sizeof(item)))
            return total ? total : -14;
        if (item.length > 0x7fffffffffffffffull - (uint64_t)total)
            return total ? total : -22;
        int64_t received;
        if (linux_socket_fd_valid(fd))
            received = linux_socket_read(fd, item.base, item.length);
        else if (linux_pty_fd_valid(fd))
            received = linux_pty_read(fd, item.base, item.length);
        else if (linux_memfd_fd_valid(fd))
            received = linux_memfd_read(fd, item.base, item.length, 0, 0);
        else if (!linux_fs_fd_console(fd))
            received = linux_fs_read(fd, item.base, item.length, 0, 0);
        else {
            if (!item.length) continue;
            received = tty_read(item.base, item.length);
        }
        if (received < 0) return total ? total : received;
        total += received;
        if ((uint64_t)received < item.length) break;
    }
    return total;
}

static int64_t linux_writev(uint64_t fd, uint64_t vector, uint64_t count)
{
    if (count > 64) return -22;
    if (!count) {
        if (linux_socket_fd_valid(fd)) return linux_socket_write(fd, 0, 0);
        if (linux_pty_fd_valid(fd)) return linux_pty_write(fd, 0, 0);
        if (linux_memfd_fd_valid(fd)) return linux_memfd_write(fd, 0, 0, 0, 0);
        if (linux_fs_fd_console(fd)) return 0;
        return linux_fs_write(fd, 0, 0, 0, 0);
    }
    int64_t total = 0;
    for (uint64_t i = 0; i < count; ++i) {
        linux_iovec_t item;
        if (!memory_copy_from_user(&item, vector + i * sizeof(item), sizeof(item)))
            return total ? total : -14;
        if (item.length > 0x7fffffffffffffffull - (uint64_t)total)
            return total ? total : -22;
        int64_t written = linux_socket_fd_valid(fd)
            ? linux_socket_write(fd, item.base, item.length) :
              linux_pty_fd_valid(fd) ? linux_pty_write(fd, item.base, item.length) :
              linux_memfd_fd_valid(fd) ? linux_memfd_write(fd, item.base, item.length, 0, 0) :
              linux_fs_fd_console(fd) ? tty_write(item.base, item.length) :
              linux_fs_write(fd, item.base, item.length, 0, 0);
        if (written < 0) return total ? total : written;
        total += written;
        if ((uint64_t)written < item.length) return total;
    }
    return total;
}

/* Estado de um descritor para select, nos bits de poll. */
static uint32_t linux_select_events(uint64_t fd)
{
    uint32_t events;
    /* Sockets da pilha TCP antiga (servidor SSH) não sabem dizer se estão
     * prontos; quem usa select com eles conta com EAGAIN na leitura. */
    (void)epoll_fd_event(fd, 0x005u, &events);
    return events;
}

/* select e pselect6: espera até algo ficar pronto, o prazo ou um sinal. */
static int64_t linux_select(uint64_t nfds, uint64_t read_set, uint64_t write_set,
                            uint64_t except_set, uint64_t timeout_ticks)
{
    if (nfds > 1024) return -22;
    uint64_t reads[16] = {0}, writes[16] = {0};
    size_t bytes = (size_t)((nfds + 63u) / 64u) * sizeof(uint64_t);
    if (read_set && !memory_copy_from_user(reads, read_set, bytes)) return -14;
    if (write_set && !memory_copy_from_user(writes, write_set, bytes)) return -14;
    uint64_t start = scheduler_ticks();
    for (;;) {
        uint32_t seen = io_event_generation();
        uint64_t ready_reads[16] = {0}, ready_writes[16] = {0};
        const uint64_t none[16] = {0}; /* condições excepcionais não existem */
        int64_t ready = 0;
        for (uint64_t fd = 0; fd < nfds; ++fd) {
            uint64_t bit = 1ull << (fd & 63u);
            int wants_read = (reads[fd >> 6] & bit) != 0, wants_write = (writes[fd >> 6] & bit) != 0;
            if ((!wants_read && !wants_write) || (fd >= 3 && !linux_fd_valid(fd))) continue;
            uint32_t events = linux_select_events(fd);
            if (wants_read && (events & 0x019u)) { ready_reads[fd >> 6] |= bit; ++ready; }
            if (wants_write && (events & 0x01cu)) { ready_writes[fd >> 6] |= bit; ++ready; }
        }
        int expired = timeout_ticks != UINT64_MAX && scheduler_ticks() - start >= timeout_ticks;
        if (ready || expired) {
            if ((read_set && !memory_copy_to_user(read_set, ready_reads, bytes)) ||
                (write_set && !memory_copy_to_user(write_set, ready_writes, bytes)) ||
                (except_set && !memory_copy_to_user(except_set, none, bytes))) return -14;
            return ready;
        }
        if (linux_signal_interrupted()) return -LINUX_EINTR;
        (void)io_event_wait(seen, scheduler_ticks() + 1u);
    }
}

extern int64_t maios_display_syscall(uint64_t number, uint64_t argument, uint64_t timeout);

/* close() for any kind of descriptor. */
static int64_t linux_close_any(uint64_t fd)
{
    epoll_forget(fd);
    if (eventfd_index(fd) >= 0) return eventfd_close(fd);
    if (epoll_index(fd) >= 0) return epoll_close_linux(fd);
    if (linux_memfd_fd_valid(fd)) return linux_memfd_close(fd);
    if (linux_socket_fd_valid(fd)) return linux_socket_close(fd);
    if (linux_pty_fd_valid(fd)) return linux_pty_close(fd);
    return linux_fs_close(fd);
}

/* Corpo do mmap depois de validar os argumentos. Para arquivos, quem chama
 * segura o fs lock: mapear o arquivo pode esperar por ele (soltando o kernel
 * lock), e outra thread do processo escolheria a mesma faixa livre. */
static int64_t linux_mmap(unsigned int task_id, uint64_t a1, uint64_t a3, uint64_t a4,
                          uint64_t a5, uint64_t a6, uint64_t length, uint64_t ceiling,
                          int anonymous, int shared_memfd)
{
    const uint64_t map_fixed = 0x10u, map_fixed_noreplace = 0x100000u;
    uint64_t address = a1;
    if (address < MAIOS_USER_BASE || address >= ceiling || (address & 4095u)) {
        if (a4 & (map_fixed | map_fixed_noreplace)) return -22;
        address = linux_vm_layout(task_id)->mmap_cursor;
    }
    if (a4 & (map_fixed | map_fixed_noreplace)) {
        if (address > ceiling || length > ceiling - address) return -12;
        uint64_t page = address;
        while (page < address + length && !memory_user_page_mapped(page)) page += 4096u;
        if (page < address + length) {
            if (a4 & map_fixed_noreplace) return -17;
            memory_unmap_user(address, (size_t)length);
        }
    }
    for (;;) {
        if (address > ceiling || length > ceiling - address) return -12;
        uint64_t page = address;
        while (page < address + length && !memory_user_page_mapped(page))
            page += 4096u;
        if (page == address + length) break;
        address = page + 4096u;
    }
    uint64_t mapped = address;
    int cached_file = 0;
    if (!anonymous && !shared_memfd && !linux_memfd_fd_valid(a5)) {
        /* Read-only ext4 files come from the page cache, mapped copy-on-write. */
        int64_t result = linux_fs_map_file_cow(a5, a6, address, length, (a3 & 2u) != 0);
        if (result < 0) return result;
        cached_file = result == 1;
    }
    if (cached_file) {
        /* already mapped */
    } else if (anonymous) {
        /* Physical pages arrive on first touch (memory_protect_user only
         * records the permissions of untouched reserved pages): thread
         * stacks and allocator arenas are mostly never used. */
        if (!memory_reserve_user(address, (size_t)length)) return -12;
        if (a3) (void)memory_protect_user(address, (size_t)length, (int)a3);
    } else if (shared_memfd) {
        int64_t result = linux_memfd_map_shared(a5, a6, address, length,
                                                 (a3 & 2u) != 0);
        if (result < 0) return result;
    } else {
        for (uint64_t page = address; page < address + length; page += 4096u) {
            uint64_t physical = memory_alloc_page();
            if (!physical || !memory_map_user_page(page, physical, (a3 & 2u) != 0)) {
                if (physical) memory_free_page(physical);
                uint64_t count = page - mapped;
                if (count) memory_unmap_user(mapped, (size_t)count);
                return -12;
            }
        }
    }
    linux_vm_layout(task_id)->mmap_cursor = address + length;
    if (!anonymous && !shared_memfd && !cached_file) {
        int64_t mapped_file = linux_memfd_fd_valid(a5)
            ? linux_memfd_copy_mapping(a5, a6, address, length)
            : linux_fs_map_file(a5, a6, address, length);
        if (mapped_file < 0) {
            memory_unmap_user(address, (size_t)length);
            return mapped_file;
        }
    }
    return (int64_t)address;
}

static int64_t linux_syscall_dispatch_locked(uint64_t *saved_registers);

/* Fim de uma syscall: entrega sinais, recomeça a syscall interrompida se for o
 * caso e completa rt_sigreturn (número 15). */
static int64_t linux_syscall_finish(uint64_t *registers, uint64_t number, int64_t result)
{
    int returning = number == 15;
    if (!returning && result != -LINUX_ERESTARTSYS && !linux_signal_work()) return result;
    syscall_cpu_t *cpu = current_syscall_cpu();
    __asm__ volatile("fxsave %0" : "=m"(cpu->fpu));
    linux_user_context_t context = { .registers = registers, .rip = registers[12],
        .rflags = registers[4], .rsp = cpu->user_rsp, .fpu = cpu->fpu };
    uint32_t fatal = LINUX_SIGSEGV;
    int outcome = returning && !linux_signal_return(&context) ? LINUX_DELIVER_FATAL :
        linux_signal_deliver(&context, returning ? 0 : &result, number, &fatal);
    if (outcome == LINUX_DELIVER_FATAL) linux_process_exit(fatal, 1);
    if (outcome == LINUX_DELIVER_NONE && !returning) {
        registers[12] = context.rip; /* recuado se a syscall recomeça */
        return result;
    }
    cpu->iret_rip = context.rip;
    cpu->iret_rflags = context.rflags;
    cpu->user_rsp = context.rsp;
    return LINUX_IRET_SENTINEL;
}

/* Entrada de syscall (boot.s, com IF=0 pelo FMASK): o handler inteiro roda
 * com o kernel lock. Se a tarefa bloquear dentro da syscall, o escalonador
 * guarda a profundidade e solta o lock para a próxima tarefa. */
int64_t linux_syscall_dispatch(uint64_t *saved_registers)
{
    uint32_t depth_before = kernel_lock_depth();
    kernel_lock_acquire();
    task_exit_if_killed();
    uint64_t number = saved_registers[14];
    int64_t result = linux_syscall_dispatch_locked(saved_registers);
    if (kernel_lock_depth() != depth_before + 1) {
        /* Uma syscall deixou o lock desbalanceado: voltar ao modo usuário
         * segurando-o travaria as outras CPUs. Corrige e avisa uma vez. */
        static unsigned int reported;
        static const char message[] = "maiOS: kernel lock desbalanceado numa syscall\n";
        if (!reported++) maios_linux_console_write(message, sizeof(message) - 1);
        kernel_lock_set_depth(depth_before + 1);
    }
    if (fs_lock_owner() == task_current_id()) {
        /* Idem para o fs lock (uma leitura ext4 aberta e não encerrada, por
         * exemplo): preso, ele pararia todo acesso a arquivos. */
        static unsigned int fs_reported;
        static const char message[] = "maiOS: fs lock preso ao fim de uma syscall\n";
        if (!fs_reported++) maios_linux_console_write(message, sizeof(message) - 1);
        fs_lock_release_all();
    }
    result = linux_syscall_finish(saved_registers, number, result);
    kernel_lock_release();
    return result;
}

static void linux_signal_broken_pipe(void)
{
    const linux_siginfo_t info = { .code = 0, .pid = (int32_t)linux_process_pids[task_current_id()] };
    (void)linux_signal_send_thread(task_current_id(), LINUX_SIGPIPE, &info);
}

static int64_t linux_syscall_dispatch_locked(uint64_t *saved_registers)
{
    uint64_t nr = saved_registers[14], a1 = saved_registers[8];
    uint64_t a2 = saved_registers[9], a3 = saved_registers[11];
    uint64_t a4 = saved_registers[5], a5 = saved_registers[7];
    uint64_t a6 = saved_registers[6];
    unsigned int task_id = task_current_id();
    int trace_wait_path = nr == 7 || nr == 35 || (nr >= 41 && nr <= 59) ||
        nr == 202 || nr == 230 || nr == 232 || nr == 271 || nr == 281 ||
        nr == 288 || nr == 319;
    if (trace_wait_path && task_id < MAIOS_TASK_LIMIT &&
        linux_process_pids[task_id] == 3 && linux_wait_trace_count < 96) {
        linux_trace_write("maiOS Linux wait-trace nr=0x",
                                  sizeof("maiOS Linux wait-trace nr=0x") - 1);
        linux_trace_hex64(nr);
        linux_trace_write(" a1=0x", sizeof(" a1=0x") - 1);
        linux_trace_hex64(a1);
        linux_trace_write(" a2=0x", sizeof(" a2=0x") - 1);
        linux_trace_hex64(a2);
        linux_trace_write(" a3=0x", sizeof(" a3=0x") - 1);
        linux_trace_hex64(a3);
        linux_trace_write(" a4=0x", sizeof(" a4=0x") - 1);
        linux_trace_hex64(a4);
        linux_trace_write("\n", 1);
        ++linux_wait_trace_count;
    }
    if (nr >= MAIOS_SYS_DISPLAY_PRESENT && nr <= MAIOS_SYS_DISPLAY_CURSOR)
        return maios_display_syscall(nr, a1, a2);
    if (nr == 213) return a1 ? epoll_create_linux(0) : -22;
    if (nr == 291) return epoll_create_linux(a1);
    if (nr == 233) return epoll_ctl_linux(a1, a2, a3, a4);
    if (nr == 232) return epoll_wait_linux(a1, a2, a3, (int32_t)a4);
    if (nr == 281) { /* epoll_pwait */
        if (a5) {
            int64_t error = linux_signal_temporary_mask(a5, a6);
            if (error) return error;
        }
        return epoll_wait_linux(a1, a2, a3, (int32_t)a4);
    }
    if (nr == MAIOS_SYS_DJANGO_RUNSERVER || nr == MAIOS_SYS_DJANGO_STOP) {
        if (!maios_background_ssh_context() || !linux_pty_fd_valid(0) || !linux_pty_fd_valid(1)) return -LINUX_EBADF;
        linux_fs_export_directory(); /* o servidor usa o diretório do shell SSH */
        return nr == MAIOS_SYS_DJANGO_RUNSERVER
            ? maios_ssh_django_runserver() : maios_ssh_django_stop();
    }
    if ((nr >= 41 && nr <= 55) || nr == 288) {
        int64_t result = linux_socket_syscall(nr, a1, a2, a3, a4, a5, a6);
        /* EPIPE em write/send também manda SIGPIPE, salvo MSG_NOSIGNAL. */
        if (result == -32 && ((nr == 44 && !(a4 & 0x4000u)) || (nr == 46 && !(a3 & 0x4000u))))
            linux_signal_broken_pipe();
        if (result >= 0 && ((nr == 41 && (a2 & 0x80000u)) || (nr == 288 && (a4 & 0x80000u))))
            linux_socket_set_cloexec((uint64_t)result, 1);
        if (result == 0 && nr == 53 && (a2 & 0x80000u)) {
            int32_t pair[2];
            if (memory_copy_from_user(pair, a4, sizeof(pair)))
                for (unsigned int i = 0; i < 2; ++i) linux_socket_set_cloexec((uint64_t)pair[i], 1);
        }
        if (result != -38) return result;
    }
    if (nr == 59) {
        int64_t result = linux_elf_execve(a1, a2, a3, saved_registers);
        if (result == 0) {
            linux_signal_exec();
            linux_job_exec(linux_process_pids[task_current_id()]);
            linux_process_drop_timers(linux_process_pids[task_current_id()]);
        }
        if (result == 0) { linux_fs_exec_close(); linux_socket_exec_close(); }
        if (result == 0) linux_vfork_complete(task_current_id());
        return result;
    }
    if (nr == 204) { /* sched_getaffinity: the scheduler runs on CPU 0 */
        uint64_t mask = 1;
        if (a2 < sizeof(mask) || (a2 & (sizeof(mask) - 1))) return -22;
        if (a1 && (a1 > MAIOS_TASK_LIMIT ||
            (a1 != 1 && !linux_process_pids[a1 - 1] && task_slot_available((unsigned int)a1 - 1))))
            return -3;
        return memory_copy_to_user(a3, &mask, sizeof(mask)) ? (int64_t)sizeof(mask) : -14;
    }
    if (nr == 202) { /* futex wait/wake for threads sharing this address space */
        const uint32_t private_flag = 128u, realtime_flag = 256u;
        uint32_t operation = (uint32_t)a2 & ~(private_flag | realtime_flag);
        if (a1 & 3u) return -22;
        uint64_t key = a1;
        if (a2 & private_flag) {
            uint32_t pid = linux_process_pids[task_id];
            /* User addresses are in the low canonical half on x86-64. */
            key ^= (uint64_t)(pid ? pid : task_id + 1) << 48;
        }
        if (operation == 1u || operation == 10u)
            return task_wake_key(key, a3 > UINT32_MAX ? UINT32_MAX : (uint32_t)a3);
        if (operation == 0u || operation == 9u) { /* WAIT / WAIT_BITSET */
            uint32_t value;
            if (!memory_copy_from_user(&value, a1, sizeof(value))) return -14;
            if (value != (uint32_t)a3) return -11; /* EAGAIN, as on Linux */
            uint64_t deadline = UINT64_MAX;
            if (a4) {
                int64_t timeout[2];
                if (!memory_copy_from_user(timeout, a4, sizeof(timeout))) return -14;
                if (timeout[0] < 0 || timeout[1] < 0 || timeout[1] >= 1000000000ll)
                    return -22;
                if (operation == 9u && (a2 & realtime_flag)) {
                    int64_t offset = maios_realtime_offset();
                    if (timeout[0] < offset) return -110;
                    if (offset < 0 && timeout[0] > INT64_MAX + offset) return -22;
                    timeout[0] -= offset;
                }
                deadline = timespec_to_ticks(timeout[0], timeout[1]);
                if (operation == 0u) {
                    uint64_t now = scheduler_ticks();
                    deadline = deadline > UINT64_MAX - now ? UINT64_MAX : now + deadline;
                }
            }
            /* Com prazo, recomeçar esperaria tudo de novo: só EINTR. */
            const int64_t interrupted = a4 ? -LINUX_EINTR : -LINUX_ERESTARTSYS;
            if (linux_signal_ready()) return interrupted;
            task_set_interruptible(1);
            int result = task_block_on_if_u32_unchanged(
                key, (volatile uint32_t *)(uintptr_t)a1, (uint32_t)a3, deadline);
            task_set_interruptible(0);
            if (result < 0) return -110; /* ETIMEDOUT */
            if (result == 2 && linux_signal_ready()) return interrupted;
            return result ? 0 : -11;
        }
        return -38;
    }
    if (nr == 222) { /* timer_create, including SIGEV_THREAD_ID used by glibc */
        if (a1 > 7) return -22;
        uint8_t event[64] = {0};
        if (a2 && !memory_copy_from_user(event, a2, sizeof(event))) return -14;
        if (!a2) event[8] = LINUX_SIGALRM; /* padrão: SIGEV_SIGNAL com SIGALRM */
        uint32_t notification = *(uint32_t *)(void *)(event + 12);
        uint32_t signal_number = *(uint32_t *)(void *)(event + 8);
        uint32_t target_tid = *(uint32_t *)(void *)(event + 16);
        uint64_t signal_value = *(uint64_t *)(void *)event;
        if (notification > 4 || notification == 3) return -22;
        if (notification != 1 && (signal_number == 0 || signal_number > 64)) return -22;
        if (notification == 4 && (!target_tid || target_tid > MAIOS_TASK_LIMIT)) return -22;
        uint32_t id;
        for (id = 1; id <= 16; ++id)
            if (!linux_timers[id - 1].id) break;
        if (id > 16) return -11;
        linux_posix_timer_t *timer = &linux_timers[id - 1];
        timer->id = id; timer->clock_id = (uint32_t)a1;
        timer->notify = notification; timer->signal_number = signal_number;
        timer->target_tid = notification == 4 ? target_tid : 0;
        timer->owner_pid = linux_process_pids[task_id];
        timer->signal_value = a2 ? signal_value : id; timer->deadline = timer->interval = 0;
        timer->active = 0;
        linux_timer_ids[id - 1] = id;
        return memory_copy_to_user(a3, &id, sizeof(id)) ? 0 : -14;
    }
    if (nr == 223) { /* timer_settime */
        uint32_t id = (uint32_t)a1;
        struct { int64_t interval_sec, interval_nsec, value_sec, value_nsec; } value, old;
        if (!id || id > 16 || linux_timer_ids[id - 1] != id || !a3) return -22;
        linux_posix_timer_t *timer = &linux_timers[id - 1];
        uint64_t now = scheduler_ticks();
        old.interval_sec = (int64_t)(timer->interval / 100u);
        old.interval_nsec = (int64_t)(timer->interval % 100u) * 10000000ll;
        uint64_t remaining = timer->deadline > now ? timer->deadline - now : 0;
        old.value_sec = (int64_t)(remaining / 100u);
        old.value_nsec = (int64_t)(remaining % 100u) * 10000000ll;
        if (!memory_copy_from_user(&value, a3, sizeof(value))) return -14;
        uint64_t interval = timespec_to_ticks(value.interval_sec, value.interval_nsec);
        uint64_t initial = timespec_to_ticks(value.value_sec, value.value_nsec);
        if (interval == UINT64_MAX || initial == UINT64_MAX) return -22;
        if (initial && (a2 & 1u)) { /* TIMER_ABSTIME */
            uint64_t base = now;
            if (timer->clock_id == 0) base += (uint64_t)maios_realtime_offset() * SCHEDULER_HZ;
            initial = initial > base ? initial - base : 1;
        }
        timer->interval = interval;
        timer->active = initial != 0;
        timer->deadline = initial ? now + initial : 0;
        if (a4 && !memory_copy_to_user(a4, &old, sizeof(old))) return -14;
        return 0;
    }
    if (nr == 224) { /* timer_gettime */
        uint32_t id = (uint32_t)a1;
        if (!id || id > 16 || linux_timer_ids[id - 1] != id) return -22;
        linux_posix_timer_t *timer = &linux_timers[id - 1];
        uint64_t now = scheduler_ticks();
        uint64_t remaining = timer->deadline > now ? timer->deadline - now : 0;
        struct { int64_t interval_sec, interval_nsec, value_sec, value_nsec; } value = {
            (int64_t)(timer->interval / 100u), (int64_t)(timer->interval % 100u) * 10000000ll,
            (int64_t)(remaining / 100u), (int64_t)(remaining % 100u) * 10000000ll
        };
        return memory_copy_to_user(a2, &value, sizeof(value)) ? 0 : -14;
    }
    if (nr == 225) return 0; /* timer_getoverrun */
    if (nr == 226) { /* timer_delete */
        uint32_t id = (uint32_t)a1;
        if (!id || id > 16 || linux_timer_ids[id - 1] != id) return -22;
        linux_timer_ids[id - 1] = 0;
        linux_timers[id - 1].id = 0;
        return 0;
    }
    if (nr == 128) { /* rt_sigtimedwait */
        uint64_t deadline = UINT64_MAX;
        if (a3) {
            int64_t timeout[2];
            if (!memory_copy_from_user(timeout, a3, sizeof(timeout))) return -14;
            deadline = timespec_to_ticks(timeout[0], timeout[1]);
            if (deadline == UINT64_MAX) return -22;
            if (deadline) deadline += scheduler_ticks();
        }
        return linux_signal_wait(a1, a2, deadline, a4);
    }
    if (nr == 34 || nr == 130) { /* pause / rt_sigsuspend */
        if (nr == 130) {
            int64_t error = linux_signal_temporary_mask(a1, a2);
            if (error) return error;
        }
        for (;;) {
            uint32_t seen = io_event_generation();
            if (linux_signal_interrupted()) return -LINUX_EINTR;
            (void)io_event_wait(seen, UINT64_MAX);
        }
    }
    if (nr == 35) return linux_sleep(1, 0, a1, a2); /* nanosleep */
    if (nr == 230) return linux_sleep(a1, (a2 & 1u) != 0, a3, a4); /* clock_nanosleep */
    if (nr == 37) { /* alarm */
        __typeof__(linux_alarms[0]) *alarm = &linux_alarms[linux_process_pids[task_id] - 1u];
        uint64_t now = scheduler_ticks();
        uint64_t left = alarm->deadline > now ? alarm->deadline - now : 0;
        alarm->interval = 0;
        alarm->deadline = (uint32_t)a1 ? now + (uint64_t)(uint32_t)a1 * SCHEDULER_HZ : 0;
        return (int64_t)((left + SCHEDULER_HZ - 1u) / SCHEDULER_HZ);
    }
    if (nr == 36 || nr == 38) { /* getitimer / setitimer */
        if (a1 > 2) return -22;
        if (a1) return -LINUX_ENOSYS; /* só ITIMER_REAL */
        /* Um ponteiro nulo em setitimer desarma o timer, como no Linux. */
        if (nr == 38 && !a2) {
            int64_t result = linux_set_alarm(0, a3);
            linux_alarms[linux_process_pids[task_id] - 1u].deadline = 0;
            return result;
        }
        return nr == 36 ? linux_set_alarm(0, a2) : linux_set_alarm(a2, a3);
    }
    if (nr == 23 || nr == 270) { /* select / pselect6 */
        int64_t limit[2];
        uint64_t timeout_ticks = UINT64_MAX, start = scheduler_ticks();
        if (a5) {
            if (!memory_copy_from_user(limit, a5, sizeof(limit))) return -14;
            if (nr == 23) { /* timeval: os microssegundos podem passar de um segundo */
                if (limit[0] < 0 || limit[1] < 0) return -22;
                limit[0] += limit[1] / 1000000;
                limit[1] = limit[1] % 1000000 * 1000;
            }
            timeout_ticks = timespec_to_ticks(limit[0], limit[1]);
            if (timeout_ticks == UINT64_MAX) return -22;
        }
        if (nr == 270 && a6) {
            uint64_t mask[2];
            if (!memory_copy_from_user(mask, a6, sizeof(mask))) return -14;
            int64_t error = mask[0] ? linux_signal_temporary_mask(mask[0], mask[1]) : 0;
            if (error) return error;
        }
        int64_t result = linux_select(a1, a2, a3, a4, timeout_ticks);
        if (nr == 23 && a5) { /* o Linux devolve em timeout o tempo que sobrou */
            uint64_t passed = scheduler_ticks() - start;
            uint64_t left = passed < timeout_ticks ? timeout_ticks - passed : 0;
            limit[0] = (int64_t)(left / SCHEDULER_HZ);
            limit[1] = (int64_t)(left % SCHEDULER_HZ * (1000000u / SCHEDULER_HZ));
            (void)memory_copy_to_user(a5, limit, sizeof(limit));
        }
        return result;
    }
    if (nr == 7 || nr == 271) { /* poll / ppoll */
        typedef struct { int32_t fd; int16_t events, revents; } linux_pollfd_t;
        if (a2 > 1024) return -22; /* RLIMIT_NOFILE */
        uint64_t timeout_ticks = UINT64_MAX;
        if (nr == 7) {
            int64_t timeout_ms = (int32_t)a3;
            if (timeout_ms >= 0) timeout_ticks = ((uint64_t)timeout_ms + 9u) / 10u;
        } else if (a3) {
            int64_t timeout[2];
            if (!memory_copy_from_user(timeout, a3, sizeof(timeout))) return -14;
            if (timeout[0] < 0 || timeout[1] < 0 || timeout[1] >= 1000000000ll)
                return -22;
            if ((uint64_t)timeout[0] > UINT64_MAX / 1000u) return -22;
            uint64_t milliseconds = (uint64_t)timeout[0] * 1000u +
                                    ((uint64_t)timeout[1] + 999999u) / 1000000u;
            timeout_ticks = (milliseconds + 9u) / 10u;
        }
        if (nr == 271 && a4) {
            int64_t error = linux_signal_temporary_mask(a4, a5);
            if (error) return error;
        }
        uint64_t start_ticks = scheduler_ticks();
        for (;;) {
            uint32_t seen = io_event_generation();
            uint64_t ready = 0;
            for (uint64_t i = 0; i < a2; ++i) {
                linux_pollfd_t item;
                if (!memory_copy_from_user(&item, a1 + i * sizeof(item), sizeof(item)))
                    return -14;
                item.revents = 0;
                if (item.fd >= 0) {
                    uint32_t descriptor_events;
                    if (epoll_fd_event((uint32_t)item.fd, (uint16_t)item.events,
                                       &descriptor_events))
                        item.revents = (int16_t)descriptor_events;
                }
                if (item.revents) ++ready;
                if (!memory_copy_to_user(a1 + i * sizeof(item), &item, sizeof(item)))
                    return -14;
            }
            if (ready || timeout_ticks == 0) return (int64_t)ready;
            if (timeout_ticks != UINT64_MAX &&
                scheduler_ticks() - start_ticks >= timeout_ticks) return 0;
            if (linux_signal_interrupted()) return -LINUX_EINTR;
            (void)io_event_wait(seen, scheduler_ticks() + 1u);
        }
    }
    if (nr == 19) return linux_readv(a1, a2, a3);
    if (nr == 20) {
        int64_t written = linux_writev(a1, a2, a3);
        if (written == -32) linux_signal_broken_pipe();
        return written;
    }
    if (nr == 22 || nr == 293) { /* pipe / pipe2: use an in-process AF_UNIX pair */
        uint64_t flags = nr == 293 ? a2 : 0;
        if (flags & ~(0x800u | 0x80000u)) return -22;
        int64_t result = linux_socket_syscall(53, 1, 1u | flags, 0, a1, 0, 0);
        int32_t pair[2];
        if (!result && memory_copy_from_user(pair, a1, sizeof(pair)))
            for (unsigned int i = 0; i < 2; ++i) {
                linux_socket_mark_pipe((uint64_t)pair[i]);
                linux_socket_set_cloexec((uint64_t)pair[i], (flags & 0x80000u) != 0);
            }
        return result;
    }
    if (nr == 24) { /* sched_yield */
        task_yield();
        return 0;
    }
    if (nr == 25) /* mremap for memfd-backed shared memory */
        return linux_memfd_remap_shared(a1, a2, a3, a4, linux_vm_layout(task_id)->mmap_cursor);
    if (nr == 217) return linux_fs_getdents64(a1, a2, a3);
    if (nr == 39) {
        unsigned int id = task_current_id();
        return id < MAIOS_TASK_LIMIT && linux_process_pids[id]
            ? linux_process_pids[id] : (int64_t)id + 1;
    }
    if (nr == 62) return linux_kill((int32_t)a1, a2, 0);
    if (nr == 200) return linux_thread_kill(0, a1, a2, 0); /* tkill */
    if (nr == 234) /* tgkill */
        return (int32_t)a1 <= 0 ? -22 : linux_thread_kill(a1, a2, a3, 0);
    if (nr == 129 || nr == 297) { /* rt_sigqueueinfo / rt_tgsigqueueinfo */
        linux_siginfo_t info;
        int error = linux_queued_info(nr == 129 ? a3 : a4, &info);
        if (error) return error;
        if (nr == 129) return linux_kill((int32_t)a1, a2, &info);
        return (int32_t)a1 <= 0 ? -22 : linux_thread_kill(a1, a2, a3, &info);
    }
    if (nr == 110) { /* getppid; um órfão é do init, como no Linux */
        uint32_t pid = linux_process_pids[task_id];
        if (!pid || !linux_processes[pid - 1u].used) return 0;
        return linux_processes[pid - 1u].parent_pid ? linux_processes[pid - 1u].parent_pid : 1;
    }
    if (nr == 57) return linux_fork_process(saved_registers, 0, 0, 0); /* fork */
    if (nr == 58) return linux_fork_process(saved_registers, 0, 1, 0); /* vfork */
    if (nr == 61) return linux_wait4(a1, a2, a3, a4); /* wait4 */
    if (nr == 247) return linux_waitid(a1, a2, a3, a4, a5); /* waitid */
    if (nr == 109) return linux_setpgid(a1, a2);
    if (nr == 111) return linux_getpgid(0); /* getpgrp */
    if (nr == 112) return linux_setsid();
    if (nr == 125 || nr == 126) return linux_capabilities(a1, a2, nr == 126);
    if (nr == 121) return linux_getpgid(a1);
    if (nr == 124) return linux_getsid(a1);
    if (nr == 102 || nr == 107 || nr == 104 || nr == 108) return 0;
    if (nr == 186) return (int64_t)task_current_id() + 1; /* gettid */
    if (nr == 218) { /* set_tid_address */
        unsigned int id = task_current_id();
        if (id < MAIOS_TASK_LIMIT) linux_thread_clear_tid[id] = a1;
        return (int64_t)id + 1;
    }
    if (nr == 56) { /* clone: shared-VM Linux threads */
        /* glibc implements fork() with clone(SIGCHLD plus child-TID flags). */
        if ((a1 & 0xffu) == 17 && a2 == 0 &&
            !(a1 & ~(0x01000000ull | 0x00200000ull | 17ull)))
            return linux_fork_process(saved_registers, 0, 0, 0);
        /* glibc posix_spawn uses CLONE_VM|CLONE_VFORK|SIGCHLD (and may add
         * CLONE_CLEAR_SIGHAND). A copied VM is safe here because the child
         * immediately executes a new image, and preserves the clone stack. */
        const uint64_t clone_vm_spawn = 0x00000100ull;
        const uint64_t clone_vfork = 0x00004000ull;
        const uint64_t clone_clear_sighand = 0x100000000ull;
        if ((a1 & 0xffu) == 17 &&
            (a1 & (clone_vm_spawn | clone_vfork)) == (clone_vm_spawn | clone_vfork) &&
            !(a1 & ~(clone_vm_spawn | clone_vfork | clone_clear_sighand | 0xffull)) &&
            a2 > MAIOS_USER_BASE && a2 <= MAIOS_USER_LIMIT &&
            memory_user_page_mapped((a2 - 1u) & ~4095ull)) {
            return linux_fork_process(saved_registers, a2, 1, (a1 & clone_clear_sighand) != 0);
        }
        const uint64_t clone_vm = 0x00000100ull, clone_files = 0x00000400ull;
        const uint64_t clone_sighand = 0x00000800ull;
        const uint64_t clone_thread = 0x00010000ull, clone_settls = 0x00080000ull;
        const uint64_t clone_parent_settid = 0x00100000ull;
        const uint64_t clone_child_cleartid = 0x00200000ull;
        const uint64_t clone_child_settid = 0x01000000ull;
        const uint64_t allowed = clone_vm | 0x200ull | clone_files | clone_sighand |
            clone_thread | 0x40000ull | clone_settls | clone_parent_settid |
            clone_child_cleartid | 0x00400000ull | clone_child_settid;
        if ((a1 & ~allowed) || (a1 & (clone_vm | clone_sighand | clone_thread)) !=
            (clone_vm | clone_sighand | clone_thread) || !a2 ||
            a2 < MAIOS_USER_BASE || a2 >= MAIOS_USER_LIMIT ||
            !memory_user_page_mapped(a2 - (a2 & 4095u))) return -22;
        uint64_t registers[15];
        for (unsigned int i = 0; i < 15; ++i) registers[i] = saved_registers[i];
        registers[14] = 0; /* child returns zero from clone */
        uint64_t parent_fs = rdmsr64(MSR_FS_BASE);
        uint64_t child_fs = (a1 & clone_settls) ? a5 : parent_fs;
        if (child_fs && (child_fs < MAIOS_USER_BASE || child_fs >= MAIOS_USER_LIMIT ||
                         !memory_user_page_mapped(child_fs))) return -14;
        uint64_t child_gs = rdmsr64(MSR_KERNEL_GS_BASE);
        fs_lock_enter(); /* ver linux_fork_process */
        scheduler_critical_enter();
        unsigned int slot = 0;
        linux_job_hold_ids();
        for (slot = 1; slot < MAIOS_TASK_LIMIT; ++slot) {
            if (!syscall_cpus[slot].kernel_rsp && task_slot_available(slot)) break;
        }
        if (slot == MAIOS_TASK_LIMIT) {
            scheduler_critical_leave();
            fs_lock_leave();
            static unsigned int reported;
            linux_report_limit("tarefas para novas threads (MAIOS_TASK_LIMIT)", &reported);
            linux_trace_thread_clone(a1, -11);
            return -11;
        }
        uint32_t value = slot + 1;
        if (((a1 & clone_parent_settid) && !memory_copy_to_user(a3, &value, sizeof(value))) ||
            ((a1 & clone_child_settid) && !memory_copy_to_user(a4, &value, sizeof(value)))) {
            scheduler_critical_leave();
            fs_lock_leave();
            return -14;
        }
        uint64_t child_kstack = (uint64_t)(uintptr_t)
            (linux_thread_stacks[slot] + LINUX_THREAD_STACK_SIZE);
        int tid = task_create_linux_user(slot, registers, saved_registers[12], a2,
            saved_registers[4], child_fs, child_gs,
            (uint64_t)(uintptr_t)&syscall_cpus[slot], child_kstack,
            memory_current_address_space());
        if (tid < 0) {
            scheduler_critical_leave();
            fs_lock_leave();
            linux_trace_thread_clone(a1, -11);
            return -11;
        }
        /* CLONE_FILES threads share the descriptor table, like Linux. */
        task_linux_files_clone(task_current_id(), (unsigned int)tid,
                               (a1 & clone_files) != 0);
        if (!(a1 & clone_files)) {
            linux_socket_process_fork(task_current_id(), (unsigned int)tid);
            linux_fs_process_fork(task_current_id(), (unsigned int)tid);
            linux_memfd_process_fork(task_current_id(), (unsigned int)tid);
            eventfd_process_fork(task_current_id(), (unsigned int)tid);
            epoll_process_fork(task_current_id(), (unsigned int)tid);
            linux_pty_process_fork(task_current_id(), (unsigned int)tid);
        }
        syscall_cpus[tid].kernel_rsp = child_kstack;
        linux_process_pids[tid] = linux_process_pids[task_current_id()];
        linux_thread_clear_tid[tid] = a1 & clone_child_cleartid ? a4 : 0;
        linux_signal_clone_thread(task_current_id(), (unsigned int)tid);
        linux_proc_task_started(task_current_id(), (unsigned int)tid, 0);
        scheduler_critical_leave();
            fs_lock_leave();
        linux_trace_thread_clone(a1, (int64_t)tid + 1);
        return (int64_t)tid + 1;
    }
    if (nr == 63) return linux_uname(a1);
    if (nr == 158) {
        if (a1 == ARCH_SET_GS) {
            if (a2 >= MAIOS_USER_LIMIT) return -1;
            /* Syscall entry swapped out the user GS base. */
            wrmsr64(MSR_KERNEL_GS_BASE, a2);
            return 0;
        }
        if (a1 == ARCH_GET_GS) {
            uint64_t gs_base = rdmsr64(MSR_KERNEL_GS_BASE);
            return memory_copy_to_user(a2, &gs_base, sizeof(gs_base)) ? 0 : -14;
        }
        if (a1 == ARCH_SET_FS) {
            if (a2 && (a2 < MAIOS_USER_BASE || a2 >= MAIOS_USER_LIMIT ||
                       !memory_user_page_mapped(a2))) return -14;
            wrmsr64(MSR_FS_BASE, a2);
            return 0;
        }
        if (a1 == ARCH_GET_FS) {
            uint64_t fs_base = rdmsr64(MSR_FS_BASE);
            return memory_copy_to_user(a2, &fs_base, sizeof(fs_base)) ? 0 : -14;
        }
        return -22;
    }
    if (nr == 273) return 0; /* set_robust_list */
    if (nr == 285) { /* fallocate: maiOS allocates regular-file blocks on write */
        if (a2 != 0 || (int64_t)a3 < 0 || (int64_t)a4 < 0 ||
            a3 > UINT64_MAX - a4) return -22;
        if (linux_memfd_fd_valid(a1)) return linux_memfd_fallocate(a1, a3, a4);
        if (!linux_fd_valid(a1)) return -LINUX_EBADF;
        if (linux_socket_fd_valid(a1) || linux_pty_fd_valid(a1)) return -29;
        return 0;
    }
    if (nr == 13) return linux_signal_action(a1, a2, a3, a4); /* rt_sigaction */
    if (nr == 14) return linux_signal_mask(a1, a2, a3, a4); /* rt_sigprocmask */
    if (nr == 15) return 0; /* rt_sigreturn: ver linux_syscall_finish */
    if (nr == 127) return linux_signal_pending_set(a1, a2); /* rt_sigpending */
    if (nr == 28) return 0; /* madvise */
    if (nr == 77) return linux_memfd_fd_valid(a1)
        ? linux_memfd_ftruncate(a1, (int64_t)a2) : linux_fs_ftruncate(a1, (int64_t)a2);
    if (nr == 82) return linux_fs_rename(LINUX_AT_FDCWD, a1, LINUX_AT_FDCWD, a2, 0);
    if (nr == 264) return linux_fs_rename(a1, a2, a3, a4, 0);
    if (nr == 316) return linux_fs_rename(a1, a2, a3, a4, a5);
    if (nr == 83) return linux_fs_mkdir(LINUX_AT_FDCWD, a1, a2);
    if (nr == 258) return linux_fs_mkdir(a1, a2, a3);
    if (nr == 88) return linux_fs_symlink(a1, LINUX_AT_FDCWD, a2);
    if (nr == 266) return linux_fs_symlink(a1, a2, a3);
    if (nr == 86) return linux_fs_link(LINUX_AT_FDCWD, a1, LINUX_AT_FDCWD, a2, 0);
    if (nr == 265) return a5 & ~0x400ull ? -22 : linux_fs_link(a1, a2, a3, a4, (a5 & 0x400u) != 0);
    if (nr == 84) return linux_fs_unlink(LINUX_AT_FDCWD, a1, 1);
    if (nr == 87) return linux_fs_unlink(LINUX_AT_FDCWD, a1, 0);
    if (nr == 263) return a3 & ~0x200ull ? -22 : linux_fs_unlink(a1, a2, (a3 & 0x200u) != 0);
    if (nr == 89) return linux_fs_readlink(LINUX_AT_FDCWD, a1, a2, a3);
    if (nr == 267) return linux_fs_readlink(a1, a2, a3, a4);
    if (nr == 95) return linux_fs_umask(a1);
    if (nr == 98) { /* getrusage: RUSAGE_SELF, RUSAGE_CHILDREN ou RUSAGE_THREAD */
        uint64_t usage[18];
        unsigned int self = linux_process_pids[task_id] - 1u;
        if ((int32_t)a1 < -1 || (int32_t)a1 > 1) return -22;
        linux_fill_usage(usage, (int32_t)a1 == -1 ? linux_children_ticks[self] : process_cpu_ticks[self]);
        return memory_copy_to_user(a2, usage, sizeof(usage)) ? 0 : -14;
    }
    if (nr == 99) { /* sysinfo */
        uint64_t info[14] = { [0] = scheduler_time_ns() / 1000000000u,
                              [4] = memory_usable_bytes(), [5] = memory_free_bytes(), [13] = 1 };
        uint32_t load[3];
        linux_proc_load(load);
        for (unsigned int i = 0; i < 3; ++i) info[1 + i] = (uint64_t)load[i] << (16u - LINUX_LOAD_SHIFT);
        for (unsigned int i = 1; i < MAIOS_TASK_LIMIT; ++i) info[10] += linux_processes[i].used != 0;
        return memory_copy_to_user(a1, info, sizeof(info)) ? 0 : -14;
    }
    if (nr == 100) { /* times, em 1/100 s como o tick */
        unsigned int self = linux_process_pids[task_id] - 1u;
        uint64_t times[4] = { process_cpu_ticks[self], 0, linux_children_ticks[self], 0 };
        if (a1 && !memory_copy_to_user(a1, times, sizeof(times))) return -14;
        return (int64_t)scheduler_ticks();
    }
    if (nr == 133) return linux_fs_mknod(LINUX_AT_FDCWD, a1, a2);
    if (nr == 259) return linux_fs_mknod(a1, a2, a3); /* mknodat */
    if (nr == 282 || nr == 283 || nr == 286 || nr == 287 || nr == 289 || nr == 294 ||
        (nr >= 253 && nr <= 255)) /* signalfd, timerfd e inotify */
        return linux_object_syscall(nr, a1, a2, a3, a4);
    /* getgroups: nenhum grupo suplementar. O Dropbear, compilado para um usuário só,
     * encerra a conexão se a chamada existir. */
    if (nr == 115) return linux_task_owner(task_current_id()) == LINUX_OWNER_SSH ? -38 : 0;
    if (nr == 105 || nr == 106 || nr == 113 || nr == 114 || nr == 116 || nr == 117 || nr == 119)
        return 0; /* set*id, setgroups: tudo roda como root */
    if (nr == 118 || nr == 120) { /* getresuid / getresgid: maiOs runs as root */
        uint32_t zero = 0;
        if ((a1 && !memory_copy_to_user(a1, &zero, sizeof(zero))) ||
            (a2 && !memory_copy_to_user(a2, &zero, sizeof(zero))) ||
            (a3 && !memory_copy_to_user(a3, &zero, sizeof(zero)))) return -14;
        return 0;
    }
    if (nr == 137 || nr == 138) { /* statfs / fstatfs */
        if (nr == 138 && !linux_fd_valid(a1)) return -LINUX_EBADF;
        return linux_fs_statfs(a1, nr == 138, a2);
    }
    if (nr == 131) return linux_signal_altstack(a1, a2, current_syscall_cpu()->user_rsp);
    if (nr == 96 || nr == 201) { /* gettimeofday / time */
        uint64_t ns = scheduler_time_ns();
        int64_t time[2] = {
            maios_realtime_offset() + (int64_t)(ns / 1000000000u),
            (int64_t)(ns % 1000000000u / 1000u)
        };
        if (nr == 201) {
            if (a1 && !memory_copy_to_user(a1, time, sizeof(time[0]))) return -14;
            return time[0];
        }
        if (a1 && !memory_copy_to_user(a1, time, sizeof(time))) return -14;
        int32_t zone[2] = {0};
        if (a2 && !memory_copy_to_user(a2, zone, sizeof(zone))) return -14;
        return 0;
    }
    if (nr == 228) { /* clock_gettime: resolução de nanossegundos pelo TSC */
        struct { int64_t seconds, nanoseconds; } time;
        /* Com 10 ms de resolução (o tick), o Firefox via o tempo andar aos
         * saltos e calculava esperas e timers grosseiros. */
        uint64_t ns = scheduler_time_ns();
        time.seconds = (int64_t)(ns / 1000000000u);
        if (a1 == 0) time.seconds += maios_realtime_offset();
        time.nanoseconds = (int64_t)(ns % 1000000000u);
        return memory_copy_to_user(a2, &time, sizeof(time)) ? 0 : -14;
    }
    if (nr == 302 || nr == 97) { /* prlimit64 / getrlimit */
        if (nr == 97) {
            a4 = a2;
            a2 = a1;
            a1 = a3 = 0;
        }
        if ((int64_t)a1 != 0 && (int64_t)a1 != 1) return -3;
        if (a3) {
            uint64_t limit[2];
            if (!memory_copy_from_user(limit, a3, sizeof(limit))) return -14;
        }
        if (a4) {
            uint64_t cap = UINT64_MAX;
            if (a2 == 3) cap = LINUX_ELF_STACK_SIZE; /* RLIMIT_STACK */
            /* Keep descriptor scans bounded and cover the highest virtual fd. */
            if (a2 == 7) cap = 1024; /* RLIMIT_NOFILE */
            uint64_t limit[2] = {cap, cap};
            if (!memory_copy_to_user(a4, limit, sizeof(limit))) return -14;
        }
        return 0;
    }
    if (nr == 157) { /* prctl process attributes used by libc and Gecko */
        switch (a1) {
        case 1: case 4: case 8: case 14: case 28: case 29:
        case 36: case 38:
        case 0x59616d61u: /* PR_SET_PTRACER */
            return 0;
        case 15:
        { /* PR_SET_NAME: até 15 bytes, e o texto pode acabar junto com a página */
            char name[LINUX_TASK_NAME] = {0};
            for (size_t i = 0; i + 1 < sizeof(name); ++i) {
                if (!memory_copy_from_user(&name[i], a2 + i, 1)) return -14;
                if (!name[i]) break;
            }
            linux_proc_set_task_name(task_id, name);
            return 0;
        }
        case 16:
            return memory_copy_to_user(a2, linux_proc_task_name(task_id), LINUX_TASK_NAME) ? 0 : -14;
        case 2: case 3: case 7: case 13: case 19: case 21:
        case 25: case 27: case 30: case 32: case 34: case 37:
        case 39: case 40: case 42: case 46: case 58: case 66:
            if (a1 == 2 && a2)
                return memory_copy_to_user(a2, &(int){0}, sizeof(int)) ? 0 : -14;
            if (a1 == 40 && a2) {
                uint64_t clear_tid = 0;
                unsigned int id = task_current_id();
                if (id < MAIOS_TASK_LIMIT) clear_tid = linux_thread_clear_tid[id];
                return memory_copy_to_user(a2, &clear_tid, sizeof(clear_tid)) ? 0 : -14;
            }
            return 0;
        case 23: return a2 <= LINUX_LAST_CAPABILITY ? 1 : -22; /* PR_CAPBSET_READ */
        case 22: /* PR_SET_SECCOMP: no seccomp implementation */
        case 59: /* PR_SET_SYSCALL_USER_DISPATCH */
            return -LINUX_ENOSYS;
        default:
            return -22;
        }
    }
    if (nr == 221) return 0; /* fadvise64 is an advisory-only hint */
    if (nr == 435) { /* clone3: adapt the common thread/fork ABI to clone */
        uint64_t clone_args[11] = {0};
        if (a2 < 64) return -22;
        if (a2 > sizeof(clone_args)) return -7;
        if (!memory_copy_from_user(clone_args, a1, (size_t)a2)) return -14;
        uint64_t flags = clone_args[0];
        uint64_t exit_signal = clone_args[4];
        uint64_t stack = clone_args[5], stack_size = clone_args[6];
        const uint64_t clone_vm_vfork = 0x00000100ull | 0x00004000ull;
        const uint64_t clone_clear_sighand = 0x100000000ull;
        /* posix_spawn's clone3 child entry and argument are passed in RDX/R8.
         * Keep them intact: translating to clone repurposes both registers. */
        if ((flags & clone_vm_vfork) == clone_vm_vfork &&
            !(flags & ~(clone_vm_vfork | clone_clear_sighand)) &&
            exit_signal == 17 && !clone_args[1] && !clone_args[2] &&
            !clone_args[3] && !clone_args[7] && !clone_args[8] &&
            !clone_args[9] && !clone_args[10] && stack && stack_size &&
            stack <= UINT64_MAX - stack_size) {
            uint64_t child_stack = stack + stack_size;
            if (child_stack <= MAIOS_USER_BASE || child_stack > MAIOS_USER_LIMIT ||
                !memory_user_page_mapped((child_stack - 1u) & ~4095ull)) return -14;
            return linux_fork_process(saved_registers, child_stack, 1,
                                      (flags & clone_clear_sighand) != 0);
        }
        if (clone_args[1] || clone_args[8] || clone_args[9] || clone_args[10] ||
            exit_signal > 64 || (flags & 0x00001000ull)) return -38;
        uint64_t child_stack = 0;
        if (stack || stack_size) {
            if (!stack || !stack_size || stack > UINT64_MAX - stack_size) return -22;
            child_stack = stack + stack_size;
        }
        saved_registers[14] = 56;
        saved_registers[8] = flags | exit_signal;
        saved_registers[9] = child_stack;
        saved_registers[11] = clone_args[3]; /* parent_tid */
        saved_registers[5] = clone_args[2]; /* child_tid */
        saved_registers[7] = clone_args[7]; /* TLS */
        return linux_syscall_dispatch_locked(saved_registers);
    }
    if (nr == 318) { /* getrandom */
        if (a3 & ~7ull) return -22; /* GRND_NONBLOCK | GRND_RANDOM | GRND_INSECURE */
        uint64_t done = 0;
        while (done < a2) {
            uint8_t chunk[256];
            size_t count = a2 - done < sizeof(chunk) ? (size_t)(a2 - done) : sizeof(chunk);
            linux_random_bytes(chunk, count);
            if (!memory_copy_to_user(a1 + done, chunk, count))
                return done ? (int64_t)done : -14;
            done += count;
        }
        return (int64_t)done;
    }
    if (nr == 2 || nr == 257 || nr == 4 || nr == 6 || nr == 21 ||
        nr == 262 || nr == 269 || nr == 332 || nr == 439) {
        uint64_t path_address = (nr == 2 || nr == 4 || nr == 6 || nr == 21) ? a1 : a2;
        char path[160];
        size_t length = 0;
        int resource_path = 0;
        for (; length + 1 < sizeof(path); ++length) {
            if (!memory_copy_from_user(&path[length], path_address + length, 1)) break;
            if (!path[length]) break;
        }
        path[length < sizeof(path) ? length : sizeof(path) - 1] = 0;
        for (size_t i = 0; i + 5 < sizeof(path) && path[i]; ++i) {
            if ((path[i] == 'c' && path[i + 1] == 'u' && path[i + 2] == 'r' &&
                 path[i + 3] == 's' && path[i + 4] == 'o' && path[i + 5] == 'r') ||
                (path[i] == 'i' && path[i + 1] == 'c' && path[i + 2] == 'o' &&
                 path[i + 3] == 'n' && path[i + 4] == 's')) {
                resource_path = 1;
                break;
            }
        }
        int trace_resource = resource_path && task_id < MAIOS_TASK_LIMIT &&
            linux_process_pids[task_id] == 3 && linux_resource_path_trace_count < 64;
        if (trace_resource) {
            static const char prefix[] = "maiOS Linux path probe path=";
            linux_trace_write(prefix, sizeof(prefix) - 1);
            linux_trace_write(path, length);
        }
        int64_t result;
        if (nr == 2) result = linux_open(LINUX_AT_FDCWD, a1, a2, a3);
        else if (nr == 257) result = linux_open(a1, a2, a3, a4);
        else if (nr == 4 || nr == 6) result = linux_stat_at(LINUX_AT_FDCWD, a1, nr == 6 ? 0x100u : 0, a2);
        else if (nr == 21) result = linux_access_at(LINUX_AT_FDCWD, a1, a2, 0);
        else if (nr == 269) result = linux_access_at(a1, a2, a3, 0);
        else if (nr == 439) result = linux_access_at(a1, a2, a3, a4);
        else if (nr == 262) result = linux_stat_at(a1, a2, a4, a3);
        else { /* statx: preenche um struct stat no buffer e o converte */
            result = a3 & ~0x7900ull ? -22 : linux_stat_at(a1, a2, a3, a5);
            if (!result) result = linux_fs_stat_to_statx(a5);
        }
        if (trace_resource) {
            linux_trace_write(" result=", 8);
            linux_trace_hex64((uint64_t)result);
            linux_trace_write("\n", 1);
            ++linux_resource_path_trace_count;
        }
        return result;
    }
    if (nr == 319) return linux_memfd_create(a1, a2);
    if (nr == 290) return eventfd_create(a1, a2);
    int event = eventfd_index(a1);
    if (event >= 0 && (nr == 0 || nr == 1)) return eventfd_io(event, a2, a3, nr == 1);
    if (nr == 3) return linux_close_any(a1);
    if (nr == 436) { /* close_range(first, last, flags) */
        const uint64_t close_range_unshare = 2u, close_range_cloexec = 4u;
        if ((a3 & ~(close_range_unshare | close_range_cloexec)) || a1 > a2) return -22;
        uint64_t last = a2 > 1023u ? 1023u : a2;
        for (uint64_t fd = a1; fd <= last; ++fd) {
            if (a3 & close_range_cloexec) { /* arquivos, sockets e pipes */
                linux_fs_set_cloexec(fd);
                linux_socket_set_cloexec(fd, 1);
            }
            else (void)linux_close_any(fd);
        }
        return 0;
    }
    if (nr == 32) {
        return linux_duplicate_any(a1);
    }
    if (nr == 33) return linux_duplicate_fd(a1, a2);
    if (nr == 292) {
        if ((a3 & ~0x80000ull) || a1 == a2) return -22;
        int64_t result = linux_duplicate_fd(a1, a2);
        if (result >= 0 && a3) {
            linux_socket_set_cloexec((uint64_t)result, 1);
            linux_fs_set_cloexec((uint64_t)result);
        }
        return result;
    }
    if (nr == 5) return linux_fstat(a1, a2);
    if (nr == 90 || nr == 91 || nr == 268 || nr == 452) { /* chmod, fchmod, fchmodat, fchmodat2 */
        ext4_info_t info = { .mode = (uint16_t)(nr == 90 || nr == 91 ? a2 : a3) };
        if (nr == 90) return linux_set_attributes(LINUX_AT_FDCWD, a1, 1, EXT4_SET_MODE, &info);
        if (nr == 91) return linux_set_attributes(a1, 0, 1, EXT4_SET_MODE, &info);
        uint64_t flags = nr == 452 ? a4 : 0;
        if (flags & ~0x1100ull) return -22;
        return linux_set_attributes(a1, a2, !(flags & 0x100u), EXT4_SET_MODE, &info);
    }
    if (nr == 92 || nr == 94) /* chown, lchown */
        return linux_change_owner(LINUX_AT_FDCWD, a1, nr == 92, a2, a3);
    if (nr == 93) return linux_change_owner(a1, 0, 1, a2, a3); /* fchown */
    if (nr == 260) { /* fchownat */
        if (a5 & ~0x1100ull) return -22;
        char first = 1;
        if ((a5 & 0x1000u) && !memory_copy_from_user(&first, a2, 1)) return -14;
        return linux_change_owner(a1, first ? a2 : 0, !(a5 & 0x100u), a3, a4);
    }
    if (nr == 280) /* utimensat */
        return a4 & ~0x1100ull ? -22 : linux_set_times(a1, a2, a3, !(a4 & 0x100u), 1000000000);
    if (nr == 235) return linux_set_times(LINUX_AT_FDCWD, a1, a2, 1, 1000000); /* utimes */
    if (nr == 261) return linux_set_times(a1, a2, a3, 1, 1000000); /* futimesat */
    if (nr == 8) return linux_socket_fd_valid(a1) || linux_pty_fd_valid(a1) ? -29 : linux_fs_seek(a1, (int64_t)a2, a3);
    if (nr == 17) return linux_pty_fd_valid(a1) ? -29 :
        linux_memfd_fd_valid(a1) ? linux_memfd_read(a1, a2, a3, a4, 1) :
        linux_fs_read(a1, a2, a3, a4, 1);
    if (nr == 18) return linux_pty_fd_valid(a1) ? -29 :
        linux_memfd_fd_valid(a1) ? linux_memfd_write(a1, a2, a3, a4, 1) :
        linux_fs_write(a1, a2, a3, a4, 1);
    if (nr == 72) {
        if (linux_memfd_fd_valid(a1)) {
            if (a2 == 0 || a2 == 1030) return linux_memfd_dup_min(a1, a3);
            if (a2 == 3) return linux_memfd_getfl(a1);
            if (a2 == 1 || a2 == 2 || a2 == 4) return 0;
            if (a2 == 1033 || a2 == 1034) return linux_memfd_seals(a1, a3, a2 == 1033);
            return -22;
        }
        if (eventfd_index(a1) >= 0) {
            if (a2 == 0 || a2 == 1030) return eventfd_dup_min(a1, a3);
            if (a2 == 3) return 2; /* O_RDWR, como no Linux */
            if (a2 == 1 || a2 == 2 || a2 == 4) return 0;
            return -22;
        }
        if (linux_socket_fd_valid(a1)) {
            if (a2 == 0 || a2 == 1030) {
                int64_t copy = linux_socket_dup_min(a1, a3);
                if (copy >= 0 && a2 == 1030) linux_socket_set_cloexec((uint64_t)copy, 1);
                return copy;
            }
            if (a2 == 1 || a2 == 2) return linux_socket_descriptor_flags(a1, a2, a3);
            if (a2 == 3) return linux_socket_getfl(a1);
            if (a2 == 4) return linux_socket_setfl(a1, a3);
            if (linux_socket_is_pipe(a1)) { /* F_SETPIPE_SZ e F_GETPIPE_SZ: tamanho fixo */
                if (a2 == 1031) return a3 <= 65536u ? 65536 : -1;
                if (a2 == 1032) return 65536;
            }
            return -22;
        }
        if (linux_pty_fd_valid(a1)) {
            if (a2 == 0 || a2 == 1030) return linux_pty_dup_min(a1, a3);
            if (a2 == 3) return 2; /* O_RDWR: o Ruby confere o modo em IO.new */
            if (a2 == 1 || a2 == 2 || a2 == 4) return 0;
            return -22;
        }
        return linux_fs_fcntl(a1, a2, a3);
    }
    if (nr == 73) { /* flock; process-level advisory lock */
        if (!linux_fs_fd_valid(a1)) return -LINUX_EBADF;
        uint64_t mode = a2 & ~4ull; /* LOCK_NB does not change lock ownership. */
        if ((a2 & ~15ull) || (mode != 1 && mode != 2 && mode != 8)) return -22;
        /* maiOS has one interactive user process; file ownership is tracked by
         * the Wayland server itself, so the advisory lock is a best-effort no-op. */
        return 0;
    }
    if (nr == 74 || nr == 75) return linux_fs_fsync(a1); /* fsync, fdatasync */
    if (nr == 162) { (void)linux_fs_sync(); return 0; } /* sync() não relata erros */
    if (nr == 79) return linux_fs_getcwd(a1, a2);
    if (nr == 80) return a1 ? linux_fs_chdir(LINUX_AT_FDCWD, a1) : -14;
    if (nr == 81) return linux_fs_chdir(a1, 0); /* fchdir */
    if (nr == 76) { /* truncate */
        int64_t fd = linux_open(LINUX_AT_FDCWD, a1, 0x801u, 0); /* não espera num FIFO */
        if (fd < 0) return fd;
        int64_t result = linux_fs_ftruncate((uint64_t)fd, (int64_t)a2);
        (void)linux_close_any((uint64_t)fd);
        return result;
    }
    if (nr == 85) return linux_open(LINUX_AT_FDCWD, a1, 0x241u, a2); /* creat */
    if (nr == 9) { /* mmap: anonymous, private file-backed, or shared memfd */
        const uint64_t map_shared = 0x01u, map_private = 0x02u, map_anonymous = 0x20u;
        int anonymous = (a4 & map_anonymous) != 0;
        int shared_memfd = !anonymous && (a4 & map_shared) && linux_memfd_fd_valid(a5);
        if (!a2 || (!!(a4 & map_private) == !!(a4 & map_shared)) ||
            (anonymous && ((int32_t)a5 != -1 || a6)) ||
            (!anonymous && ((int32_t)a5 == -1 || (a6 & 4095u)))) return -22;
        if (a2 > SIZE_MAX - 4095u) return -22;
        uint64_t length = (a2 + 4095u) & ~4095ull;
        uint64_t ceiling = MAIOS_USER_LIMIT - 16u * 1024u * 1024u;
        if (!anonymous) fs_lock_enter();
        int64_t result = linux_mmap(task_id, a1, a3, a4, a5, a6, length, ceiling,
                                    anonymous, shared_memfd);
        if (!anonymous) fs_lock_leave();
        return result;
    }
    if (nr == 10) { /* mprotect */
        if (a2 > SIZE_MAX - 4095u || !a2) return -22;
        uint64_t length = (a2 + 4095u) & ~4095ull;
        if (a1 < MAIOS_USER_BASE || a1 >= MAIOS_USER_LIMIT ||
            (a1 & 4095u) || length > MAIOS_USER_LIMIT - a1) return -22;
        if ((a3 & 2u) && !linux_memfd_may_protect_writable(a1, length)) return -1;
        return memory_protect_user(a1, (size_t)length, (int)a3) ? 0 : -12;
    }
    if (nr == 11) { /* munmap */
        if (a2 > SIZE_MAX - 4095u || !a2) return -22;
        uint64_t length = (a2 + 4095u) & ~4095ull;
        return memory_unmap_user(a1, (size_t)length) ? 0 : -22;
    }
    if (nr == 12) { /* brk */
        linux_vm_layout_t *layout = linux_vm_layout(task_id);
        if (!layout->program_break) layout->program_break = MAIOS_USER_BASE + 0x10000000ull;
        if (!a1) return (int64_t)layout->program_break;
        uint64_t ceiling = MAIOS_USER_LIMIT - 16u * 1024u * 1024u;
        if (a1 < layout->program_break || a1 > ceiling) return (int64_t)layout->program_break;
        uint64_t page = (layout->program_break + 4095u) & ~4095ull;
        uint64_t end = (a1 + 4095u) & ~4095ull;
        while (page < end) {
            if (!memory_user_page_mapped(page)) {
                uint64_t physical = memory_alloc_page();
                if (!physical || !memory_map_user_page(page, physical, 1))
                    return (int64_t)layout->program_break;
            }
            page += 4096u;
        }
        layout->program_break = a1;
        return (int64_t)layout->program_break;
    }
    if (nr == 16) { /* basic terminal ioctls */
        if (a2 == 0x5451u || a2 == 0x5450u) { /* FIOCLEX / FIONCLEX */
            if (!linux_fd_valid(a1)) return -LINUX_EBADF;
            if (linux_socket_fd_valid(a1)) return linux_socket_descriptor_flags(a1, 2, a2 == 0x5451u);
            return linux_fs_fd_valid(a1) ? linux_fs_fcntl(a1, 2, a2 == 0x5451u) : 0;
        }
        if (linux_pty_fd_valid(a1)) return linux_pty_ioctl(a1, a2, a3);
        if (linux_socket_fd_valid(a1)) return linux_socket_ioctl(a1, a2, a3);
        if (!linux_fs_fd_console(a1)) return linux_fd_valid(a1) ? -25 : -LINUX_EBADF; /* ENOTTY */
        console_tty_t *tty = &console_ttys[tty_index()];
        int64_t job = linux_tty_job_ioctl(linux_process_tty(), 0, a2, a3);
        if (job <= 0) return job;
        if (a2 == 0x5401u || a2 == 0x802c542au) { /* TCGETS / TCGETS2 */
            linux_kernel_termios_t termios = { .iflag = tty->iflag, .oflag = 0x5u,
                .cflag = 0xbfu, .lflag = tty->lflag };
            termios.cc[0] = 3;  /* VINTR */
            termios.cc[1] = 28; /* VQUIT */
            termios.cc[2] = 127;/* VERASE */
            termios.cc[3] = 21; /* VKILL */
            termios.cc[4] = 4;  /* VEOF */
            termios.cc[6] = 1;  /* VMIN */
            termios.cc[8] = 17; /* VSTART */
            termios.cc[9] = 19; /* VSTOP */
            termios.cc[10] = 26;/* VSUSP */
            if (a2 == 0x802c542au) {
                linux_kernel_termios2_t termios2 = {0};
                termios2.iflag = termios.iflag; termios2.oflag = termios.oflag;
                termios2.cflag = termios.cflag; termios2.lflag = termios.lflag;
                termios2.line = termios.line;
                for (size_t i = 0; i < sizeof(termios.cc); ++i) termios2.cc[i] = termios.cc[i];
                termios2.ispeed = 15; termios2.ospeed = 15; /* B38400 */
                return memory_copy_to_user(a3, &termios2, sizeof(termios2)) ? 0 : -14;
            }
            return memory_copy_to_user(a3, &termios, sizeof(termios)) ? 0 : -14;
        }
        if (a2 == 0x5402u || a2 == 0x5403u || a2 == 0x5404u ||
            a2 == 0x402c542bu || a2 == 0x402c542cu || a2 == 0x402c542du) {
            /* TCSETS* / TCSETS*2 */
            int64_t allowed = linux_tty_access(linux_process_tty(), LINUX_SIGTTOU);
            if (allowed) return allowed;
            linux_kernel_termios_t termios;
            if (a2 == 0x402c542bu || a2 == 0x402c542cu || a2 == 0x402c542du) {
                linux_kernel_termios2_t termios2;
                if (!memory_copy_from_user(&termios2, a3, sizeof(termios2))) return -14;
                tty->lflag = termios2.lflag;
                tty->iflag = termios2.iflag;
            } else {
                if (!memory_copy_from_user(&termios, a3, sizeof(termios))) return -14;
                tty->lflag = termios.lflag;
                tty->iflag = termios.iflag;
            }
            if (!(tty->lflag & TTY_ICANON)) {
                tty->length = tty->offset = 0;
                tty->ready = 0;
            }
            return 0;
        }
        if (a2 == 0x5413u) { /* TIOCGWINSZ */
            unsigned short rows, cols;
            maios_console_size(linux_task_console(task_id), &rows, &cols);
            linux_winsize_t size = {rows, cols, 0, 0};
            return memory_copy_to_user(a3, &size, sizeof(size)) ? 0 : -14;
        }
        if (a2 == 0x5414u) return 0; /* TIOCSWINSZ */
        return -LINUX_ENOSYS;
    }
    if (nr == 1) { /* write */
        if (linux_socket_fd_valid(a1)) {
            int64_t written = linux_socket_write(a1, a2, a3);
            if (written == -32) linux_signal_broken_pipe();
            return written;
        }
        if (linux_pty_fd_valid(a1)) return linux_pty_write(a1, a2, a3);
        if (linux_memfd_fd_valid(a1)) return linux_memfd_write(a1, a2, a3, 0, 0);
        return linux_fs_fd_console(a1) ? tty_write(a2, a3) : linux_fs_write(a1, a2, a3, 0, 0);
    }
    if (nr == 0) { /* read from console */
        if (linux_socket_fd_valid(a1)) return linux_socket_read(a1, a2, a3);
        if (linux_pty_fd_valid(a1)) return linux_pty_read(a1, a2, a3);
        if (linux_memfd_fd_valid(a1)) return linux_memfd_read(a1, a2, a3, 0, 0);
        return linux_fs_fd_console(a1) ? tty_read(a2, a3) : linux_fs_read(a1, a2, a3, 0, 0);
    }
    if (nr == 60 || nr == 231) linux_process_exit((uint32_t)(a1 & 0xffu) << 8, nr == 231);
    static uint8_t reported[512]; /* cada chamada que falta aparece uma vez */
    if (nr < sizeof(reported) && !reported[nr]) {
        reported[nr] = 1;
        linux_trace_write("maiOS Linux ENOSYS trace nr=0x",
                                  sizeof("maiOS Linux ENOSYS trace nr=0x") - 1);
        linux_trace_hex64(nr);
        linux_trace_write(" a1=0x", sizeof(" a1=0x") - 1);
        linux_trace_hex64(a1);
        linux_trace_write(" a2=0x", sizeof(" a2=0x") - 1);
        linux_trace_hex64(a2);
        linux_trace_write(" a3=0x", sizeof(" a3=0x") - 1);
        linux_trace_hex64(a3);
        linux_trace_write(" a4=0x", sizeof(" a4=0x") - 1);
        linux_trace_hex64(a4);
        linux_trace_write(" a5=0x", sizeof(" a5=0x") - 1);
        linux_trace_hex64(a5);
        linux_trace_write(" a6=0x", sizeof(" a6=0x") - 1);
        linux_trace_hex64(a6);
        linux_trace_write("\n", 1);
    }
    return -LINUX_ENOSYS;
}

void linux_report_limit(const char *what, unsigned int *reported)
{
    if ((*reported)++ >= 3) return;
    static const char prefix[] = "maiOS: limite atingido: ";
    maios_linux_console_write(prefix, sizeof(prefix) - 1);
    size_t length = 0;
    while (what[length]) ++length;
    maios_linux_console_write(what, length);
    maios_linux_console_write("\n", 1);
}
