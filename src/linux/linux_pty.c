#include <stddef.h>
#include <stdint.h>
#include "linux_pty.h"
#include "linux_job.h"
#include "linux_signal.h"
#include "linux_socket.h"
#include "linux_memfd.h"
#include "memory.h"
#include "scheduler.h"



#define PTY_FD_FIRST 35u
#define PTY_FD_LIMIT 64u
#define PTY_FD_MAX 128u
#define PTY_BUFFER_SIZE 8192u
#define EAGAIN 11
#define EBADF 9
#define ENOSPC 28
#define EFAULT 14
#define EINVAL 22
#define EMFILE 24
#define ENOENT 2
#define ENOTTY 25
#define EIO 5
#define OPOST 0x1u
#define ONLCR 0x4u
#define ISIG 0x1u
#define ECHO 0x8u
#define TOSTOP 0x100u
#define ENXIO 6
#define O_NOCTTY 0x100u
#define NOFLSH 0x80u

typedef struct {
    uint8_t data[PTY_BUFFER_SIZE];
    uint16_t head, size;
} pty_ring_t;
typedef struct {
    uint32_t iflag, oflag, cflag, lflag;
    uint8_t line, cc[19];
} pty_termios_t;
typedef struct { uint16_t rows, columns, xpixel, ypixel; } pty_winsize_t;
typedef struct {
    uint64_t st_dev, st_ino, st_nlink;
    uint32_t st_mode, st_uid, st_gid, pad0;
    uint64_t st_rdev, st_size, st_blksize, st_blocks;
    int64_t atime_sec, atime_nsec, mtime_sec, mtime_nsec;
    int64_t ctime_sec, ctime_nsec, reserved[3];
} pty_stat_t;

typedef struct {
    pty_ring_t input, output; /* do mestre para o escravo, e a volta */
    pty_termios_t termios;
    pty_winsize_t winsize;
    uint16_t masters, slaves; /* descritores de cada ponta */
    uint8_t active, locked;
} pty_t;
static pty_t ptys[LINUX_PTYS];

/* Descritor: 0 livre, ou 1 + 2 * pty + (1 se é o escravo). */
static uint8_t task_fd_pty[MAIOS_TASK_LIMIT][PTY_FD_MAX];
#define ENDPOINT(index, slave) ((uint8_t)(1u + 2u * (index) + (slave)))
static pty_t *endpoint_pty(uint8_t endpoint) { return &ptys[(endpoint - 1u) / 2u]; }
static int endpoint_slave(uint8_t endpoint) { return (endpoint - 1u) & 1u; }
static linux_tty_t *pty_tty(const pty_t *pty) { return &linux_pty_ttys[pty - ptys]; }
static uint16_t *endpoint_references(uint8_t endpoint)
{
    pty_t *pty = endpoint_pty(endpoint);
    return endpoint_slave(endpoint) ? &pty->slaves : &pty->masters;
}

static uint8_t endpoint_for_fd(uint64_t fd)
{
    unsigned int task = task_linux_files_group(task_current_id());
    if (task >= MAIOS_TASK_LIMIT || fd >= PTY_FD_MAX) return 0;
    return task_fd_pty[task][fd];
}

/* O pty de /dev/pts/N, ou 0. */
static pty_t *pty_at_path(const char *path)
{
    if (__builtin_strncmp(path, "/dev/pts/", 9) || !path[9] || (path[9] == '0' && path[10])) return 0;
    unsigned int number = 0;
    for (const char *p = path + 9; *p; ++p) {
        if (*p < '0' || *p > '9' || number >= LINUX_PTYS) return 0;
        number = number * 10u + (unsigned int)(*p - '0');
    }
    return number < LINUX_PTYS && ptys[number].active ? &ptys[number] : 0;
}

int linux_pty_path_is_virtual(uint64_t user_path)
{
    char path[24];
    size_t i = 0;
    do {
        if (i == sizeof(path) || !memory_copy_from_user(&path[i], user_path + i, 1)) return 0;
    } while (path[i++]);
    return !__builtin_strcmp(path, "/dev/ptmx") || !__builtin_strcmp(path, "/dev/tty") || pty_at_path(path);
}

static int buffer_push(pty_ring_t *ring, uint8_t value)
{
    if (ring->size == PTY_BUFFER_SIZE) return 0;
    ring->data[(ring->head + ring->size) % PTY_BUFFER_SIZE] = value;
    ++ring->size;
    return 1;
}

