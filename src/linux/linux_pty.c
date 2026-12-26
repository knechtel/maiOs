#include <stddef.h>
#include <stdint.h>
#include "linux_pty.h"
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
#define EBUSY 16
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
#define NOFLSH 0x80u

enum { PTY_NONE, PTY_MASTER, PTY_SLAVE };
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

static uint8_t task_fd_pty[MAIOS_TASK_LIMIT][PTY_FD_MAX];
static uint16_t pty_references[3];
static pty_ring_t master_to_slave, slave_to_master;
static pty_termios_t termios_state;
static pty_winsize_t winsize_state = {25, 80, 0, 0};
static uint8_t pty_active, pty_locked = 1;

static uint8_t endpoint_for_fd(uint64_t fd)
{
    unsigned int task = task_linux_files_group(task_current_id());
    if (task >= MAIOS_TASK_LIMIT || fd >= PTY_FD_MAX) return PTY_NONE;
    return task_fd_pty[task][fd];
}

int linux_pty_path_is_virtual(uint64_t user_path)
{
    static const char *paths[] = {"/dev/ptmx", "/dev/pts/0", "/dev/tty"};
    for (size_t path_index = 0; path_index < sizeof(paths) / sizeof(paths[0]); ++path_index) {
        size_t i = 0;
        for (; paths[path_index][i]; ++i) {
            char value;
            if (!memory_copy_from_user(&value, user_path + i, 1) || value != paths[path_index][i])
                break;
        }
        if (paths[path_index][i]) continue;
        char end;
        if (memory_copy_from_user(&end, user_path + i, 1) && !end) return 1;
    }
    return 0;
}

static int buffer_push(pty_ring_t *ring, uint8_t value)
{
    if (ring->size == PTY_BUFFER_SIZE) return 0;
    ring->data[(ring->head + ring->size) % PTY_BUFFER_SIZE] = value;
    ++ring->size;
    return 1;
}

static int output_push(uint8_t value)
{
    if (value == '\n' && (termios_state.oflag & (OPOST | ONLCR)) == (OPOST | ONLCR)) {
        if (slave_to_master.size > PTY_BUFFER_SIZE - 2u) return 0;
        (void)buffer_push(&slave_to_master, '\r');
    }
    return buffer_push(&slave_to_master, value);
}

static uint8_t buffer_pop(pty_ring_t *ring)
{
    uint8_t value = ring->data[ring->head];
    ring->head = (uint16_t)((ring->head + 1u) % PTY_BUFFER_SIZE);
    --ring->size;
    return value;
}

static int buffer_line_length(const pty_ring_t *ring, uint16_t *length)
{
    for (uint16_t i = 0; i < ring->size; ++i) {
        uint8_t value = ring->data[(ring->head + i) % PTY_BUFFER_SIZE];
        if (value == '\n' || value == termios_state.cc[4]) {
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
        ++pty_references[endpoint];
        return (int64_t)fd;
    }
    return -EMFILE;
}

void linux_pty_process_reset(void)
{
    for (unsigned int task = 0; task < MAIOS_TASK_LIMIT; ++task)
        for (unsigned int fd = 0; fd < PTY_FD_MAX; ++fd)
            task_fd_pty[task][fd] = PTY_NONE;
    pty_references[PTY_MASTER] = pty_references[PTY_SLAVE] = 0;
    master_to_slave = (pty_ring_t){0};
    slave_to_master = (pty_ring_t){0};
    termios_state = (pty_termios_t){
        .iflag = 0x500u, .oflag = 0x5u, .cflag = 0xbfu, .lflag = 0x8a3bu,
        .cc = {3, 28, 127, 21, 4, 0, 1, 0, 17, 19, 26}
    };
    winsize_state = (pty_winsize_t){25, 80, 0, 0};
    pty_active = 0;
    pty_locked = 1;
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
        if (endpoint) ++pty_references[endpoint];
    }
}

void linux_pty_process_exit(unsigned int task, int last_group_reference)
{
    if (task >= MAIOS_TASK_LIMIT || !last_group_reference) return;
    for (unsigned int fd = 0; fd < PTY_FD_MAX; ++fd) {
        uint8_t endpoint = task_fd_pty[task][fd];
        if (!endpoint) continue;
        task_fd_pty[task][fd] = PTY_NONE;
        if (pty_references[endpoint]) --pty_references[endpoint];
    }
    if (!pty_references[PTY_MASTER] && !pty_references[PTY_SLAVE]) {
        pty_active = 0;
        pty_locked = 1;
        master_to_slave = (pty_ring_t){0};
        slave_to_master = (pty_ring_t){0};
    }
}

