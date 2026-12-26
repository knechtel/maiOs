#include <stdint.h>
#include "percpu.h"
#include "klock.h"
#include "fslock.h"
#include "linux_compat.h"
#include "maios_display.h"
#include "memory.h"
#include "linux_fs.h"
#include "linux_elf.h"
#include "linux_socket.h"
#include "linux_pty.h"
#include "linux_memfd.h"

#include "scheduler.h"

extern int maios_ssh_django_runserver(void);
extern int maios_ssh_django_stop(void);
extern void maios_linux_console_write(const char *, size_t);
static void linux_print_hex64(uint64_t value);
static void linux_trace_write(const char *text, size_t length);
static void linux_trace_hex64(uint64_t value);
extern void maios_debug_write(const char *text, size_t length);

#define LINUX_ENOSYS 38
#define LINUX_EBADF 9
#define LINUX_EXIT_SENTINEL ((int64_t)0x8000000000000000ull)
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
typedef struct { uint64_t user_rsp, kernel_rsp, return_rsp, exit_code, kernel_rflags; } syscall_cpu_t;
#define LINUX_THREAD_STACK_SIZE 65536u
static syscall_cpu_t syscall_cpus[MAIOS_TASK_LIMIT];
static uint8_t linux_thread_stacks[MAIOS_TASK_LIMIT][LINUX_THREAD_STACK_SIZE]
    __attribute__((aligned(16)));
static uint64_t linux_thread_clear_tid[MAIOS_TASK_LIMIT];
static uint32_t linux_timer_ids[16];
static uint32_t linux_timer_count;
static uint64_t linux_signal_wait_key[MAIOS_TASK_LIMIT];
typedef struct {
    uint32_t id, clock_id, notify, signal_number, target_tid;
    uint64_t signal_value, deadline, interval;
    uint8_t active;
} linux_posix_timer_t;
typedef struct {
    uint32_t target_tid, signal_number;
    uint64_t signal_value;
    uint8_t used;
} linux_pending_signal_t;
typedef struct {
    uint64_t address_space;
    uint64_t vfork_generation;
    uint32_t parent_pid;
    uint32_t exit_status;
    uint8_t used;
    uint8_t exited;
    uint8_t leader_exited;
    uint8_t vfork_active;
} linux_process_t;
static linux_posix_timer_t linux_timers[16];
static linux_pending_signal_t linux_pending_signals[16];
static linux_process_t linux_processes[MAIOS_TASK_LIMIT];
static uint8_t linux_wait_keys[MAIOS_TASK_LIMIT];
static volatile uint64_t linux_wait_generations[MAIOS_TASK_LIMIT];
static uint32_t linux_process_pids[MAIOS_TASK_LIMIT];
static unsigned int linux_lifecycle_trace_count;
static unsigned int linux_wait_trace_count;
static unsigned int linux_enosys_trace_count;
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
static uint32_t terminal_lflag = 0x0au; /* ECHO | ICANON */
static uint32_t terminal_iflag = 0x500u; /* ICRNL | IXON */
extern int maios_linux_console_read_char(void);

/* The Enter key is a carriage return, as on a real terminal; like Linux, the
 * tty turns it into '\n' only while ICRNL is set. Raw-mode programs (nano)
 * clear ICRNL and expect '\r': '\n' would be Ctrl+J. */
static int console_input_char(void)
{
    for (;;) {
        int ch = maios_linux_console_read_char();
        if (ch == '\n') ch = '\r';
        if (ch == '\r' && (terminal_iflag & 0x80u)) continue;      /* IGNCR */
        if (ch == '\r' && (terminal_iflag & 0x100u)) ch = '\n';   /* ICRNL */
        return ch;
    }
}
static uint8_t canonical_line[1024];
static size_t canonical_length, canonical_offset;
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
#define EPOLL_WATCH_COUNT 32u
static int linux_fd_valid(uint64_t fd);
static int eventfd_index(uint64_t fd);
extern int maios_linux_console_input_ready(void);
typedef struct __attribute__((packed)) { uint32_t events; uint64_t data; } linux_epoll_event_t;
typedef struct { int32_t fd; uint32_t events; uint64_t data; uint8_t used; } linux_epoll_watch_t;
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
    } else if (fd == 0) {
        if (maios_linux_console_input_ready()) *ready |= 0x001u;
    } else if (fd == 1 || fd == 2 || linux_fs_fd_valid(fd)) {
        *ready |= 0x004u;
        if (fd >= 3) *ready |= 0x001u;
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
    if (event.events & ~(0x001u | 0x004u | 0x008u | 0x010u | 0x2000u |
                         0x20000000u | 0x40000000u | 0x80000000u))
        return -22;
    if (operation == 1) { /* EPOLL_CTL_ADD */
        if (found >= 0) return -17;
        if (free_slot < 0) return -28;
        found = free_slot;
    } else if (operation != 3) return -22; /* EPOLL_CTL_MOD */
    else if (found < 0) return -2;
    epoll->watches[found] = (linux_epoll_watch_t){
        .fd = (int32_t)fd, .events = event.events, .data = event.data, .used = 1
    };
    return 0;
}