static int output_push(pty_t *pty, uint8_t value)
{
    if (value == '\n' && (pty->termios.oflag & (OPOST | ONLCR)) == (OPOST | ONLCR)) {
        if (pty->output.size > PTY_BUFFER_SIZE - 2u) return 0;
        (void)buffer_push(&pty->output, '\r');
    }
    return buffer_push(&pty->output, value);
}

static uint8_t buffer_pop(pty_ring_t *ring)
{
    uint8_t value = ring->data[ring->head];
    ring->head = (uint16_t)((ring->head + 1u) % PTY_BUFFER_SIZE);
    --ring->size;
    return value;
}

/* Tamanho da primeira linha completa da entrada. */
static int input_line_length(const pty_t *pty, uint16_t *length)
{
    const pty_ring_t *ring = &pty->input;
    for (uint16_t i = 0; i < ring->size; ++i) {
        uint8_t value = ring->data[(ring->head + i) % PTY_BUFFER_SIZE];
        if (value == '\n' || value == pty->termios.cc[4]) {
            *length = value == '\n' ? (uint16_t)(i + 1u) : i;
            return 1;
        }
    }
    return 0;
}

static int64_t endpoint_allocate(uint8_t endpoint)
{
    unsigned int task = task_linux_files_group(task_current_id());
    if (task >= MAIOS_TASK_LIMIT) return -EMFILE;
    for (uint64_t fd = PTY_FD_FIRST; fd < PTY_FD_LIMIT; ++fd) {
        if (task_fd_pty[task][fd] || linux_socket_fd_valid(fd) || linux_memfd_fd_valid(fd)) continue;
        task_fd_pty[task][fd] = endpoint;
        ++*endpoint_references(endpoint);
        return (int64_t)fd;
    }
    return -EMFILE;
}

static void endpoint_release(uint8_t endpoint)
{
    pty_t *pty = endpoint_pty(endpoint);
    uint16_t *references = endpoint_references(endpoint);
    if (*references) --*references;
    if (!pty->masters) linux_tty_hangup(pty_tty(pty));
    if (!pty->masters && !pty->slaves) pty->active = 0;
    io_event_signal();
}

void linux_pty_process_fork(unsigned int parent_task, unsigned int child_task)
{
    if (parent_task >= MAIOS_TASK_LIMIT || child_task >= MAIOS_TASK_LIMIT) return;
    parent_task = task_linux_files_group(parent_task);
    child_task = task_linux_files_group(child_task);
    if (parent_task >= MAIOS_TASK_LIMIT || child_task >= MAIOS_TASK_LIMIT) return;
    for (unsigned int fd = 0; fd < PTY_FD_MAX; ++fd) {
        uint8_t endpoint = task_fd_pty[parent_task][fd];
        task_fd_pty[child_task][fd] = endpoint;
        if (endpoint) ++*endpoint_references(endpoint);
    }
}

void linux_pty_process_exit(unsigned int task, int last_group_reference)
{
    if (task >= MAIOS_TASK_LIMIT || !last_group_reference) return;
    for (unsigned int fd = 0; fd < PTY_FD_MAX; ++fd) {
        uint8_t endpoint = task_fd_pty[task][fd];
        if (!endpoint) continue;
        task_fd_pty[task][fd] = 0;
        endpoint_release(endpoint);
    }
}

int linux_pty_fd_valid(uint64_t fd) { return endpoint_for_fd(fd) != 0; }

int linux_pty_fd_name(unsigned int group, unsigned int fd, char name[16])
{
    if (group >= MAIOS_TASK_LIMIT || fd >= PTY_FD_MAX || !task_fd_pty[group][fd]) return 0;
    uint8_t endpoint = task_fd_pty[group][fd];
    unsigned int number = (endpoint - 1u) / 2u;
    if (!endpoint_slave(endpoint)) { __builtin_strcpy(name, "/dev/ptmx"); return 1; }
    __builtin_strcpy(name, "/dev/pts/");
    char *end = name + 9;
    if (number > 9) *end++ = (char)('0' + number / 10u);
    *end++ = (char)('0' + number % 10u);
    *end = 0;
    return 1;
}