int linux_pty_fd_valid(uint64_t fd) { return endpoint_for_fd(fd) != PTY_NONE; }

int64_t linux_pty_open_path(const char *path, uint64_t flags)
{
    (void)flags;
    if (!path) return -EFAULT;
    if (!__builtin_strcmp(path, "/dev/ptmx")) {
        if (pty_active) return -EBUSY;
        pty_active = 1;
        master_to_slave = (pty_ring_t){0};
        slave_to_master = (pty_ring_t){0};
        termios_state = (pty_termios_t){
            .iflag = 0x500u, .oflag = 0x5u, .cflag = 0xbfu, .lflag = 0x8a3bu,
            .cc = {3, 28, 127, 21, 4, 0, 1, 0, 17, 19, 26}
        };
        pty_locked = 1;
        int64_t fd = endpoint_allocate(PTY_MASTER);
        if (fd < 0) pty_active = 0;
        return fd;
    }
    if (!__builtin_strcmp(path, "/dev/pts/0")) {
        if (!pty_active) return -ENOENT;
        if (pty_locked) return -EIO;
        return endpoint_allocate(PTY_SLAVE);
    }
    if (!__builtin_strcmp(path, "/dev/tty")) {
        unsigned int task = task_linux_files_group(task_current_id());
        if (task >= MAIOS_TASK_LIMIT) return -ENOENT;
        for (uint64_t fd = 0; fd < PTY_FD_MAX; ++fd)
            if (task_fd_pty[task][fd] == PTY_SLAVE)
                return endpoint_allocate(PTY_SLAVE);
        return -ENOENT;
    }
    return -38;
}

int64_t linux_pty_close(uint64_t fd)
{
    uint8_t endpoint = endpoint_for_fd(fd);
    if (!endpoint) return -EBADF;
    unsigned int task = task_linux_files_group(task_current_id());
    task_fd_pty[task][fd] = PTY_NONE;
    if (pty_references[endpoint]) --pty_references[endpoint];
    if (!pty_references[PTY_MASTER] && !pty_references[PTY_SLAVE]) {
        pty_active = 0;
        pty_locked = 1;
        master_to_slave = (pty_ring_t){0};
        slave_to_master = (pty_ring_t){0};
    }
    return 0;
}

int64_t linux_pty_dup_min(uint64_t fd, uint64_t minimum)
{
    uint8_t endpoint = endpoint_for_fd(fd);
    if (!endpoint) return -EBADF;
    if (pty_references[endpoint] == UINT16_MAX) return -EMFILE;
    unsigned int task = task_linux_files_group(task_current_id());
    uint64_t candidate = minimum < PTY_FD_FIRST ? PTY_FD_FIRST : minimum;
    while (candidate < PTY_FD_LIMIT &&
           (task_fd_pty[task][candidate] || linux_socket_fd_valid(candidate) ||
            linux_memfd_fd_valid(candidate))) ++candidate;
    if (candidate >= PTY_FD_LIMIT) return -EMFILE;
    task_fd_pty[task][candidate] = endpoint;
    ++pty_references[endpoint];
    return (int64_t)candidate;
}

int64_t linux_pty_dup_to(uint64_t fd, uint64_t target)
{
    uint8_t endpoint = endpoint_for_fd(fd);
    if (!endpoint) return -EBADF;
    if (target >= PTY_FD_MAX || (target >= 3 && target < PTY_FD_FIRST)) return -EBADF;
    if (fd == target) return (int64_t)fd;
    if (pty_references[endpoint] == UINT16_MAX) return -EMFILE;
    unsigned int task = task_linux_files_group(task_current_id());
    if (task_fd_pty[task][target]) (void)linux_pty_close(target);
    task_fd_pty[task][target] = endpoint;
    ++pty_references[endpoint];
    return (int64_t)target;
}

int linux_pty_read_ready(uint64_t fd)
{
    uint8_t endpoint = endpoint_for_fd(fd);
    if (endpoint == PTY_MASTER) return slave_to_master.size != 0 || !pty_references[PTY_SLAVE];
    if (endpoint == PTY_SLAVE) {
        if (!pty_references[PTY_MASTER]) return 1;
        if (!(termios_state.lflag & 0x2u)) return master_to_slave.size != 0;
        uint16_t line_length;
        return buffer_line_length(&master_to_slave, &line_length);
    }
    return 0;
}