static int64_t epoll_wait_linux(uint64_t epfd, uint64_t output, uint64_t maximum,
                                int64_t timeout_ms)
{
    int index = epoll_index(epfd);
    if (index < 0) return -LINUX_EBADF;
    if (!output || !maximum || maximum > EPOLL_WATCH_COUNT || timeout_ms < -1) return -22;
    uint64_t start = scheduler_ticks();
    uint64_t timeout_ticks = timeout_ms < 0 ? UINT64_MAX : ((uint64_t)timeout_ms + 9u) / 10u;
    for (;;) {
        uint32_t seen = io_event_generation();
        linux_epoll_event_t ready_events[EPOLL_WATCH_COUNT];
        unsigned int count = 0;
        linux_epoll_t *epoll = &epolls[index];
        for (unsigned int i = 0; i < EPOLL_WATCH_COUNT && count < maximum; ++i) {
            linux_epoll_watch_t *watch = &epoll->watches[i];
            if (!watch->used) continue;
            uint32_t ready;
            if (!epoll_fd_event((uint32_t)watch->fd, watch->events, &ready)) continue;
            ready_events[count++] = (linux_epoll_event_t){ .events = ready, .data = watch->data };
        }
        if (count) {
            size_t bytes = count * sizeof(ready_events[0]);
            return memory_copy_to_user(output, ready_events, bytes) ? (int64_t)count : -14;
        }
        if (!timeout_ticks || (timeout_ticks != UINT64_MAX &&
            scheduler_ticks() - start >= timeout_ticks)) return 0;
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
    return linux_fs_fstat(fd, user_stat);
}

static int64_t linux_duplicate_fd(uint64_t source, uint64_t target)
{
    int source_memfd = linux_memfd_fd_valid(source);
    int source_socket = linux_socket_fd_valid(source);
    int source_pty = linux_pty_fd_valid(source);
    int source_eventfd = eventfd_index(source);
    if (source == target && linux_fd_valid(source)) return (int64_t)source;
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
extern void maios_linux_console_write(const char *, size_t);
extern int maios_linux_console_read_char(void);
extern int maios_linux_console_input_ready(void);
extern void maios_linux_console_set_echo(int enabled);
extern void maios_linux_console_reset(void);
extern void maios_linux_console_size(unsigned short *rows, unsigned short *cols);
extern int maios_background_ssh_should_exit(void);
extern void maios_gui_poll_mouse(void);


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

static unsigned int linux_queue_timer_signal(uint32_t tid, uint32_t signal_number,
                                             uint64_t value)
{
    for (unsigned int i = 0; i < 16; ++i) {
        if (linux_pending_signals[i].used) continue;
        linux_pending_signals[i].used = 1;
        linux_pending_signals[i].target_tid = tid;
        linux_pending_signals[i].signal_number = signal_number;
        linux_pending_signals[i].signal_value = value;
        if (tid && tid <= MAIOS_TASK_LIMIT)
            (void)task_wake_key((uint64_t)(uintptr_t)&linux_signal_wait_key[tid - 1], UINT32_MAX);
        return 1;
    }
    return 0;
}

void linux_timer_tick(uint64_t now)
{
    for (unsigned int i = 0; i < 16; ++i) {
        linux_posix_timer_t *timer = &linux_timers[i];
        if (!timer->id || !timer->active || !timer->deadline || now < timer->deadline) continue;
        if (timer->notify != 1 && timer->signal_number)
            (void)linux_queue_timer_signal(timer->target_tid, timer->signal_number,
                                           timer->signal_value);
        if (timer->interval) {
            do { timer->deadline += timer->interval; }
            while (timer->deadline <= now && timer->deadline <= UINT64_MAX - timer->interval);
        } else {
            timer->deadline = 0;
            timer->active = 0;
        }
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
    wrmsr64(MSR_GS_BASE, 0);
    wrmsr64(MSR_KERNEL_GS_BASE, 0);
}

void linux_compat_init(void)
{
    linux_compat_cpu_init();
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

void linux_set_kernel_stack(uint64_t stack_top)
{
    unsigned int id = task_current_id();
    syscall_cpus[id].kernel_rsp = stack_top;
    percpu_set_kernel_stack(stack_top);
    task_set_current_kernel_stack(stack_top);
    uint64_t cpu_base = (uint64_t)(uintptr_t)&syscall_cpus[id];
    wrmsr64(MSR_FS_BASE, 0);
    wrmsr64(MSR_GS_BASE, cpu_base);
    wrmsr64(MSR_KERNEL_GS_BASE, 0);
    task_set_current_cpu_context(0, cpu_base, 0);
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

void linux_process_reset(void)
{
    uint64_t flags = kernel_lock_irqsave();
    task_kill_linux_threads();
    linux_lifecycle_trace_count = 0;
    linux_wait_trace_count = 0;
    task_linux_files_reset();
    linux_socket_process_reset();
    linux_memfd_process_reset();
    for (unsigned int i = 0; i < EVENTFD_OBJECT_COUNT; ++i) eventfds[i] = (__typeof__(eventfds[0])){0};
    for (unsigned int task = 0; task < MAIOS_TASK_LIMIT; ++task)
        for (unsigned int i = 0; i < EVENTFD_COUNT; ++i) task_event_fds[task][i] = 0;
    for (unsigned int i = 0; i < EPOLL_OBJECT_COUNT; ++i) epolls[i] = (linux_epoll_t){0};
    for (unsigned int task = 0; task < MAIOS_TASK_LIMIT; ++task)
        for (unsigned int i = 0; i < EPOLL_COUNT; ++i) task_epoll_fds[task][i] = 0;
    linux_pty_process_reset();
    linux_fs_process_reset();
    unsigned int root_task = task_current_id();
    for (unsigned int i = 0; i < MAIOS_TASK_LIMIT; ++i) {
        syscall_cpus[i].exit_code = 0;
        syscall_cpus[i].user_rsp = 0;
        syscall_cpus[i].kernel_rsp = 0;
        syscall_cpus[i].return_rsp = 0;
        syscall_cpus[i].kernel_rflags = 0;
        linux_thread_clear_tid[i] = 0;
        linux_signal_wait_key[i] = 0;
    }
    linux_timer_count = 0;
    for (unsigned int i = 0; i < MAIOS_TASK_LIMIT; ++i) {
        linux_processes[i] = (linux_process_t){0};
        linux_wait_keys[i] = 0;
        linux_wait_generations[i] = 0;
        linux_vm_layouts[i] = (linux_vm_layout_t){0};
        linux_process_pids[i] = i == root_task ? 1u : 0u;
    }
    for (unsigned int i = 0; i < 16; ++i) {
        linux_timer_ids[i] = 0;
        linux_timers[i] = (linux_posix_timer_t){0};
        linux_pending_signals[i] = (linux_pending_signal_t){0};
    }
    terminal_lflag = 0x0au;
    terminal_iflag = 0x500u;
    canonical_length = canonical_offset = 0;
    maios_linux_console_reset();
    wrmsr64(MSR_FS_BASE, 0);
    kernel_lock_irqrestore(flags);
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

static int64_t linux_fork_process(uint64_t *saved_registers, uint64_t child_stack,
                                  int wait_for_exec)
{
    unsigned int parent_task = task_current_id();
    if (parent_task >= MAIOS_TASK_LIMIT) return -11;
    /* O fs lock vem antes de criar o filho: copiar as tabelas de arquivos
     * (linux_fs_process_fork) pode esperar por ele, e a criança já estaria
     * pronta para rodar em outra CPU sem seus descritores. Solto antes da
     * espera do vfork, porque o execve do filho precisa dele. */
    fs_lock_enter();
    scheduler_critical_enter();
    unsigned int slot;
    for (slot = 1; slot < MAIOS_TASK_LIMIT; ++slot) {
        if (task_slot_available(slot) && !syscall_cpus[slot].kernel_rsp &&
            !linux_processes[slot].used) break;
    }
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
    uint64_t child_kernel_stack = (uint64_t)(uintptr_t)
        (linux_thread_stacks[slot] + LINUX_THREAD_STACK_SIZE);
    uint64_t child_user_gs = rdmsr64(MSR_KERNEL_GS_BASE);
    int child_task = task_create_linux_user(registers, saved_registers[12],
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
        .vfork_active = wait_for_exec != 0
    };
    linux_process_pids[child_task] = child_task + 1;
    *linux_vm_layout((unsigned int)child_task) = *linux_vm_layout(parent_task);
    if (linux_lifecycle_trace_count < 48) {
        linux_trace_write("maiOS Linux: fork pid=0x",
                                  sizeof("maiOS Linux: fork pid=0x") - 1);
        linux_trace_hex64((uint64_t)child_task + 1);
        linux_trace_write(" parent=0x", 10);
        linux_trace_hex64(linux_processes[child_task].parent_pid);
        linux_trace_write("\n", 1);
        ++linux_lifecycle_trace_count;
    }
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

enum { LINUX_WNOHANG = 1, LINUX_WEXITED = 4, LINUX_WNOWAIT = 0x01000000 };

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
                (requested > 0 && requested != (int64_t)i + 1)) continue;
            matching_child = 1;
            if (!child->exited) continue;
            uint32_t status = child->exit_status;
            uint32_t child_pid = i + 1;
            /* Linux x86-64 siginfo_t, using the SIGCHLD member of its union. */
            uint32_t info[32] = {
                [0] = 17, /* SIGCHLD */
                [2] = (status & 0x7f) ? 2 : 1, /* CLD_KILLED or CLD_EXITED */
                [4] = child_pid,
                [6] = (status & 0x7f) ? (status & 0x7f) : (status >> 8)
            };
            uint8_t usage[144] = {0};
            if ((result_address && !memory_copy_to_user(result_address,
                    waitid ? (const void *)info : (const void *)&status,
                    waitid ? sizeof(info) : sizeof(status))) ||
                (usage_address && !memory_copy_to_user(usage_address, usage, sizeof(usage)))) {
                scheduler_critical_leave();
                return -14;
            }
            if (!(options & LINUX_WNOWAIT)) {
                uint64_t child_space = child->address_space;
                *child = (linux_process_t){0};
                syscall_cpus[i].kernel_rsp = 0;
                linux_process_pids[i] = 0;
                task_reap(i);
                memory_destroy_address_space(child_space);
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
        (void)task_block_on_if_unchanged(
            (uint64_t)(uintptr_t)&linux_wait_keys[wait_slot],
            &linux_wait_generations[wait_slot], generation);
    }
}

static int64_t linux_wait4(uint64_t requested_pid, uint64_t status_address,
                           uint64_t options, uint64_t usage_address)
{
    int64_t requested = (int64_t)requested_pid;
    if (options & ~((uint64_t)LINUX_WNOHANG)) return -22;
    if (requested == 0 || requested < -1) return -10;
    return linux_wait_child(requested, status_address, options, usage_address, 0);
}

static int64_t linux_waitid(uint64_t id_type, uint64_t id, uint64_t info_address,
                            uint64_t options, uint64_t usage_address)
{
    const uint64_t supported = LINUX_WEXITED | LINUX_WNOHANG | LINUX_WNOWAIT;
    if (!(options & LINUX_WEXITED) || (options & ~supported)) return -22;
    if (id_type > 1 || (id_type == 1 && (!id || id > INT32_MAX))) return -22;
    return linux_wait_child(id_type == 0 ? -1 : (int64_t)id, info_address,
                            options, usage_address, 1);
}

static void linux_stop_task(unsigned int id, int waitable)
{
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

static void linux_process_exit(uint32_t wait_status, int group_exit)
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
    if (linux_lifecycle_trace_count < 48) {
        linux_trace_write("maiOS Linux: exit pid=0x",
                                  sizeof("maiOS Linux: exit pid=0x") - 1);
        linux_trace_hex64(pid);
        linux_trace_write(" status=0x", 10);
        linux_trace_hex64(process->exit_status & 0x7fu
            ? 128u + (process->exit_status & 0x7fu) : process->exit_status >> 8);
        linux_trace_write(" parent=0x", 10);
        linux_trace_hex64(process->parent_pid);
        linux_trace_write("\n", 1);
        ++linux_lifecycle_trace_count;
    }
    linux_vfork_complete(leader);
    process->exited = 1;
    unsigned int wait_slot = process->parent_pid - 1;
    ++linux_wait_generations[wait_slot];
    (void)task_wake_key((uint64_t)(uintptr_t)&linux_wait_keys[wait_slot],
                       UINT32_MAX);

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

void linux_report_user_exception(uint64_t vector, uint64_t error, uint64_t rip,
                                 uint64_t address, uint64_t user_r13,
                                 uint64_t user_r15)
{
    /* Entrada pelo stub de exceção (IF=0). Se o processo morrer, a tarefa
     * não volta e a profundidade do lock some junto com ela. */
    kernel_lock_acquire();
    /* Thread de um processo já encerrado (ex.: expulsa do espaço destruído
     * por TLB_EVICT): sai sem relatar nada. */
    task_exit_if_killed();
    linux_report_exception("usuario Linux", vector, error, rip, address);
    if (vector == 13) {
        maios_linux_console_write("R13=0x", 6);
        linux_print_hex64(user_r13);
        maios_linux_console_write(" R15=0x", 7);
        linux_print_hex64(user_r15);
        maios_linux_console_write("\n", 1);
    }
    if (task_is_linux_user()) {
        uint32_t signal = 11; /* SIGSEGV */
        if (vector == 0 || vector == 16 || vector == 19) signal = 8; /* SIGFPE */
        if (vector == 1 || vector == 3) signal = 5; /* SIGTRAP */
        if (vector == 6) signal = 4; /* SIGILL */
        linux_process_exit(signal, 1);
    }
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
static int64_t linux_path_exists(uint64_t dirfd, uint64_t user_path)
{
    int64_t fd = linux_fs_openat(dirfd, user_path, 0, 0);
    return fd < 0 ? fd : linux_fs_close((uint64_t)fd);
}

static int64_t linux_uname(uint64_t destination)
{
    linux_utsname_t name = {{
        "maiOS", "maiOS", "0.1-x86_64", "#1", "x86_64", "(none)"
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
    if (fd < 3 && fd != 0 && !linux_socket_fd_valid(fd) && !linux_pty_fd_valid(fd) &&
        !linux_memfd_fd_valid(fd) && !linux_fs_fd_redirected(fd))
        return -LINUX_EBADF;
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
        else if (fd >= 3 || linux_fs_fd_redirected(fd))
            received = linux_fs_read(fd, item.base, item.length, 0, 0);
        else {
            if (!item.length) continue;
            char byte = (char)console_input_char();
            received = memory_copy_to_user(item.base, &byte, 1) ? 1 : -14;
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
    if (fd < 3 && fd != 1 && fd != 2 && !linux_socket_fd_valid(fd) &&
        !linux_pty_fd_valid(fd) && !linux_memfd_fd_valid(fd) && !linux_fs_fd_redirected(fd))
        return -LINUX_EBADF;
    if (!count) {
        if (linux_socket_fd_valid(fd)) return linux_socket_write(fd, 0, 0);
        if (linux_pty_fd_valid(fd)) return linux_pty_write(fd, 0, 0);
        if (linux_memfd_fd_valid(fd)) return linux_memfd_write(fd, 0, 0, 0, 0);
        if ((fd == 1 || fd == 2) && !linux_fs_fd_redirected(fd)) return 0;
        return linux_fs_write(fd, 0, 0, 0, 0);
    }
    int64_t total = 0;
    for (uint64_t i = 0; i < count; ++i) {
        linux_iovec_t item;
        if (!memory_copy_from_user(&item, vector + i * sizeof(item), sizeof(item)))
            return total ? total : -14;
        if (item.length > 0x7fffffffffffffffull - (uint64_t)total)
            return total ? total : -22;
        if (linux_socket_fd_valid(fd) || linux_pty_fd_valid(fd) ||
            linux_memfd_fd_valid(fd) || fd >= 3 || linux_fs_fd_redirected(fd)) {
            int64_t written = linux_socket_fd_valid(fd)
                ? linux_socket_write(fd, item.base, item.length) :
                  linux_pty_fd_valid(fd) ? linux_pty_write(fd, item.base, item.length) :
                  linux_memfd_fd_valid(fd) ? linux_memfd_write(fd, item.base, item.length, 0, 0) :
                  linux_fs_write(fd, item.base, item.length, 0, 0);
            if (written < 0) return total ? total : written;
            total += written;
            if ((uint64_t)written < item.length) return total;
        } else {
            if (fd != 1 && fd != 2) return total ? total : -LINUX_EBADF;
            char buffer[256];
            uint64_t offset = 0;
            while (offset < item.length) {
                size_t length = (size_t)(item.length - offset);
                if (length > sizeof(buffer)) length = sizeof(buffer);
                if (!memory_copy_from_user(buffer, item.base + offset, length))
                    return total ? total : -14;
                maios_linux_console_write(buffer, length);
                offset += length;
                total += (int64_t)length;
            }
        }
    }
    return total;
}

static int64_t linux_select_ready(uint64_t nfds, uint64_t read_set,
                                  uint64_t write_set, uint64_t except_set)
{
    if (nfds > 1024) return -22;
    uint64_t reads[16] = {0}, writes[16] = {0}, excepts[16] = {0};
    if (read_set && !memory_copy_from_user(reads, read_set, sizeof(reads))) return -14;
    if (write_set && !memory_copy_from_user(writes, write_set, sizeof(writes))) return -14;
    if (except_set && !memory_copy_from_user(excepts, except_set, sizeof(excepts))) return -14;
    uint64_t ready = 0;
    for (uint64_t fd = 0; fd < 1024; ++fd) {
        uint64_t bit = 1ull << (fd & 63u);
        uint64_t *read_word = &reads[fd >> 6];
        uint64_t *write_word = &writes[fd >> 6];
        uint64_t *except_word = &excepts[fd >> 6];
        if (fd >= nfds || (fd >= 3 && !linux_fd_valid(fd))) {
            *read_word &= ~bit; *write_word &= ~bit; *except_word &= ~bit;
            continue;
        }
        int event = eventfd_index(fd);
        if (*read_word & bit) {
            if (event >= 0) {
                if (eventfds[event].value) ++ready;
                else *read_word &= ~bit;
            } else if (linux_socket_fd_valid(fd) ||
                (linux_pty_fd_valid(fd) ? linux_pty_read_ready(fd) :
                 (fd == 0 ? maios_linux_console_input_ready() : fd >= 3))) ++ready;
            else *read_word &= ~bit;
        }
        if (*write_word & bit) {
            if (event >= 0) {
                if (eventfds[event].value < UINT64_MAX - 1u) ++ready;
                else *write_word &= ~bit;
            } else if (linux_socket_fd_valid(fd) ||
                (linux_pty_fd_valid(fd) ? linux_pty_write_ready(fd) :
                 (fd == 1 || fd == 2 || fd >= 3))) ++ready;
            else *write_word &= ~bit;
        }
        if (*except_word & bit) { *except_word &= ~bit; }
    }
    if ((read_set && !memory_copy_to_user(read_set, reads, sizeof(reads))) ||
        (write_set && !memory_copy_to_user(write_set, writes, sizeof(writes))) ||
        (except_set && !memory_copy_to_user(except_set, excepts, sizeof(excepts)))) return -14;
    return (int64_t)ready;
}

extern int64_t maios_realtime_offset(void);
extern int64_t maios_display_syscall(uint64_t number, uint64_t argument, uint64_t timeout);

/* close() for any kind of descriptor. */
static int64_t linux_close_any(uint64_t fd)
{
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

/* Entrada de syscall (boot.s, com IF=0 pelo FMASK): o handler inteiro roda
 * com o kernel lock. Se a tarefa bloquear dentro da syscall, o escalonador
 * guarda a profundidade e solta o lock para a próxima tarefa. */
int64_t linux_syscall_dispatch(uint64_t *saved_registers)
{
    uint32_t depth_before = kernel_lock_depth();
    kernel_lock_acquire();
    task_exit_if_killed();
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
    kernel_lock_release();
    return result;
}

static int64_t linux_syscall_dispatch_locked(uint64_t *saved_registers)
{
    if (maios_background_ssh_should_exit()) {
        current_syscall_cpu()->exit_code = 0;
        return LINUX_EXIT_SENTINEL;
    }
    maios_gui_poll_mouse();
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
    if (nr == 232) return epoll_wait_linux(a1, a2, a3, (int64_t)a4);
    if (nr == 281) {
        if (a5 || a6) return -22;
        return epoll_wait_linux(a1, a2, a3, (int64_t)a4);
    }
    if (nr == MAIOS_SYS_DJANGO_RUNSERVER || nr == MAIOS_SYS_DJANGO_STOP) {
        if (!linux_pty_fd_valid(0) || !linux_pty_fd_valid(1)) return -LINUX_EBADF;
        return nr == MAIOS_SYS_DJANGO_RUNSERVER
            ? maios_ssh_django_runserver() : maios_ssh_django_stop();
    }
    if ((nr >= 41 && nr <= 55) || nr == 288) {
        int64_t result = linux_socket_syscall(nr, a1, a2, a3, a4, a5, a6);
        if (result != -38) return result;
    }
    if (nr == 59) {
        int64_t result = linux_elf_execve(a1, a2, a3, saved_registers);
        if (result == 0) linux_fs_exec_close();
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
            int result = task_block_on_if_u32_unchanged(
                key, (volatile uint32_t *)(uintptr_t)a1, (uint32_t)a3, deadline);
            if (result < 0) return -110; /* ETIMEDOUT */
            return result ? 0 : -11;
        }
        return -38;
    }
    if (nr == 222) { /* timer_create, including SIGEV_THREAD_ID used by glibc */
        if (a1 > 7) return -22;
        uint8_t event[64] = {0};
        if (a2 && !memory_copy_from_user(event, a2, sizeof(event))) return -14;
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
        timer->target_tid = notification == 4 ? target_tid : 1;
        timer->signal_value = signal_value; timer->deadline = timer->interval = 0;
        timer->active = 0;
        linux_timer_ids[id - 1] = id;
        if (id > linux_timer_count) linux_timer_count = id;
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
    if (nr == 128) { /* rt_sigtimedwait, used by glibc's SIGEV_THREAD helper */
        uint64_t mask;
        unsigned int tid = task_current_id() + 1;
        if (a5 != sizeof(mask) || !memory_copy_from_user(&mask, a1, sizeof(mask))) return -22;
        if (!mask || tid > MAIOS_TASK_LIMIT) return -22;
        for (;;) {
            for (unsigned int i = 0; i < 16; ++i) {
                linux_pending_signal_t *pending = &linux_pending_signals[i];
                if (!pending->used || pending->target_tid != tid ||
                    pending->signal_number > 64 ||
                    !(mask & (1ull << (pending->signal_number - 1)))) continue;
                uint32_t signo = pending->signal_number;
                if (a3) {
                    uint8_t info[128] = {0};
                    int32_t si_signo = (int32_t)signo, si_code = -2, si_tid = (int32_t)tid;
                    int32_t overrun = 0;
                    for (size_t j = 0; j < 4; ++j) info[j] = ((uint8_t *)&si_signo)[j];
                    for (size_t j = 0; j < 4; ++j) info[8 + j] = ((uint8_t *)&si_code)[j];
                    for (size_t j = 0; j < 4; ++j) info[16 + j] = ((uint8_t *)&si_tid)[j];
                    for (size_t j = 0; j < 4; ++j) info[20 + j] = ((uint8_t *)&overrun)[j];
                    for (size_t j = 0; j < 8; ++j) info[24 + j] = ((uint8_t *)&pending->signal_value)[j];
                    if (!memory_copy_to_user(a3, info, sizeof(info))) return -14;
                }
                pending->used = 0;
                return signo;
            }
            if (a4) return -11;
            task_block_on((uint64_t)(uintptr_t)&linux_signal_wait_key[tid - 1]);
        }
    }
    if (nr == 23) /* select */
        return linux_select_ready(a1, a2, a3, a4);
    if (nr == 270) { /* pselect6 */
        if (a6) {
            uint64_t mask[2];
            if (!memory_copy_from_user(mask, a6, sizeof(mask))) return -14;
        }
        return linux_select_ready(a1, a2, a3, a4);
    }
    if (nr == 7 || nr == 271) { /* poll / ppoll */
        typedef struct { int32_t fd; int16_t events, revents; } linux_pollfd_t;
        if (a2 > 64) return -22;
        uint64_t timeout_ticks = UINT64_MAX;
        if (nr == 7) {
            int64_t timeout_ms = (int64_t)a3;
            if (timeout_ms < -1) return -22;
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
            (void)io_event_wait(seen, scheduler_ticks() + 1u);
        }
    }
    if (nr == 19) return linux_readv(a1, a2, a3);
    if (nr == 20) return linux_writev(a1, a2, a3);
    if (nr == 22 || nr == 293) { /* pipe / pipe2: use an in-process AF_UNIX pair */
        uint64_t flags = nr == 293 ? a2 : 0;
        if (flags & ~(0x800u | 0x80000u)) return -22;
        return linux_socket_syscall(53, 1, 1u | flags, 0, a1, 0, 0);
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
    if (nr == 62) { /* kill: support signal 0 process probes used by Firefox */
        int64_t pid = (int64_t)a1;
        if (a2 > 64) return -22;
        if (pid <= 0) return -3; /* process groups are not modeled */
        for (unsigned int i = 0; i < MAIOS_TASK_LIMIT; ++i) {
            if (linux_process_pids[i] != (uint32_t)pid) continue;
            if (i == 0 || (linux_processes[i].used && !linux_processes[i].exited))
                return a2 == 0 ? 0 : -38;
        }
        return -3; /* ESRCH */
    }
    if (nr == 110) {
        unsigned int id = task_current_id();
        return id < MAIOS_TASK_LIMIT && linux_processes[id].used
            ? linux_processes[id].parent_pid : 0;
    }
    if (nr == 57) return linux_fork_process(saved_registers, 0, 0); /* fork */
    if (nr == 58) return linux_fork_process(saved_registers, 0, 1); /* vfork */
    if (nr == 61) return linux_wait4(a1, a2, a3, a4); /* wait4 */
    if (nr == 247) return linux_waitid(a1, a2, a3, a4, a5); /* waitid */
    if (nr == 111) return 1; /* getpgrp */
    if (nr == 112) return 1; /* setsid */
    if (nr == 121) return ((int64_t)a1 == 0 || a1 == 1) ? 1 : -3; /* getpgid */
    if (nr == 124) return ((int64_t)a1 == 0 || a1 == 1) ? 1 : -3; /* getsid */
    if (nr == 109) { /* setpgid for the single foreground process */
        if (((int64_t)a1 != 0 && a1 != 1) || (a2 != 0 && a2 != 1)) return -3;
        return 0;
    }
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
            return linux_fork_process(saved_registers, 0, 0);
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
            return linux_fork_process(saved_registers, a2, 1);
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
        /* Reserve an unused CPU context; task creation chooses the same free slot. */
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
        int tid = task_create_linux_user(registers, saved_registers[12], a2,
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
    if (nr == 13) { /* rt_sigaction: table is not delivered yet */
        uint8_t action[32];
        if (a2 && !memory_copy_from_user(action, a2, sizeof(action))) return -14;
        if (a3) {
            for (size_t i = 0; i < sizeof(action); ++i) action[i] = 0;
            if (!memory_copy_to_user(a3, action, sizeof(action))) return -14;
        }
        return 0;
    }
    if (nr == 14) { /* rt_sigprocmask */
        uint64_t new_mask, old_mask = 0;
        if (a2 && !memory_copy_from_user(&new_mask, a2, sizeof(new_mask))) return -14;
        if (a3 && !memory_copy_to_user(a3, &old_mask, sizeof(old_mask))) return -14;
        return 0;
    }
    if (nr == 28) return 0; /* madvise */
    if (nr == 77) return linux_memfd_fd_valid(a1)
        ? linux_memfd_ftruncate(a1, (int64_t)a2) : linux_fs_ftruncate(a1, (int64_t)a2);
    if (nr == 82) return linux_fs_rename(a1, a2);
    if (nr == 83) return linux_fs_mkdir(a1);
    if (nr == 88) return linux_fs_symlink(a1, a2);
    if (nr == 84) return linux_fs_unlink(a1, 1);
    if (nr == 87) return linux_fs_unlink(a1, 0);
    if (nr == 89) return linux_fs_readlink(a1, a2, a3);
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
    if (nr == 131) return 0; /* sigaltstack */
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
        static char process_name[16] = "firefox";
        switch (a1) {
        case 1: case 4: case 8: case 14: case 28: case 29:
        case 36: case 38:
        case 0x59616d61u: /* PR_SET_PTRACER */
            return 0;
        case 15:
            return a2 && memory_copy_from_user(process_name, a2, sizeof(process_name)) ? 0 : -14;
        case 16:
            return a2 && memory_copy_to_user(a2, process_name, sizeof(process_name)) ? 0 : -14;
        case 2: case 3: case 7: case 13: case 19: case 21:
        case 25: case 27: case 30: case 32: case 34: case 37:
        case 39: case 40: case 42: case 46: case 58: case 66:
            if (a1 == 2 && a2)
                return memory_copy_to_user(a2, &(int){0}, sizeof(int)) ? 0 : -14;
            if (a1 == 16 && a2) {
                static const char process_name[16] = "firefox";
                return memory_copy_to_user(a2, process_name, sizeof(process_name)) ? 0 : -14;
            }
            if (a1 == 40 && a2) {
                uint64_t clear_tid = 0;
                unsigned int id = task_current_id();
                if (id < MAIOS_TASK_LIMIT) clear_tid = linux_thread_clear_tid[id];
                return memory_copy_to_user(a2, &clear_tid, sizeof(clear_tid)) ? 0 : -14;
            }
            return 0;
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
            return linux_fork_process(saved_registers, child_stack, 1);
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
        if (nr == 2) result = linux_fs_open(a1, a2, a3);
        else if (nr == 257) result = linux_fs_openat(a1, a2, a3, a4);
        else if (nr == 4 || nr == 6) result = linux_fs_stat_path(a1, a2);
        else if (nr == 21) result = linux_fs_access(a1);
        else if (nr == 269 || nr == 439) {
            if ((int32_t)a1 != -100 || (a3 & ~7ull) ||
                (nr == 439 && (a4 & ~0x1200ull))) result = -22;
            else result = linux_fs_access(a2);
        }
        else if (nr == 262) {
            if ((a4 & 0x1000u) && a2) {
                char first;
                if (!memory_copy_from_user(&first, a2, sizeof(first))) result = -14;
                else if (!first) result = linux_fstat(a1, a3);
                else if ((int32_t)a1 != -100) result = -LINUX_EBADF;
                else result = linux_fs_stat_path(a2, a3);
            } else if ((int32_t)a1 != -100) result = -LINUX_EBADF;
            else result = linux_fs_stat_path(a2, a3);
        } else {
            if ((int32_t)a1 != -100 || (a3 & ~0x1000ull)) result = -22;
            else result = linux_fs_statx_path(a2, a5);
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
            if (a3 & close_range_cloexec) linux_fs_set_cloexec(fd); /* files only */
            else (void)linux_close_any(fd);
        }
        return 0;
    }
    if (nr == 32) {
        if (linux_memfd_fd_valid(a1)) return linux_memfd_dup_min(a1, 0);
        if (linux_socket_fd_valid(a1)) return linux_socket_dup_min(a1, 64);
        if (linux_pty_fd_valid(a1)) return linux_pty_dup_min(a1, 35);
        if (event >= 0) return eventfd_dup_min(a1, 0);
        return -LINUX_EBADF;
    }
    if (nr == 33) return linux_duplicate_fd(a1, a2);
    if (nr == 292) {
        if ((a3 & ~0x80000ull) || a1 == a2) return -22;
        return linux_duplicate_fd(a1, a2);
    }
    if (nr == 5) return linux_fstat(a1, a2);
    /* chmod/chown: o maiOS não guarda dono nem permissões (o stat devolve modos
     * fixos), então basta o arquivo existir. O gem install chama chmod em cada
     * arquivo extraído e desistia com ENOSYS. */
    if (nr == 91 || nr == 93) /* fchmod, fchown */
        return linux_pty_fd_valid(a1) || linux_fs_fd_valid(a1) ||
               linux_memfd_fd_valid(a1) || a1 < 3 ? 0 : -LINUX_EBADF;
    if (nr == 90 || nr == 92 || nr == 94) /* chmod, chown, lchown */
        return linux_pty_path_is_virtual(a1) ? 0 : linux_path_exists(-100, a1);
    if (nr == 268 || nr == 452) { /* fchmodat, fchmodat2 */
        uint64_t flags = nr == 268 ? 0 : a4;
        if (flags & ~0x1100ull) return -22;
        if (linux_pty_path_is_virtual(a2)) return 0;
        return linux_path_exists(a1, a2);
    }
    if (nr == 260) { /* fchownat */
        if (a5 & ~0x1100ull) return -22;
        if (linux_pty_path_is_virtual(a2)) return 0;
        return linux_path_exists(a1, a2);
    }
    if (nr == 8) return linux_fs_seek(a1, (int64_t)a2, a3);
    if (nr == 17) return linux_pty_fd_valid(a1) ? -29 :
        linux_memfd_fd_valid(a1) ? linux_memfd_read(a1, a2, a3, a4, 1) :
        linux_fs_read(a1, a2, a3, a4, 1);
    if (nr == 18) return linux_pty_fd_valid(a1) ? -29 :
        linux_memfd_fd_valid(a1) ? linux_memfd_write(a1, a2, a3, a4, 1) :
        linux_fs_write(a1, a2, a3, a4, 1);
    if (nr == 21) return linux_fs_access(a1);
    if (nr == 269 || nr == 439) {
        if ((int32_t)a1 != -100) return -LINUX_EBADF;
        if (a3 & ~7ull) return -22;
        if (nr == 439 && (a4 & ~0x1200ull)) return -22;
        return linux_fs_access(a2);
    }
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
            if (a2 == 0 || a2 == 1030) return linux_socket_dup_min(a1, a3);
            if (a2 == 1 || a2 == 2) return 0;
            if (a2 == 3) return linux_socket_getfl(a1);
            if (a2 == 4) return linux_socket_setfl(a1, a3);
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
    if (nr == 80) return linux_fs_chdir(a1);
    if (nr == 4 || nr == 6) return linux_fs_stat_path(a1, a2);
    if (nr == 262) {
        if ((a4 & 0x1000u) && a2) { /* AT_EMPTY_PATH: fstat on a descriptor */
            char first;
            if (!memory_copy_from_user(&first, a2, sizeof(first))) return -14;
            if (!first) return linux_fstat(a1, a3);
        }
        if ((int32_t)a1 != -100) return -LINUX_EBADF;
        return linux_fs_stat_path(a2, a3);
    }
    if (nr == 332) { /* statx for regular files in the ext4 namespace */
        if ((int32_t)a1 != -100 || (a3 & ~0x1000ull)) return -22;
        return linux_fs_statx_path(a2, a5);
    }
    if (nr == 263) {
        if ((int32_t)a1 != -100) return -LINUX_EBADF;
        return linux_fs_unlink(a2, (a3 & 0x200u) != 0);
    }
    if (nr == 258) {
        if ((int32_t)a1 != -100) return -LINUX_EBADF;
        return linux_fs_mkdir(a2);
    }
    if (nr == 267) {
        if ((int32_t)a1 != -100) return -LINUX_EBADF;
        return linux_fs_readlink(a2, a3, a4);
    }
    if (nr == 316) {
        if ((int32_t)a1 != -100 || (int32_t)a3 != -100 || a5) return -22;
        return linux_fs_rename(a2, a4);
    }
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
        if (linux_pty_fd_valid(a1)) return linux_pty_ioctl(a1, a2, a3);
        if (linux_socket_fd_valid(a1)) return linux_socket_ioctl(a1, a2, a3);
        if (a1 > 2) return -LINUX_EBADF;
        if (a2 == 0x5401u || a2 == 0x802c542au) { /* TCGETS / TCGETS2 */
            linux_kernel_termios_t termios = { .iflag = terminal_iflag, .oflag = 0x5u,
                .cflag = 0xbfu, .lflag = terminal_lflag };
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
            linux_kernel_termios_t termios;
            if (a2 == 0x402c542bu || a2 == 0x402c542cu || a2 == 0x402c542du) {
                linux_kernel_termios2_t termios2;
                if (!memory_copy_from_user(&termios2, a3, sizeof(termios2))) return -14;
                terminal_lflag = termios2.lflag;
                terminal_iflag = termios2.iflag;
            } else {
                if (!memory_copy_from_user(&termios, a3, sizeof(termios))) return -14;
                terminal_lflag = termios.lflag;
                terminal_iflag = termios.iflag;
            }
            maios_linux_console_set_echo((terminal_lflag & 0x8u) != 0);
            if (!(terminal_lflag & 0x2u)) canonical_length = canonical_offset = 0;
            return 0;
        }
        if (a2 == 0x5413u) { /* TIOCGWINSZ */
            unsigned short rows, cols;
            maios_linux_console_size(&rows, &cols);
            linux_winsize_t size = {rows, cols, 0, 0};
            return memory_copy_to_user(a3, &size, sizeof(size)) ? 0 : -14;
        }
        if (a2 == 0x5414u) return 0; /* TIOCSWINSZ */
        if (a2 == 0x540Fu || a2 == 0x5429u) { /* TIOCGPGRP / TIOCGSID */
            int32_t id = 1;
            return memory_copy_to_user(a3, &id, sizeof(id)) ? 0 : -14;
        }
        if (a2 == 0x5410u) { /* TIOCSPGRP */
            int32_t id;
            if (!memory_copy_from_user(&id, a3, sizeof(id))) return -14;
            return id == 1 ? 0 : -3;
        }
        return -LINUX_ENOSYS;
    }
    if (nr == 1) { /* write */
        if (linux_socket_fd_valid(a1)) return linux_socket_write(a1, a2, a3);
        if (linux_pty_fd_valid(a1)) return linux_pty_write(a1, a2, a3);
        if (linux_memfd_fd_valid(a1)) return linux_memfd_write(a1, a2, a3, 0, 0);
        if (a1 >= 3 || linux_fs_fd_redirected(a1)) return linux_fs_write(a1, a2, a3, 0, 0);
        if (a1 != 1 && a1 != 2) return -LINUX_EBADF;
        char buffer[256]; size_t done = 0;
        while (done < a3) {
            size_t count = (size_t)(a3 - done); if (count > sizeof(buffer)) count = sizeof(buffer);
            if (!memory_copy_from_user(buffer, a2 + done, count)) return done ? (int64_t)done : -14;
            maios_linux_console_write(buffer, count); done += count;
        }
        return (int64_t)done;
    }
    if (nr == 0) { /* read from console */
        if (linux_socket_fd_valid(a1)) return linux_socket_read(a1, a2, a3);
        if (linux_pty_fd_valid(a1)) return linux_pty_read(a1, a2, a3);
        if (linux_memfd_fd_valid(a1)) return linux_memfd_read(a1, a2, a3, 0, 0);
        if (a1 >= 3 || linux_fs_fd_redirected(a1)) return linux_fs_read(a1, a2, a3, 0, 0);
        if (a1 != 0) return -LINUX_EBADF;
        if (!a3) return 0;
        if (!(terminal_lflag & 0x2u)) {
            int ch = console_input_char();
            char c = (char)ch;
            return memory_copy_to_user(a2, &c, 1) ? 1 : -14;
        }
        if (canonical_offset >= canonical_length) {
            canonical_length = canonical_offset = 0;
            while (canonical_length < sizeof(canonical_line)) {
                char c = (char)console_input_char();
                if (c == '\b' || c == 0x7f) {
                    if (canonical_length) --canonical_length;
                    continue;
                }
                if (c == 4) break;
                canonical_line[canonical_length++] = (uint8_t)c;
                if (c == '\n') break;
            }
            if (!canonical_length) return 0;
        }
        size_t count = canonical_length - canonical_offset;
        if (count > a3) count = (size_t)a3;
        if (!memory_copy_to_user(a2, canonical_line + canonical_offset, count)) return -14;
        canonical_offset += count;
        if (canonical_offset == canonical_length) canonical_length = canonical_offset = 0;
        return (int64_t)count;
    }
    if (nr == 60 || nr == 231) {
        if (task_is_linux_user()) linux_process_exit((uint32_t)(a1 & 0xffu) << 8, nr == 231);
        current_syscall_cpu()->exit_code = a1 & 0xffu;
        return LINUX_EXIT_SENTINEL;
    }
    if (task_id < MAIOS_TASK_LIMIT && linux_process_pids[task_id] == 3 &&
        linux_enosys_trace_count < 64) {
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
        ++linux_enosys_trace_count;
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