int64_t linux_pty_open_path(const char *path, uint64_t flags)
{
    if (!path) return -EFAULT;
    if (!__builtin_strcmp(path, "/dev/ptmx")) {
        for (unsigned int i = 0; i < LINUX_PTYS; ++i) {
            if (ptys[i].active) continue;
            int64_t fd = endpoint_allocate(ENDPOINT(i, 0));
            if (fd < 0) return fd;
            ptys[i] = (pty_t){ .active = 1, .locked = 1, .masters = 1, .winsize = {25, 80, 0, 0},
                .termios = { .iflag = 0x500u, .oflag = 0x5u, .cflag = 0xbfu, .lflag = 0x8a3bu,
                             .cc = {3, 28, 127, 21, 4, 0, 1, 0, 17, 19, 26} } };
            return fd;
        }
        return -ENOSPC;
    }
    pty_t *pty = pty_at_path(path);
    if (pty) {
        if (pty->locked) return -EIO;
        int64_t fd = endpoint_allocate(ENDPOINT(pty - ptys, 1));
        if (fd >= 0 && !(flags & O_NOCTTY)) linux_tty_opened(pty_tty(pty));
        return fd;
    }
    if (!__builtin_strncmp(path, "/dev/pts/", 9)) return -ENOENT;
    if (!__builtin_strcmp(path, "/dev/tty")) {
        /* O console é aberto por linux_fs.c. */
        const linux_tty_t *tty = linux_tty_current();
        for (unsigned int i = 0; i < LINUX_PTYS; ++i)
            if (tty == &linux_pty_ttys[i]) return endpoint_allocate(ENDPOINT(i, 1));
        return -ENXIO;
    }
    return -38;
}

int64_t linux_pty_close(uint64_t fd)
{
    uint8_t endpoint = endpoint_for_fd(fd);
    if (!endpoint) return -EBADF;
    task_fd_pty[task_linux_files_group(task_current_id())][fd] = 0;
    endpoint_release(endpoint);
    return 0;
}

int64_t linux_pty_dup_min(uint64_t fd, uint64_t minimum)
{
    uint8_t endpoint = endpoint_for_fd(fd);
    if (!endpoint) return -EBADF;
    if (*endpoint_references(endpoint) == UINT16_MAX) return -EMFILE;
    unsigned int task = task_linux_files_group(task_current_id());
    uint64_t candidate = minimum < PTY_FD_FIRST ? PTY_FD_FIRST : minimum;
    while (candidate < PTY_FD_LIMIT &&
           (task_fd_pty[task][candidate] || linux_socket_fd_valid(candidate) ||
            linux_memfd_fd_valid(candidate))) ++candidate;
    if (candidate >= PTY_FD_LIMIT) return -EMFILE;
    task_fd_pty[task][candidate] = endpoint;
    ++*endpoint_references(endpoint);
    return (int64_t)candidate;
}

int64_t linux_pty_dup_to(uint64_t fd, uint64_t target)
{
    uint8_t endpoint = endpoint_for_fd(fd);
    if (!endpoint) return -EBADF;
    if (target >= PTY_FD_MAX || (target >= 3 && target < PTY_FD_FIRST)) return -EBADF;
    if (fd == target) return (int64_t)fd;
    if (*endpoint_references(endpoint) == UINT16_MAX) return -EMFILE;
    unsigned int task = task_linux_files_group(task_current_id());
    if (task_fd_pty[task][target]) (void)linux_pty_close(target);
    task_fd_pty[task][target] = endpoint;
    ++*endpoint_references(endpoint);
    return (int64_t)target;
}

int linux_pty_read_ready(uint64_t fd)
{
    uint8_t endpoint = endpoint_for_fd(fd);
    if (!endpoint) return 0;
    const pty_t *pty = endpoint_pty(endpoint);
    if (!endpoint_slave(endpoint)) return pty->output.size != 0 || !pty->slaves;
    if (!pty->masters) return 1;
    if (!(pty->termios.lflag & 0x2u)) return pty->input.size != 0;
    uint16_t line_length;
    return input_line_length(pty, &line_length);
}

int linux_pty_write_ready(uint64_t fd)
{
    uint8_t endpoint = endpoint_for_fd(fd);
    if (!endpoint) return 0;
    const pty_t *pty = endpoint_pty(endpoint);
    return (endpoint_slave(endpoint) ? pty->output.size : pty->input.size) < PTY_BUFFER_SIZE;
}