int linux_pty_write_ready(uint64_t fd)
{
    uint8_t endpoint = endpoint_for_fd(fd);
    if (endpoint == PTY_MASTER) return master_to_slave.size < PTY_BUFFER_SIZE;
    if (endpoint == PTY_SLAVE) return slave_to_master.size < PTY_BUFFER_SIZE;
    return 0;
}

int64_t linux_pty_read(uint64_t fd, uint64_t buffer, uint64_t count)
{
    uint8_t endpoint = endpoint_for_fd(fd);
    if (!endpoint) return -EBADF;
    if (!count) return 0;
    if (!pty_active) return -EIO;
    if (endpoint == PTY_SLAVE && !pty_references[PTY_MASTER]) return 0;
    pty_ring_t *ring = endpoint == PTY_MASTER ? &slave_to_master : &master_to_slave;
    if (!ring->size) return endpoint == PTY_MASTER && !pty_references[PTY_SLAVE] ? 0 : -EAGAIN;
    uint16_t amount = ring->size;
    if (amount > count) amount = (uint16_t)count;
    if (endpoint == PTY_SLAVE && (termios_state.lflag & 0x2u)) {
        uint16_t line_length;
        if (!buffer_line_length(ring, &line_length)) return -EAGAIN;
        if (!line_length && ring->size &&
            ring->data[ring->head] == termios_state.cc[4]) {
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

/* Processos do terminal: têm a ponta escrava aberta e não a mestre (que é do
 * servidor, como o dropbear). Sem sessões nem grupos, todos estão em
 * primeiro plano. */
static void signal_foreground(uint32_t number)
{
    static uint8_t seen[MAIOS_TASK_LIMIT];
    const linux_siginfo_t info = { .code = 0x80 }; /* SI_KERNEL */
    for (unsigned int i = 0; i < MAIOS_TASK_LIMIT; ++i) seen[i] = 0;
    for (unsigned int task = 0; task < MAIOS_TASK_LIMIT; ++task) {
        uint32_t pid = linux_task_pid(task);
        unsigned int group = task_linux_files_group(task);
        if (!pid || seen[pid - 1u] || group >= MAIOS_TASK_LIMIT) continue;
        int master = 0, slave = 0;
        for (unsigned int fd = 0; fd < PTY_FD_MAX; ++fd) {
            master |= task_fd_pty[group][fd] == PTY_MASTER;
            slave |= task_fd_pty[group][fd] == PTY_SLAVE;
        }
        if (!slave || master) continue;
        seen[pid - 1u] = 1;
        (void)linux_signal_send_process(pid, number, &info);
    }
}

/* Ctrl+C, Ctrl+\\ e Ctrl+Z (cc[VINTR], cc[VQUIT], cc[VSUSP]) com ISIG ligado. */
static int terminal_signal(uint8_t value)
{
    if (!(termios_state.lflag & ISIG) || !value) return 0;
    uint32_t number = value == termios_state.cc[0] ? LINUX_SIGINT :
                      value == termios_state.cc[1] ? LINUX_SIGQUIT :
                      value == termios_state.cc[10] ? LINUX_SIGTSTP : 0;
    if (!number) return 0;
    if (!(termios_state.lflag & NOFLSH)) master_to_slave = (pty_ring_t){0};
    if (termios_state.lflag & ECHO) {
        (void)output_push('^');
        (void)output_push((uint8_t)(value + '@'));
    }
    signal_foreground(number);
    return 1;
}

int64_t linux_pty_write(uint64_t fd, uint64_t buffer, uint64_t count)
{
    uint8_t endpoint = endpoint_for_fd(fd);
    if (!endpoint) return -EBADF;
    if (!count) return 0;
    if (!pty_active) return -EIO;
    if (endpoint == PTY_MASTER && !pty_references[PTY_SLAVE]) return -EIO;
    if (endpoint == PTY_SLAVE && !pty_references[PTY_MASTER]) return -EIO;
    pty_ring_t *ring = endpoint == PTY_MASTER ? &master_to_slave : &slave_to_master;
    uint64_t done = 0;
    while (done < count && ring->size < PTY_BUFFER_SIZE) {
        uint8_t value;
        if (!memory_copy_from_user(&value, buffer + done, 1)) return done ? (int64_t)done : -EFAULT;
        if (endpoint == PTY_MASTER) {
            if ((termios_state.iflag & 0x100u) && value == '\r') value = '\n';
            if (terminal_signal(value)) { ++done; continue; }
            if (!buffer_push(ring, value)) break;
            if ((termios_state.lflag & 0x8u) && value != termios_state.cc[4])
                (void)output_push(value);
        } else if (!output_push(value)) break;
        ++done;
    }
    return done ? (int64_t)done : -EAGAIN;
}

int64_t linux_pty_ioctl(uint64_t fd, uint64_t request, uint64_t argument)
{
    uint8_t endpoint = endpoint_for_fd(fd);
    if (!endpoint) return -EBADF;
    if (request == 0x80045430u) { /* TIOCGPTN */
        uint32_t number = 0;
        return memory_copy_to_user(argument, &number, sizeof(number)) ? 0 : -EFAULT;
    }
    if (request == 0x40045431u) { /* TIOCSPTLCK */
        int32_t locked;
        if (!memory_copy_from_user(&locked, argument, sizeof(locked))) return -EFAULT;
        if (endpoint != PTY_MASTER) return -EINVAL;
        pty_locked = locked != 0;
        return 0;
    }
    if (request == 0x540eu) return 0; /* TIOCSCTTY */
    if (request == 0x5401u || request == 0x802c542au) { /* TCGETS / TCGETS2 */
        if (request == 0x5401u)
            return memory_copy_to_user(argument, &termios_state, sizeof(termios_state)) ? 0 : -EFAULT;
        uint8_t state[44] = {0};
        for (size_t i = 0; i < sizeof(termios_state); ++i) state[i] = ((uint8_t *)&termios_state)[i];
        uint32_t speed = 15;
        for (size_t i = 0; i < 4; ++i) { state[36 + i] = ((uint8_t *)&speed)[i]; state[40 + i] = ((uint8_t *)&speed)[i]; }
        return memory_copy_to_user(argument, state, sizeof(state)) ? 0 : -EFAULT;
    }
    if (request == 0x5402u || request == 0x5403u || request == 0x5404u ||
        request == 0x402c542bu || request == 0x402c542cu || request == 0x402c542du) {
        if (request == 0x5402u || request == 0x5403u || request == 0x5404u)
            return memory_copy_from_user(&termios_state, argument, sizeof(termios_state)) ? 0 : -EFAULT;
        uint8_t state[44];
        if (!memory_copy_from_user(state, argument, sizeof(state))) return -EFAULT;
        for (size_t i = 0; i < sizeof(termios_state); ++i) ((uint8_t *)&termios_state)[i] = state[i];
        return 0;
    }
    if (request == 0x5413u) /* TIOCGWINSZ */
        return memory_copy_to_user(argument, &winsize_state, sizeof(winsize_state)) ? 0 : -EFAULT;
    if (request == 0x5414u) /* TIOCSWINSZ */
        return memory_copy_from_user(&winsize_state, argument, sizeof(winsize_state)) ? 0 : -EFAULT;
    if (request == 0x540fu || request == 0x5429u) { /* TIOCGPGRP / TIOCGSID */
        int32_t id = 1;
        return memory_copy_to_user(argument, &id, sizeof(id)) ? 0 : -EFAULT;
    }
    if (request == 0x5410u) { /* TIOCSPGRP */
        int32_t id;
        if (!memory_copy_from_user(&id, argument, sizeof(id))) return -EFAULT;
        return id == 1 ? 0 : -EINVAL;
    }
    if (request == 0x541bu) { /* FIONREAD */
        uint32_t amount = 0;
        if (endpoint == PTY_MASTER) amount = slave_to_master.size;
        else if (!(termios_state.lflag & 0x2u)) amount = master_to_slave.size;
        else { uint16_t line_length = 0; (void)buffer_line_length(&master_to_slave, &line_length); amount = line_length; }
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
    stat.st_ino = endpoint == PTY_MASTER ? 0x100u : 0x101u;
    stat.st_nlink = 1;
    stat.st_mode = 0020620u;
    stat.st_rdev = endpoint == PTY_MASTER ? 0x880u : 0x881u;
    stat.st_blksize = 4096;
    return memory_copy_to_user(user_stat, &stat, sizeof(stat)) ? 0 : -EFAULT;
}