int64_t linux_pty_read(uint64_t fd, uint64_t buffer, uint64_t count)
{
    uint8_t endpoint = endpoint_for_fd(fd);
    if (!endpoint) return -EBADF;
    pty_t *pty = endpoint_pty(endpoint);
    int slave = endpoint_slave(endpoint);
    if (!count) return 0;
    if (!pty->active) return -EIO;
    if (slave && !pty->masters) return 0;
    int64_t allowed = slave ? linux_tty_access(pty_tty(pty), LINUX_SIGTTIN) : 0;
    if (allowed) return allowed;
    pty_ring_t *ring = !slave ? &pty->output : &pty->input;
    if (!ring->size) return !slave && !pty->slaves ? 0 : -EAGAIN;
    uint16_t amount = ring->size;
    if (amount > count) amount = (uint16_t)count;
    if (slave && (pty->termios.lflag & 0x2u)) {
        uint16_t line_length;
        if (!input_line_length(pty, &line_length)) return -EAGAIN;
        if (!line_length && ring->size &&
            ring->data[ring->head] == pty->termios.cc[4]) {
            (void)buffer_pop(ring);
            return 0;
        }
        if (amount > line_length) amount = line_length;
    }
    uint8_t chunk[256];
    uint16_t done = 0;
    while (done < amount) {
        uint16_t size = (uint16_t)(amount - done);
        if (size > sizeof(chunk)) size = sizeof(chunk);
        for (uint16_t i = 0; i < size; ++i) chunk[i] = buffer_pop(ring);
        if (!memory_copy_to_user(buffer + done, chunk, size))
            return done ? (int64_t)done : -EFAULT;
        done = (uint16_t)(done + size);
    }
    return done;
}

/* Ctrl+C, Ctrl+\\ e Ctrl+Z (cc[VINTR], cc[VQUIT], cc[VSUSP]) com ISIG ligado. */
static int terminal_signal(pty_t *pty, uint8_t value)
{
    if (!(pty->termios.lflag & ISIG) || !value) return 0;
    uint32_t number = value == pty->termios.cc[0] ? LINUX_SIGINT :
                      value == pty->termios.cc[1] ? LINUX_SIGQUIT :
                      value == pty->termios.cc[10] ? LINUX_SIGTSTP : 0;
    if (!number) return 0;
    if (!(pty->termios.lflag & NOFLSH)) pty->input = (pty_ring_t){0};
    if (pty->termios.lflag & ECHO) {
        (void)output_push(pty, '^');
        (void)output_push(pty, (uint8_t)(value + '@'));
    }
    const linux_siginfo_t info = { .code = 0x80 }; /* SI_KERNEL */
    (void)linux_job_signal(pty_tty(pty)->foreground, number, &info);
    return 1;
}

int64_t linux_pty_write(uint64_t fd, uint64_t buffer, uint64_t count)
{
    uint8_t endpoint = endpoint_for_fd(fd);
    if (!endpoint) return -EBADF;
    pty_t *pty = endpoint_pty(endpoint);
    int slave = endpoint_slave(endpoint);
    if (!count) return 0;
    if (!pty->active) return -EIO;
    if (!slave && !pty->slaves) return -EIO;
    if (slave && !pty->masters) return -EIO;
    if (slave && (pty->termios.lflag & TOSTOP)) {
        int64_t allowed = linux_tty_access(pty_tty(pty), LINUX_SIGTTOU);
        if (allowed) return allowed;
    }
    pty_ring_t *ring = !slave ? &pty->input : &pty->output;
    uint64_t done = 0;
    while (done < count && ring->size < PTY_BUFFER_SIZE) {
        uint8_t value;
        if (!memory_copy_from_user(&value, buffer + done, 1)) return done ? (int64_t)done : -EFAULT;
        if (!slave) {
            if ((pty->termios.iflag & 0x100u) && value == '\r') value = '\n';
            if (terminal_signal(pty, value)) { ++done; continue; }
            if (!buffer_push(ring, value)) break;
            if ((pty->termios.lflag & 0x8u) && value != pty->termios.cc[4])
                (void)output_push(pty, value);
        } else if (!output_push(pty, value)) break;
        ++done;
    }
    return done ? (int64_t)done : -EAGAIN;
}

int64_t linux_pty_ioctl(uint64_t fd, uint64_t request, uint64_t argument)
{
    uint8_t endpoint = endpoint_for_fd(fd);
    if (!endpoint) return -EBADF;
    pty_t *pty = endpoint_pty(endpoint);
    int slave = endpoint_slave(endpoint);
    if (request == 0x80045430u) { /* TIOCGPTN */
        uint32_t number = (uint32_t)(pty - ptys);
        return memory_copy_to_user(argument, &number, sizeof(number)) ? 0 : -EFAULT;
    }
    if (request == 0x40045431u) { /* TIOCSPTLCK */
        int32_t locked;
        if (!memory_copy_from_user(&locked, argument, sizeof(locked))) return -EFAULT;
        if (slave) return -EINVAL;
        pty->locked = locked != 0;
        return 0;
    }
    int64_t job = linux_tty_job_ioctl(pty_tty(pty), !slave, request, argument);
    if (job <= 0) return job;
    if (request == 0x5401u || request == 0x802c542au) { /* TCGETS / TCGETS2 */
        if (request == 0x5401u)
            return memory_copy_to_user(argument, &pty->termios, sizeof(pty->termios)) ? 0 : -EFAULT;
        uint8_t state[44] = {0};
        for (size_t i = 0; i < sizeof(pty->termios); ++i) state[i] = ((uint8_t *)&pty->termios)[i];
        uint32_t speed = 15;
        for (size_t i = 0; i < 4; ++i) { state[36 + i] = ((uint8_t *)&speed)[i]; state[40 + i] = ((uint8_t *)&speed)[i]; }
        return memory_copy_to_user(argument, state, sizeof(state)) ? 0 : -EFAULT;
    }
    if (request == 0x5402u || request == 0x5403u || request == 0x5404u ||
        request == 0x402c542bu || request == 0x402c542cu || request == 0x402c542du) {
        int64_t allowed = slave ? linux_tty_access(pty_tty(pty), LINUX_SIGTTOU) : 0;
        if (allowed) return allowed;
        if (request == 0x5402u || request == 0x5403u || request == 0x5404u)
            return memory_copy_from_user(&pty->termios, argument, sizeof(pty->termios)) ? 0 : -EFAULT;
        uint8_t state[44];
        if (!memory_copy_from_user(state, argument, sizeof(state))) return -EFAULT;
        for (size_t i = 0; i < sizeof(pty->termios); ++i) ((uint8_t *)&pty->termios)[i] = state[i];
        return 0;
    }
    if (request == 0x5413u) /* TIOCGWINSZ */
        return memory_copy_to_user(argument, &pty->winsize, sizeof(pty->winsize)) ? 0 : -EFAULT;
    if (request == 0x5414u) /* TIOCSWINSZ */
    {
        pty_winsize_t size;
        if (!memory_copy_from_user(&size, argument, sizeof(size))) return -EFAULT;
        int changed = size.rows != pty->winsize.rows || size.columns != pty->winsize.columns;
        pty->winsize = size;
        const linux_siginfo_t info = { .code = 0x80 }; /* SI_KERNEL */
        if (changed) (void)linux_job_signal(pty_tty(pty)->foreground, LINUX_SIGWINCH, &info);
        return 0;
    }
    if (request == 0x541bu) { /* FIONREAD */
        uint32_t amount = 0;
        if (!slave) amount = pty->output.size;
        else if (!(pty->termios.lflag & 0x2u)) amount = pty->input.size;
        else { uint16_t line_length = 0; (void)input_line_length(pty, &line_length); amount = line_length; }
        return memory_copy_to_user(argument, &amount, sizeof(amount)) ? 0 : -EFAULT;
    }
    return -ENOTTY;
}

int64_t linux_pty_fstat(uint64_t fd, uint64_t user_stat)
{
    uint8_t endpoint = endpoint_for_fd(fd);
    if (!endpoint) return -EBADF;
    pty_stat_t stat = {0};
    stat.st_dev = 1;
    int slave = endpoint_slave(endpoint);
    stat.st_ino = 0xff00u + endpoint;
    stat.st_nlink = 1;
    stat.st_mode = 0020620u;
    stat.st_rdev = !slave ? 0x502u : linux_tty_device(pty_tty(endpoint_pty(endpoint)));
    stat.st_blksize = 4096;
    return memory_copy_to_user(user_stat, &stat, sizeof(stat)) ? 0 : -EFAULT;
}
