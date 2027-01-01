#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "linux_socket.h"
#include "linux_signal.h"
#include "linux_memfd.h"
#include "memory.h"
#include "net.h"
#include "netsock.h"
#include "linux_compat.h"
#include "scheduler.h"

#define SOCKET_FD_FIRST 64u
#define SOCKET_FD_LOW_END 128u
/* Descriptors between these ranges are allocated by other Linux subsystems. */
#define SOCKET_FD_HIGH_FIRST 520u
#define SOCKET_FD_LIMIT 1024u
#define SOCKET_COUNT 240u
/* Como os pipes do Linux: o bash escreve here-documents de até 64 KiB num
 * pipe antes de iniciar quem os lê. */
#define LOCAL_SOCKET_BUFFER_SIZE 65536u
#define LOCAL_PATH_MAX 108u
#define LOCAL_PENDING_MAX 8u
#define LINUX_IOV_MAX 1024u
#define LINUX_SCM_MAX_FD 253u
#define LOCAL_CONTROL_SEND_SIZE (LINUX_SCM_MAX_FD * 24u)
#define LOCAL_CONTROL_RECV_SIZE ((16u + LINUX_SCM_MAX_FD * 4u + 7u) & ~7u)
#define AF_UNIX 1
#define AF_INET 2
#define AF_NETLINK 16
#define SOCK_RAW 3
#define SOCK_STREAM 1
#define SOCK_DGRAM 2
#define SOCK_SEQPACKET 5
#define IPPROTO_UDP 17
#define EINPROGRESS 115
#define EALREADY 114
#define ENOTCONN 107
#define EADDRNOTAVAIL 99
#define MSG_PEEK 0x2u
#define MSG_DONTWAIT 0x40u
#define IPPROTO_TCP 6
#define EACCES 13
#define EADDRINUSE 98
#define ECONNREFUSED 111
#define EAFNOSUPPORT 97
#define EAGAIN 11
#define EBADF 9
#define EISCONN 106
#define EFAULT 14
#define EPIPE 32
#define EINTR 4
#define EINVAL 22
#define EMFILE 24
#define ENOTSOCK 88
#define EOPNOTSUPP 95
#define ENOPROTOOPT 92
#define EPROTONOSUPPORT 93
#define ECONNRESET 104
#define ETIMEDOUT 110
#define ESHUTDOWN 108

extern void maios_debug_write(const char *text, size_t length);
static unsigned int socket_eagain_trace_count;
static unsigned int socket_path_trace_count;
static unsigned int socket_listener_trace_count;
static unsigned int socket_data_trace_count;

static void trace_local_data(const char *action, uint64_t fd, uint64_t count,
                             const uint8_t *preview)
{
    if (socket_data_trace_count >= 20) return;
    size_t length = 0;
    while (action[length]) ++length;
    maios_debug_write("maiOS Linux socket: ", 20);
    maios_debug_write(action, length);
    maios_debug_write(" fd=0x", 6);
    static const char digits[] = "0123456789abcdef";
    char value[16];
    for (unsigned int i = 0; i < 16; ++i)
        value[15u - i] = digits[(fd >> (i * 4u)) & 0xfu];
    maios_debug_write(value, sizeof(value));
    maios_debug_write(" bytes=0x", 9);
    for (unsigned int i = 0; i < 16; ++i)
        value[15u - i] = digits[(count >> (i * 4u)) & 0xfu];
    maios_debug_write(value, sizeof(value));
    if (preview) {
        maios_debug_write(" data=", 6);
        unsigned int preview_length = count < 12 ? (unsigned int)count : 12;
        for (unsigned int i = 0; i < preview_length; ++i) {
            char byte[2] = { digits[preview[i] >> 4], digits[preview[i] & 0xfu] };
            maios_debug_write(byte, sizeof(byte));
        }
    }
    maios_debug_write("\n", 1);
    ++socket_data_trace_count;
}

static void trace_local_path(const char *action, const char *path)
{
    if (socket_path_trace_count >= 24) return;
    size_t action_length = 0, path_length = 0;
    while (action[action_length]) ++action_length;
    while (path[path_length]) ++path_length;
    maios_debug_write("maiOS Linux socket: ", 20);
    maios_debug_write(action, action_length);
    maios_debug_write(" ", 1);
    maios_debug_write(path, path_length);
    maios_debug_write("\n", 1);
    ++socket_path_trace_count;
}

static void trace_local_eagain(const char *where)
{
    if (socket_eagain_trace_count >= 16) return;
    size_t length = 0;
    while (where[length]) ++length;
    maios_debug_write("maiOS Linux socket: ", 20);
    maios_debug_write(where, length);
    maios_debug_write(" returned EAGAIN\n", 17);
    ++socket_eagain_trace_count;
}

/* Só o servidor SSH embutido ainda escuta pela pilha TCP antiga (net.c). */
extern int maios_ssh_server_context(void);

enum { SOCKET_FREE, SOCKET_CREATED, SOCKET_BOUND, SOCKET_LISTENING, SOCKET_CONNECTED };

typedef struct {
    uint16_t port;
    uint16_t peer_port;
    uint32_t peer_address;
    uint8_t state, is_server, is_local, is_pipe, is_netlink, type, local_peer, peer_closed, nonblock;
    uint32_t local_head, local_size;
    char local_path[LOCAL_PATH_MAX];
    uint8_t local_pending[LOCAL_PENDING_MAX], local_pending_head, local_pending_count;
    uint64_t ancillary_fds[LINUX_SCM_MAX_FD];
    uint8_t ancillary_head, ancillary_count;
    /* netsock endpoint handle plus one (0: none) for AF_INET client sockets. */
    uint8_t net_tcp, net_udp;
    uint8_t object; /* FIFO, timerfd, signalfd ou inotify (linux_object.h); 0: nenhum */
} linux_socket_t;

static linux_socket_t sockets[SOCKET_COUNT];
static uint8_t local_buffers[SOCKET_COUNT][LOCAL_SOCKET_BUFFER_SIZE];

static uint8_t *local_buffer(const linux_socket_t *socket) { return local_buffers[socket - sockets]; }
/* Descriptor value -> resource index plus one, private to each process task. */
static uint8_t task_fd_socket[MAIOS_TASK_LIMIT][SOCKET_FD_LIMIT];
static uint8_t task_fd_cloexec[MAIOS_TASK_LIMIT][SOCKET_FD_LIMIT];
static uint16_t socket_references[SOCKET_COUNT];
static int active_socket = -1;
static int listening_socket = -1;

static const uint64_t socket_right_flag = 1ull << 63;
static int socket_release_transport(unsigned int index);

static void release_right(uint64_t right)
{
    if (!(right & socket_right_flag)) {
        linux_memfd_release_right(right);
        return;
    }
    unsigned int index = (unsigned int)(right & ~socket_right_flag);
    if (socket_references[index] && --socket_references[index] == 0)
        (void)socket_release_transport(index);
}

static void socket_release_rights(linux_socket_t *socket)
{
    while (socket->ancillary_count) {
        uint64_t fd = socket->ancillary_fds[socket->ancillary_head];
        socket->ancillary_head = (socket->ancillary_head + 1u) % LINUX_SCM_MAX_FD;
        --socket->ancillary_count;
        release_right(fd);
    }
}

static int socket_release_transport(unsigned int index)
{
    linux_socket_t *socket = &sockets[index];
    int result = 1;
    if (socket->is_local) {
        if (socket->local_peer < SOCKET_COUNT) {
            linux_socket_t *peer = &sockets[socket->local_peer];
            if (peer->state != SOCKET_FREE && peer->local_peer == index) {
                peer->peer_closed = 1;
                peer->local_peer = UINT8_MAX;
                io_event_signal();
            }
        }
    } else if (socket->net_tcp) {
        netsock_tcp_close(socket->net_tcp - 1);
    } else if (socket->net_udp) {
        netsock_udp_close(socket->net_udp - 1);
    } else if (socket->state == SOCKET_CONNECTED && active_socket == (int)index) {
        result = net_tcp_close();
        active_socket = -1;
    }
    if (socket->state == SOCKET_LISTENING && listening_socket == (int)index) {
        net_tcp_server_end();
        listening_socket = -1;
    }
    socket_release_rights(socket);
    if (socket->object) linux_object_release(socket->object);
    *socket = (linux_socket_t){0};
    return result;
}

static linux_socket_t *socket_get(uint64_t fd)
{
    if (fd >= SOCKET_FD_LIMIT) return 0;
    unsigned int task = task_linux_files_group(task_current_id());
    if (task >= MAIOS_TASK_LIMIT || !task_fd_socket[task][fd]) return 0;
    unsigned int index = (unsigned int)task_fd_socket[task][fd] - 1u;
    linux_socket_t *socket = &sockets[index];
    return socket->state != SOCKET_FREE ? socket : 0;
}

static int socket_index(uint64_t fd)
{
    if (fd >= SOCKET_FD_LIMIT) return -1;
    unsigned int task = task_linux_files_group(task_current_id());
    if (task >= MAIOS_TASK_LIMIT || !task_fd_socket[task][fd]) return -1;
    return (int)task_fd_socket[task][fd] - 1;
}

static unsigned int socket_free_fd(unsigned int task, uint64_t minimum)
{
    for (uint64_t fd = minimum < SOCKET_FD_FIRST ? SOCKET_FD_FIRST : minimum;
         fd < SOCKET_FD_LIMIT; ++fd) {
        if (fd >= SOCKET_FD_LOW_END && fd < SOCKET_FD_HIGH_FIRST)
            fd = SOCKET_FD_HIGH_FIRST;
        if (!task_fd_socket[task][fd] && !linux_memfd_fd_valid(fd))
            return (unsigned int)fd;
    }
    return SOCKET_FD_LIMIT;
}

static int socket_allocate(void)
{
    static unsigned int fd_reported, object_reported;
    unsigned int task = task_linux_files_group(task_current_id());
    if (task >= MAIOS_TASK_LIMIT) return -1;
    for (unsigned int i = 0; i < SOCKET_COUNT; ++i) {
        if (sockets[i].state == SOCKET_FREE) {
            unsigned int fd = socket_free_fd(task, SOCKET_FD_FIRST);
            if (fd == SOCKET_FD_LIMIT) {
                linux_report_limit("descritores de socket do processo", &fd_reported);
                return -1;
            }
            sockets[i] = (linux_socket_t){0};
            sockets[i].state = SOCKET_CREATED;
            sockets[i].type = SOCK_STREAM;
            sockets[i].local_peer = UINT8_MAX;
            task_fd_socket[task][fd] = (uint8_t)(i + 1);
            task_fd_cloexec[task][fd] = 0;
            socket_references[i] = 1;
            return (int)fd;
        }
    }
    linux_report_limit("sockets no sistema (SOCKET_COUNT)", &object_reported);
    return -1;
}

/* Lê um sockaddr_in; em bind a porta pode ser 0. */
static int sockaddr_in_read(uint64_t address, uint64_t length, uint16_t *port, uint32_t *ip)
{
    uint8_t data[16];
    if (length < sizeof(data) || !memory_copy_from_user(data, address, sizeof(data))) return 0;
    if (((uint16_t)data[0] | ((uint16_t)data[1] << 8)) != AF_INET) return 0;
    *port = (uint16_t)((uint16_t)data[2] << 8 | data[3]);
    *ip = (uint32_t)data[4] << 24 | (uint32_t)data[5] << 16 |
          (uint32_t)data[6] << 8 | data[7];
    return 1;
}

static int sockaddr_read(uint64_t address, uint64_t length, uint16_t *port, uint32_t *ip)
{
    return sockaddr_in_read(address, length, port, ip) && *port != 0;
}

static int sockaddr_un_read(uint64_t address, uint64_t length,
                            char path[LOCAL_PATH_MAX])
{
    uint8_t data[2 + LOCAL_PATH_MAX] = {0};
    if (length < 3 || length > sizeof(data) ||
        !memory_copy_from_user(data, address, (size_t)length)) return -EFAULT;
    if (((uint16_t)data[0] | ((uint16_t)data[1] << 8)) != AF_UNIX || data[2] == 0)
        return -EINVAL;
    size_t n = 0;
    while (n < LOCAL_PATH_MAX && data[2 + n]) ++n;
    if (!n || n == LOCAL_PATH_MAX) return -EINVAL;
    for (size_t i = 0; i < n; ++i) path[i] = (char)data[2 + i];
    path[n] = 0;
    return 0;
}

static int local_allocate_peer(unsigned int peer_index, uint8_t type)
{
    for (unsigned int i = 0; i < SOCKET_COUNT; ++i) {
        if (sockets[i].state != SOCKET_FREE) continue;
        sockets[i] = (linux_socket_t){
            .state = SOCKET_CONNECTED, .is_local = 1, .type = type,
            .local_peer = (uint8_t)peer_index
        };
        socket_references[i] = 0;
        return (int)i;
    }
    return -1;
}

static int local_accept_fd(unsigned int socket_index_value)
{
    unsigned int task = task_linux_files_group(task_current_id());
    if (task >= MAIOS_TASK_LIMIT || socket_index_value >= SOCKET_COUNT) return -EMFILE;
    unsigned int fd = socket_free_fd(task, SOCKET_FD_FIRST);
    if (fd == SOCKET_FD_LIMIT) return -EMFILE;
    task_fd_socket[task][fd] = (uint8_t)(socket_index_value + 1u);
    task_fd_cloexec[task][fd] = 0;
    if (socket_references[socket_index_value] != UINT16_MAX)
        ++socket_references[socket_index_value];
    return (int)fd;
}

static int sockaddr_write(uint64_t address, uint64_t length_pointer,
                          uint16_t port, uint32_t ip)
{
    uint32_t length;
    uint8_t data[16] = {0};
    if (!address || !length_pointer || !memory_copy_from_user(&length, length_pointer, sizeof(length)))
        return -EFAULT;
    if (length < sizeof(data)) return -EINVAL;
    data[0] = AF_INET;
    data[2] = (uint8_t)(port >> 8); data[3] = (uint8_t)port;
    data[4] = (uint8_t)(ip >> 24); data[5] = (uint8_t)(ip >> 16);
    data[6] = (uint8_t)(ip >> 8); data[7] = (uint8_t)ip;
    if (!memory_copy_to_user(address, data, sizeof(data))) return -EFAULT;
    length = sizeof(data);
    return memory_copy_to_user(length_pointer, &length, sizeof(length)) ? 0 : -EFAULT;
}

void linux_socket_process_reset(void)
{
    socket_eagain_trace_count = 0;
    socket_path_trace_count = 0;
    socket_listener_trace_count = 0;
    socket_data_trace_count = 0;
    if (listening_socket >= 0) net_tcp_server_end();
    else if (active_socket >= 0) (void)net_tcp_close();
    for (unsigned int i = 0; i < SOCKET_COUNT; ++i) {
        socket_release_rights(&sockets[i]);
        if (sockets[i].net_tcp) netsock_tcp_close(sockets[i].net_tcp - 1);
        if (sockets[i].net_udp) netsock_udp_close(sockets[i].net_udp - 1);
        sockets[i] = (linux_socket_t){0};
    }
    for (unsigned int task = 0; task < MAIOS_TASK_LIMIT; ++task)
        for (unsigned int fd = 0; fd < SOCKET_FD_LIMIT; ++fd)
            task_fd_socket[task][fd] = 0;
    for (unsigned int i = 0; i < SOCKET_COUNT; ++i) socket_references[i] = 0;
    active_socket = listening_socket = -1;
    linux_object_reset();
}

void linux_socket_process_fork(unsigned int parent_task, unsigned int child_task)
{
    if (parent_task >= MAIOS_TASK_LIMIT || child_task >= MAIOS_TASK_LIMIT) return;
    unsigned int parent_group = task_linux_files_group(parent_task);
    unsigned int child_group = task_linux_files_group(child_task);
    if (parent_group >= MAIOS_TASK_LIMIT || child_group >= MAIOS_TASK_LIMIT) return;
    for (unsigned int fd = 0; fd < SOCKET_FD_LIMIT; ++fd) {
        uint8_t resource = task_fd_socket[parent_group][fd];
        task_fd_socket[child_group][fd] = resource;
        task_fd_cloexec[child_group][fd] = task_fd_cloexec[parent_group][fd];
        if (resource && socket_references[resource - 1u] != UINT16_MAX)
            ++socket_references[resource - 1u];
    }
}

void linux_socket_process_exit(unsigned int task, int last_group_reference)
{
    if (task >= MAIOS_TASK_LIMIT || !last_group_reference) return;
    for (unsigned int fd = 0; fd < SOCKET_FD_LIMIT; ++fd) {
        uint8_t resource = task_fd_socket[task][fd];
        if (!resource) continue;
        task_fd_socket[task][fd] = 0;
        unsigned int index = resource - 1u;
        if (socket_references[index] && --socket_references[index] == 0)
            (void)socket_release_transport(index);
    }
}

int linux_socket_fd_valid(uint64_t fd) { return socket_get(fd) != 0; }

int linux_socket_cloexec(uint64_t fd)
{
    return socket_get(fd) && task_fd_cloexec[task_linux_files_group(task_current_id())][fd];
}

void linux_socket_set_cloexec(uint64_t fd, int enabled)
{
    if (socket_get(fd)) task_fd_cloexec[task_linux_files_group(task_current_id())][fd] = enabled != 0;
}

void linux_socket_exec_close(void)
{
    for (unsigned int fd = 0; fd < SOCKET_FD_LIMIT; ++fd)
        if (linux_socket_cloexec(fd)) (void)linux_socket_close(fd);
}

/* Os pipes são pares de sockets locais; só o fstat os distingue. */
void linux_socket_mark_pipe(uint64_t fd)
{
    linux_socket_t *socket = socket_get(fd);
    if (socket) socket->is_pipe = 1;
}

int linux_socket_is_pipe(uint64_t fd)
{
    const linux_socket_t *socket = socket_get(fd);
    return socket && socket->is_pipe;
}

uint64_t linux_socket_inode(uint64_t fd) { return 0x7ff00000ull + (uint64_t)socket_index(fd); }

const char *linux_socket_fd_kind(unsigned int group, unsigned int fd, uint64_t *inode)
{
    if (group >= MAIOS_TASK_LIMIT || fd >= SOCKET_FD_LIMIT || !task_fd_socket[group][fd]) return 0;
    unsigned int index = task_fd_socket[group][fd] - 1u;
    *inode = 0x7ff00000ull + index;
    if (!sockets[index].object) return sockets[index].is_pipe ? "pipe" : "socket";
    const char *name = linux_object_name(sockets[index].object);
    if (name) { *inode = 0; return name; }
    linux_object_stat_t stat; /* FIFO */
    linux_object_stat(sockets[index].object, &stat);
    *inode = stat.inode;
    return "pipe";
}

unsigned int linux_socket_object(uint64_t fd)
{
    const linux_socket_t *socket = socket_get(fd);
    return socket ? socket->object : 0;
}

int64_t linux_socket_install_object(unsigned int handle, uint64_t flags)
{
    int fd = socket_allocate();
    if (fd < 0) { linux_object_release(handle); return -EMFILE; }
    linux_socket_t *socket = socket_get((uint64_t)fd);
    socket->object = (uint8_t)handle;
    socket->nonblock = (flags & 0x800u) != 0;
    linux_socket_set_cloexec((uint64_t)fd, (flags & 0x80000u) != 0);
    return fd;
}

int64_t linux_socket_open_fifo(const linux_object_stat_t *file, uint64_t flags)
{
    int nonblock = (flags & 0x800u) != 0;
    int64_t handle = linux_fifo_open(file, (unsigned int)(flags & 3u), nonblock);
    if (handle < 0) return handle;
    /* O descritor vem antes da espera: se o processo morrer dormindo, a ponta
     * é fechada junto com os outros descritores dele. */
    int64_t fd = linux_socket_install_object((unsigned int)handle, flags);
    if (fd < 0) return fd;
    linux_socket_mark_pipe((uint64_t)fd);
    while (!nonblock) {
        uint32_t seen = io_event_generation();
        if (linux_socket_object((uint64_t)fd) != (unsigned int)handle) return -EBADF;
        if (linux_fifo_has_partner((unsigned int)handle)) break;
        if (linux_signal_interrupted()) {
            (void)linux_socket_close((uint64_t)fd);
            return -LINUX_ERESTARTSYS;
        }
        (void)io_event_wait(seen, scheduler_ticks() + 1u);
    }
    return fd;
}

/* read e write desses objetos, dormindo se preciso. O descritor é conferido a
 * cada volta: outra thread pode fechá-lo durante a espera. */
static int64_t object_read(uint64_t fd, uint64_t buffer, uint64_t count)
{
    for (;;) {
        uint32_t seen = io_event_generation();
        linux_socket_t *socket = socket_get(fd);
        if (!socket || !socket->object) return -EBADF;
        int64_t result = linux_object_read(socket->object, buffer, count);
        if (result != -EAGAIN || socket->nonblock) return result;
        if (linux_signal_interrupted()) return -LINUX_ERESTARTSYS;
        (void)io_event_wait(seen, scheduler_ticks() + 1u);
    }
}

static int64_t object_write(uint64_t fd, uint64_t buffer, uint64_t count)
{
    uint64_t done = 0;
    int whole = count <= 4096u; /* até PIPE_BUF a escrita é indivisível */
    do {
        uint32_t seen = io_event_generation();
        linux_socket_t *socket = socket_get(fd);
        int64_t result = socket && socket->object
            ? linux_object_write(socket->object, buffer + done, count - done, whole) : -EBADF;
        if (result >= 0) { done += (uint64_t)result; continue; }
        if (result != -EAGAIN || socket->nonblock) return done ? (int64_t)done : result;
        if (linux_signal_interrupted()) return done ? (int64_t)done : -LINUX_ERESTARTSYS;
        (void)io_event_wait(seen, scheduler_ticks() + 1u);
    } while (done < count);
    return (int64_t)done;
}

/* Runs the netsock engine at most once per scheduler tick from readiness
 * checks; blocking paths call netsock_service() directly. */
static void service_network(void)
{
    static uint64_t last_tick = UINT64_MAX;
    uint64_t now = scheduler_ticks();
    if (now == last_tick) return;
    last_tick = now;
    netsock_service();
}

uint32_t linux_socket_poll(uint64_t fd)
{
    linux_socket_t *socket = socket_get(fd);
    if (!socket) return 0;
    if (socket->object) return linux_object_poll(socket->object);
    if (socket->net_tcp || socket->net_udp) {
        service_network();
        return socket->net_tcp ? netsock_tcp_events(socket->net_tcp - 1)
                               : netsock_udp_events(socket->net_udp - 1);
    }
    if (!socket->is_local && socket->state == SOCKET_CREATED)
        return 0x004u | 0x010u; /* unconnected TCP socket: writable, hung up */
    uint32_t events = (linux_socket_read_ready(fd) ? 0x001u : 0u) |
                      (linux_socket_write_ready(fd) ? 0x004u : 0u);
    if (socket->is_local && socket->state == SOCKET_CONNECTED && socket->peer_closed)
        events |= 0x010u;
    return events;
}

int linux_socket_poll_supported(uint64_t fd)
{
    linux_socket_t *socket = socket_get(fd);
    return socket && (socket->is_local || socket->object || socket->net_tcp || socket->net_udp);
}

int linux_socket_read_ready(uint64_t fd)
{
    linux_socket_t *socket = socket_get(fd);
    if (!socket) return 0;
    if (socket->net_tcp || socket->net_udp) return (linux_socket_poll(fd) & 0x019u) != 0;
    if (!socket->is_local) return socket->state == SOCKET_CONNECTED;
    if (socket->state == SOCKET_LISTENING) {
        if (socket->local_pending_count && socket_listener_trace_count < 8) {
            trace_local_path("listener readable", socket->local_path);
            ++socket_listener_trace_count;
        }
        return socket->local_pending_count != 0;
    }
    return socket->local_size != 0 || socket->peer_closed;
}

int linux_socket_write_ready(uint64_t fd)
{
    linux_socket_t *socket = socket_get(fd);
    if (!socket) return 0;
    if (socket->net_tcp || socket->net_udp) return (linux_socket_poll(fd) & 0x01cu) != 0;
    if (!socket->is_local) return socket->state == SOCKET_CONNECTED;
    if (socket->state != SOCKET_CONNECTED || socket->peer_closed || socket->local_peer >= SOCKET_COUNT)
        return 0;
    linux_socket_t *peer = &sockets[socket->local_peer];
    return peer->state != SOCKET_FREE && peer->local_size <= LOCAL_SOCKET_BUFFER_SIZE - (socket->is_pipe ? 4096u : 1u);
}

int64_t linux_socket_close(uint64_t fd)
{
    linux_socket_t *socket = socket_get(fd);
    if (!socket) return -EBADF;
    int index = socket_index(fd);
    if (index < 0) return -EBADF;
    unsigned int task = task_linux_files_group(task_current_id());
    task_fd_socket[task][fd] = 0;
    if (socket_references[index] && --socket_references[index] == 0) {
        int was_connected = socket->state == SOCKET_CONNECTED && active_socket == index &&
                            !socket->net_tcp && !socket->net_udp;
        int result = socket_release_transport((unsigned int)index);
        if (was_connected && !result)
            return -ECONNRESET;
    }
    return 0;
}

int64_t linux_socket_dup_min(uint64_t fd, uint64_t minimum)
{
    linux_socket_t *socket = socket_get(fd);
    if (!socket) return -EBADF;
    unsigned int task = task_linux_files_group(task_current_id());
    if (task >= MAIOS_TASK_LIMIT) return -EBADF;
    unsigned int candidate = socket_free_fd(task, minimum);
    if (candidate >= SOCKET_FD_LIMIT) return -EMFILE;
    int index = socket_index(fd);
    if (socket_references[index] == UINT16_MAX) return -EMFILE;
    task_fd_socket[task][candidate] = (uint8_t)(index + 1);
    task_fd_cloexec[task][candidate] = 0;
    ++socket_references[index];
    return (int64_t)candidate;
}

int64_t linux_socket_dup_to(uint64_t fd, uint64_t target)
{
    linux_socket_t *socket = socket_get(fd);
    if (!socket) return -EBADF;
    if (target >= SOCKET_FD_LIMIT) return -EBADF;
    if (fd == target) return (int64_t)fd;
    int index = socket_index(fd);
    if (socket_references[index] == UINT16_MAX) return -EMFILE;
    unsigned int task = task_linux_files_group(task_current_id());
    if (task_fd_socket[task][target])
        (void)linux_socket_close(target);
    task_fd_socket[task][target] = (uint8_t)(index + 1);
    task_fd_cloexec[task][target] = 0;
    ++socket_references[index];
    return (int64_t)target;
}

int64_t linux_socket_getfl(uint64_t fd)
{
    linux_socket_t *socket = socket_get(fd);
    /* O_RDWR, como um socket no Linux. Os pipes também são pares de sockets
     * aqui: com O_RDONLY, o IO.pipe do Ruby recusava a ponta de escrita
     * (EINVAL em IO#initialize), e o gem install não compilava extensões. */
    if (socket && socket->object)
        return (int64_t)(linux_object_access(socket->object) | (socket->nonblock ? 0x800u : 0u));
    return socket ? (int64_t)(2u | (socket->nonblock ? 0x800u : 0u)) : -EBADF;
}

int64_t linux_socket_setfl(uint64_t fd, uint64_t flags)
{
    linux_socket_t *socket = socket_get(fd);
    if (!socket) return -EBADF;
    socket->nonblock = (flags & 0x800u) != 0;
    return 0;
}

static int sockaddr_in_write_optional(uint64_t address, uint64_t length_pointer,
                                      uint16_t port, uint32_t ip)
{
    if (!address) return 0;
    return sockaddr_write(address, length_pointer, port, ip);
}

/* recv/recvfrom for netsock endpoints. */
static int64_t inet_receive(linux_socket_t *socket, uint64_t buffer, uint64_t count,
                            uint64_t flags, uint64_t address, uint64_t address_length)
{
    uint8_t data[4096];
    int nonblock = socket->nonblock || (flags & MSG_DONTWAIT);
    int peek = (flags & MSG_PEEK) != 0;
    for (;;) {
        uint32_t seen = io_event_generation();
        netsock_service();
        uint32_t capacity = count < sizeof(data) ? (uint32_t)count : (uint32_t)sizeof(data);
        uint32_t source = 0;
        uint16_t port = 0;
        int result;
        if (socket->net_tcp) {
            if (!count) return 0;
            result = netsock_tcp_recv(socket->net_tcp - 1, data, capacity, peek);
        } else {
            result = netsock_udp_recv(socket->net_udp - 1, data, capacity, &source, &port, peek);
        }
        if (result >= 0) {
            if (result && !memory_copy_to_user(buffer, data, (size_t)result)) return -EFAULT;
            if (socket->net_udp) {
                int copied = sockaddr_in_write_optional(address, address_length, port, source);
                if (copied) return copied;
            }
            return result;
        }
        if (result != -EAGAIN || nonblock) return result;
        if (linux_signal_interrupted()) return -LINUX_ERESTARTSYS;
        io_event_wait(seen, scheduler_ticks() + 1u);
    }
}

/* send/sendto for netsock endpoints. */
static int64_t inet_send(linux_socket_t *socket, uint64_t buffer, uint64_t count,
                         uint64_t flags, uint64_t address, uint64_t address_length)
{
    uint8_t data[4096];
    int nonblock = socket->nonblock || (flags & MSG_DONTWAIT);
    if (socket->net_udp) {
        uint32_t ip = 0; uint16_t port = 0;
        if (address && !sockaddr_read(address, address_length, &port, &ip)) return -EINVAL;
        if (count > sizeof(data)) return -90; /* EMSGSIZE */
        if (count && !memory_copy_from_user(data, buffer, (size_t)count)) return -EFAULT;
        netsock_service();
        return netsock_udp_send(socket->net_udp - 1, ip, port, data, (uint16_t)count);
    }
    if (!count) return 0;
    uint64_t done = 0;
    while (done < count) {
        uint32_t length = count - done > sizeof(data) ? (uint32_t)sizeof(data) : (uint32_t)(count - done);
        if (!memory_copy_from_user(data, buffer + done, length)) return done ? (int64_t)done : -EFAULT;
        int sent = netsock_tcp_send(socket->net_tcp - 1, data, length);
        if (sent > 0) { done += (uint64_t)sent; continue; }
        /* No modo bloqueante, send só volta depois de aceitar tudo. */
        if (sent != -EAGAIN || nonblock) return done ? (int64_t)done : sent;
        if (linux_signal_interrupted()) return done ? (int64_t)done : -LINUX_ERESTARTSYS;
        uint32_t seen = io_event_generation();
        netsock_service();
        io_event_wait(seen, scheduler_ticks() + 1u);
    }
    return (int64_t)done;
}

int64_t linux_socket_ioctl(uint64_t fd, uint64_t request, uint64_t argument)
{
    linux_socket_t *socket = socket_get(fd);
    if (!socket) return -EBADF;
    if (request == 0x5421u) { /* FIONBIO */
        int value;
        if (!memory_copy_from_user(&value, argument, sizeof(value))) return -EFAULT;
        socket->nonblock = value != 0;
        return 0;
    }
    if (request == 0x541bu) { /* FIONREAD */
        int value = 0;
        service_network();
        if (socket->object) {
            value = linux_object_available(socket->object);
            if (value < 0) return value;
        } else if (socket->net_tcp) value = (int)netsock_tcp_available(socket->net_tcp - 1);
        else if (socket->net_udp) value = (int)netsock_udp_available(socket->net_udp - 1);
        else if (socket->is_local) value = socket->local_size;
        return memory_copy_to_user(argument, &value, sizeof(value)) ? 0 : -EFAULT;
    }
    return -25; /* ENOTTY */
}

int64_t linux_socket_read(uint64_t fd, uint64_t buffer, uint64_t count)
{
    linux_socket_t *socket = socket_get(fd);
    if (!socket) return -EBADF;
    if (socket->object) return object_read(fd, buffer, count);
    if (socket->is_local) {
        if (!count) return 0;
        for (;;) {
            uint32_t seen = io_event_generation();
            if (socket->local_size || socket->peer_closed) break;
            if (socket->nonblock) {
                trace_local_eagain("recv local socket");
                return -EAGAIN;
            }
            if (linux_signal_interrupted()) return -LINUX_ERESTARTSYS;
            (void)io_event_wait(seen, scheduler_ticks() + 1u);
        }
        if (!socket->local_size) return 0;
        uint64_t length = count < socket->local_size ? count : socket->local_size;
        trace_local_data("local recv data", fd, length,
                         local_buffer(socket) + socket->local_head);
        uint64_t first = LOCAL_SOCKET_BUFFER_SIZE - socket->local_head;
        if (first > length) first = length;
        if (!memory_copy_to_user(buffer, local_buffer(socket) + socket->local_head,
                                 (size_t)first) ||
            (first < length && !memory_copy_to_user(buffer + first,
                local_buffer(socket), (size_t)(length - first)))) return -EFAULT;
        socket->local_head = (uint32_t)((socket->local_head + length) %
                                        LOCAL_SOCKET_BUFFER_SIZE);
        /* Pouco espaço antes da leitura: um escritor pode estar esperando. */
        if (socket->local_size > LOCAL_SOCKET_BUFFER_SIZE - 4096u) io_event_signal();
        socket->local_size = (uint32_t)(socket->local_size - length);
        return (int64_t)length;
    }
    if (socket->net_tcp || socket->net_udp) return inet_receive(socket, buffer, count, 0, 0, 0);
    if (socket->state != SOCKET_CONNECTED || active_socket != socket_index(fd))
        return -ENOTCONN;
    if (!count) return 0;
    if (count > 65535u) count = 65535u;
    uint8_t data[1460];
    uint64_t done = 0;
    while (done < count) {
        uint16_t capacity = (uint16_t)(count - done > sizeof(data) ? sizeof(data) : count - done);
        uint16_t length = 0;
        int result = net_tcp_receive_nowait(data, capacity, &length);
        if (result == 2) return (int64_t)done;
        if (result < 0) return done ? (int64_t)done : -ECONNRESET;
        if (!result) return done ? (int64_t)done : -EAGAIN;
        if (!memory_copy_to_user(buffer + done, data, length)) return done ? (int64_t)done : -EFAULT;
        done += length;
        /* Linux read() may return any available part of the byte stream. */
        break;
    }
    return (int64_t)done;
}

/* Escreve num socket local ou pipe. No modo bloqueante só volta depois de
 * escrever tudo (ou com um sinal, se já escreveu uma parte). */
static int64_t local_write(uint64_t fd, uint64_t buffer, uint64_t count)
{
    uint64_t done = 0;
    while (done < count) {
        uint32_t seen = io_event_generation();
        linux_socket_t *socket = socket_get(fd);
        if (!socket) return done ? (int64_t)done : -EBADF;
        if (socket->peer_closed || socket->local_peer >= SOCKET_COUNT ||
            sockets[socket->local_peer].state == SOCKET_FREE) return done ? (int64_t)done : -EPIPE;
        linux_socket_t *peer = &sockets[socket->local_peer];
        uint32_t available = LOCAL_SOCKET_BUFFER_SIZE - peer->local_size;
        /* Até PIPE_BUF a escrita num pipe é indivisível. */
        uint64_t needed = socket->is_pipe && count <= 4096u ? count : 1u;
        if (available < needed) {
            if (socket->nonblock) return done ? (int64_t)done : -EAGAIN;
            if (linux_signal_interrupted()) return done ? (int64_t)done : -LINUX_ERESTARTSYS;
            (void)io_event_wait(seen, scheduler_ticks() + 1u);
            continue;
        }
        uint64_t length = count - done < available ? count - done : available;
        uint32_t tail = (uint32_t)((peer->local_head + peer->local_size) % LOCAL_SOCKET_BUFFER_SIZE);
        uint64_t first = LOCAL_SOCKET_BUFFER_SIZE - tail;
        if (first > length) first = length;
        if (!memory_copy_from_user(local_buffer(peer) + tail, buffer + done, (size_t)first) ||
            (first < length && !memory_copy_from_user(local_buffer(peer),
                buffer + done + first, (size_t)(length - first)))) return done ? (int64_t)done : -EFAULT;
        trace_local_data("local send data", fd, length, local_buffer(peer) + tail);
        peer->local_size = (uint32_t)(peer->local_size + length);
        done += length;
        io_event_signal();
    }
    return (int64_t)done;
}

int64_t linux_socket_write(uint64_t fd, uint64_t buffer, uint64_t count)
{
    linux_socket_t *socket = socket_get(fd);
    if (!socket) return -EBADF;
    if (socket->object) return object_write(fd, buffer, count);
    if (socket->is_local) return local_write(fd, buffer, count);
    if (socket->net_tcp || socket->net_udp) return inet_send(socket, buffer, count, 0, 0, 0);
    if (socket->state != SOCKET_CONNECTED || active_socket != socket_index(fd))
        return -ENOTCONN;
    if (!count) return 0;
    if (count > 65535u) count = 65535u;
    uint8_t data[1460];
    uint64_t done = 0;
    while (done < count) {
        uint16_t length = (uint16_t)(count - done > sizeof(data) ? sizeof(data) : count - done);
        if (!memory_copy_from_user(data, buffer + done, length)) return done ? (int64_t)done : -EFAULT;
        if (!net_tcp_send(data, length)) return done ? (int64_t)done : -EAGAIN;
        done += length;
    }
    return (int64_t)done;
}

typedef struct { uint64_t base, length; } linux_iovec_t;
typedef struct {
    uint64_t name; uint32_t name_length, pad; uint64_t vectors, vector_count;
    uint64_t control, control_length; uint32_t flags, tail_pad;
} linux_msghdr_t;

/* sendmsg/recvmsg on a UDP socket: one datagram gathered from or scattered
 * into the iovecs, with the peer in msg_name. */
static int64_t udp_message(linux_socket_t *socket, uint64_t user_message,
                           linux_msghdr_t *message, const linux_iovec_t *vectors,
                           int receive, uint64_t flags)
{
    uint8_t data[NETSOCK_DATAGRAM_MAX];
    uint64_t total = 0;
    if (!receive) {
        for (uint64_t i = 0; i < message->vector_count; ++i) {
            if (vectors[i].length > sizeof(data) - total) return -90; /* EMSGSIZE */
            if (vectors[i].length &&
                !memory_copy_from_user(data + total, vectors[i].base, (size_t)vectors[i].length))
                return -EFAULT;
            total += vectors[i].length;
        }
        uint32_t ip = 0; uint16_t port = 0;
        if (message->name && message->name_length &&
            !sockaddr_read(message->name, message->name_length, &port, &ip)) return -EINVAL;
        netsock_service();
        return netsock_udp_send(socket->net_udp - 1, ip, port, data, (uint16_t)total);
    }
    uint32_t source = 0; uint16_t port = 0;
    int result;
    for (;;) {
        uint32_t seen = io_event_generation();
        netsock_service();
        result = netsock_udp_recv(socket->net_udp - 1, data, sizeof(data), &source, &port,
                                  (flags & MSG_PEEK) != 0);
        if (result != -EAGAIN || socket->nonblock || (flags & MSG_DONTWAIT)) break;
        if (linux_signal_interrupted()) return -LINUX_ERESTARTSYS;
        io_event_wait(seen, scheduler_ticks() + 1u);
    }
    if (result < 0) return result;
    uint64_t copied = 0;
    for (uint64_t i = 0; i < message->vector_count && copied < (uint64_t)result; ++i) {
        uint64_t chunk = vectors[i].length;
        if (chunk > (uint64_t)result - copied) chunk = (uint64_t)result - copied;
        if (chunk && !memory_copy_to_user(vectors[i].base, data + copied, (size_t)chunk))
            return -EFAULT;
        copied += chunk;
    }
    if (message->name && message->name_length >= 16) {
        uint8_t name[16] = {0};
        name[0] = AF_INET;
        name[2] = (uint8_t)(port >> 8); name[3] = (uint8_t)port;
        name[4] = (uint8_t)(source >> 24); name[5] = (uint8_t)(source >> 16);
        name[6] = (uint8_t)(source >> 8); name[7] = (uint8_t)source;
        if (!memory_copy_to_user(message->name, name, sizeof(name))) return -EFAULT;
        message->name_length = sizeof(name);
    }
    message->control_length = 0;
    message->flags = copied < (uint64_t)result ? 0x20u : 0; /* MSG_TRUNC */
    if (!memory_copy_to_user(user_message, message, sizeof(*message))) return -EFAULT;
    return (int64_t)copied;
}

/* Netlink de rotas, só com o que getifaddrs() e if_nameindex() perguntam: as
 * interfaces (RTM_GETLINK) e os endereços (RTM_GETADDR). O Puma e o Rails
 * descobrem por aí em que endereços fica "localhost". As respostas ficam no
 * buffer local do socket. */
static void netlink_put(linux_socket_t *socket, const void *data, uint32_t length)
{
    if (length > LOCAL_SOCKET_BUFFER_SIZE - socket->local_size) return;
    memcpy(local_buffer(socket) + socket->local_size, data, length);
    socket->local_size += length;
}

static void netlink_attribute(linux_socket_t *socket, uint16_t type, const void *data, uint16_t length)
{
    static const uint8_t padding[4];
    uint16_t header[2] = { (uint16_t)(4u + length), type };
    netlink_put(socket, header, sizeof(header));
    netlink_put(socket, data, length);
    netlink_put(socket, padding, (4u - (length & 3u)) & 3u);
}

static void netlink_reply(linux_socket_t *socket, uint16_t type, uint8_t family, uint32_t sequence, uint32_t pid)
{
    enum { GETLINK = 18, GETADDR = 22, NEWLINK = 16, NEWADDR = 20, DONE = 3, MULTI = 2 };
    uint32_t own, mask;
    net_get_config(&own, &mask, 0);
    for (unsigned int i = 0; i < 2; ++i) {
        const char *name = i ? "eth0" : "lo";
        uint32_t address = i ? own : NETSOCK_LOOPBACK, netmask = i ? mask : 0xff000000u;
        uint32_t start = socket->local_size;
        uint32_t header[4] = { 0, (uint32_t)MULTI << 16, sequence, pid };
        if (type == GETLINK) {
            static const uint8_t none[6], broadcast[6] = { 255, 255, 255, 255, 255, 255 };
            /* ifi_type (ARPHRD), índice e flags: UP, RUNNING, LOWER_UP e LOOPBACK ou BROADCAST */
            uint32_t info[4] = { (i ? 1u : 772u) << 16, i + 1u, i ? 0x10043u : 0x10049u, 0 };
            uint32_t mtu = i ? 1500u : 65536u;
            header[1] |= NEWLINK;
            netlink_put(socket, header, sizeof(header));
            netlink_put(socket, info, sizeof(info));
            netlink_attribute(socket, 3, name, (uint16_t)(strlen(name) + 1u));
            netlink_attribute(socket, 1, none, sizeof(none));
            netlink_attribute(socket, 2, i ? broadcast : none, sizeof(none));
            netlink_attribute(socket, 4, &mtu, sizeof(mtu));
        } else if (type == GETADDR && (!family || family == AF_INET)) {
            uint8_t prefix = 0;
            while (prefix < 32 && (netmask & (0x80000000u >> prefix))) ++prefix;
            uint32_t wire = __builtin_bswap32(address), broadcast = __builtin_bswap32(address | ~netmask);
            uint8_t info[8] = { AF_INET, prefix, 0x80, i ? 0 : 254, (uint8_t)(i + 1u) };
            header[1] |= NEWADDR;
            netlink_put(socket, header, sizeof(header));
            netlink_put(socket, info, sizeof(info));
            netlink_attribute(socket, 1, &wire, sizeof(wire));
            netlink_attribute(socket, 2, &wire, sizeof(wire));
            if (i) netlink_attribute(socket, 4, &broadcast, sizeof(broadcast));
            netlink_attribute(socket, 3, name, (uint16_t)(strlen(name) + 1u));
        } else continue;
        uint32_t length = socket->local_size - start;
        memcpy(local_buffer(socket) + start, &length, sizeof(length));
    }
    uint32_t done[5] = { sizeof(done), (uint32_t)MULTI << 16 | DONE, sequence, pid, 0 };
    netlink_put(socket, done, sizeof(done));
    io_event_signal();
}

static int64_t netlink_send(linux_socket_t *socket, uint64_t buffer, uint64_t count)
{
    uint8_t request[64] = {0};
    uint32_t header[4];
    if (count < sizeof(header) || count > 4096u) return -EINVAL;
    if (!memory_copy_from_user(request, buffer, count < sizeof(request) ? (size_t)count : sizeof(request)))
        return -EFAULT;
    memcpy(header, request, sizeof(header));
    /* As leituras são inteiras: só acumula se ninguém leu a resposta anterior. */
    if (LOCAL_SOCKET_BUFFER_SIZE - socket->local_size < 1024u) return -105; /* ENOBUFS */
    netlink_reply(socket, (uint16_t)header[1], request[16], header[2], socket->peer_address);
    return (int64_t)count;
}

/* Espera e entrega as respostas acumuladas como um datagrama. */
static int64_t netlink_receive(uint64_t fd, const linux_iovec_t *vectors, uint64_t vector_count,
                               uint64_t flags, int *truncated)
{
    linux_socket_t *socket;
    for (;;) {
        uint32_t seen = io_event_generation();
        socket = socket_get(fd);
        if (!socket) return -EBADF;
        if (socket->local_size) break;
        if (socket->nonblock || (flags & MSG_DONTWAIT)) return -EAGAIN;
        if (linux_signal_interrupted()) return -LINUX_ERESTARTSYS;
        io_event_wait(seen, scheduler_ticks() + 1u);
    }
    uint32_t copied = 0, size = socket->local_size;
    for (uint64_t i = 0; i < vector_count && copied < size; ++i) {
        uint32_t chunk = vectors[i].length < size - copied ? (uint32_t)vectors[i].length : size - copied;
        if (chunk && !memory_copy_to_user(vectors[i].base, local_buffer(socket) + copied, chunk)) return -EFAULT;
        copied += chunk;
    }
    if (!(flags & MSG_PEEK)) socket->local_size = 0;
    if (truncated) *truncated = copied < size;
    return flags & 0x20u ? size : copied; /* MSG_TRUNC pede o tamanho real */
}

static int64_t netlink_message(uint64_t fd, linux_socket_t *socket, uint64_t user_message,
                               linux_msghdr_t *message, const linux_iovec_t *vectors,
                               int receive, uint64_t flags)
{
    if (!receive) return message->vector_count == 1
        ? netlink_send(socket, vectors[0].base, vectors[0].length) : -EINVAL;
    int truncated = 0;
    int64_t result = netlink_receive(fd, vectors, message->vector_count, flags, &truncated);
    if (result < 0) return result;
    static const uint32_t kernel_name[3] = { AF_NETLINK, 0, 0 };
    if (message->name && message->name_length >= sizeof(kernel_name)) {
        if (!memory_copy_to_user(message->name, kernel_name, sizeof(kernel_name))) return -EFAULT;
        message->name_length = sizeof(kernel_name);
    }
    message->control_length = 0;
    message->flags = truncated ? 0x20u : 0; /* MSG_TRUNC */
    return memory_copy_to_user(user_message, message, sizeof(*message)) ? result : -EFAULT;
}

static int64_t linux_socket_message(uint64_t fd, uint64_t address, int receive,
                                    uint64_t flags)
{
    linux_socket_t *socket = socket_get(fd);
    if (!socket) return -EBADF;
    linux_msghdr_t message;
    if (!memory_copy_from_user(&message, address, sizeof(message))) return -EFAULT;
    if (message.vector_count > LINUX_IOV_MAX ||
        (!receive && message.control_length > LOCAL_CONTROL_SEND_SIZE)) return -EINVAL;
    linux_iovec_t vectors[LINUX_IOV_MAX];
    if (message.vector_count && !memory_copy_from_user(vectors, message.vectors,
            (size_t)message.vector_count * sizeof(vectors[0]))) return -EFAULT;
    if (socket->is_netlink) return netlink_message(fd, socket, address, &message, vectors, receive, flags);
    if (socket->net_udp) return udp_message(socket, address, &message, vectors, receive, flags);
    uint64_t rights[LINUX_SCM_MAX_FD]; unsigned int right_count = 0;
    if (!receive && message.control_length) {
        uint8_t control[LOCAL_CONTROL_SEND_SIZE];
        if (!socket->is_local || !message.control ||
            !memory_copy_from_user(control, message.control, (size_t)message.control_length))
            return -EFAULT;
        uint64_t pos = 0;
        while (pos + 16u <= message.control_length) {
            uint64_t length = 0; int32_t level = 0, type = 0;
            for (unsigned int i = 0; i < 8; ++i) length |= (uint64_t)control[pos+i] << (i*8u);
            for (unsigned int i = 0; i < 4; ++i) {
                level |= (int32_t)control[pos+8u+i] << (i*8u);
                type |= (int32_t)control[pos+12u+i] << (i*8u);
            }
            if (length < 16 || length > message.control_length - pos || level != 1 || type != 1 ||
                ((length - 16u) & 3u) ||
                (length - 16u) / 4u > LINUX_SCM_MAX_FD - right_count) {
                for (unsigned int k = 0; k < right_count; ++k) release_right(rights[k]);
                return -EINVAL;
            }
            unsigned int n = (unsigned int)((length - 16u) / 4u);
            for (unsigned int j = 0; j < n; ++j) {
                uint32_t passed = 0;
                for (unsigned int b = 0; b < 4; ++b)
                    passed |= (uint32_t)control[pos+16u+j*4u+b] << (b*8u);
                /* Keep the resource alive after the sender closes its descriptor. */
                int index = socket_index(passed);
                if (index >= 0 && socket_references[index] < UINT16_MAX) {
                    ++socket_references[index];
                    rights[right_count++] = socket_right_flag | (unsigned int)index;
                } else {
                    int64_t queued_fd = index >= 0 ? -EMFILE : linux_memfd_retain_right(passed);
                    if (queued_fd < 0) {
                        for (unsigned int k = 0; k < right_count; ++k) release_right(rights[k]);
                        return queued_fd;
                    }
                    rights[right_count++] = (uint64_t)queued_fd;
                }
            }
            uint64_t padded = (length + 7u) & ~7ull;
            /* The last header may be sent with CMSG_LEN instead of CMSG_SPACE. */
            if (padded >= message.control_length - pos) break;
            pos += padded;
        }
    }
    int local_send = !receive && socket->is_local;
    if (local_send) {
        /* Publish the data and its descriptors together to recvmsg(). */
        scheduler_critical_enter();
        int error = 0;
        if (socket->peer_closed || socket->local_peer >= SOCKET_COUNT)
            error = -EPIPE;
        else if (right_count > LINUX_SCM_MAX_FD - sockets[socket->local_peer].ancillary_count)
            error = -EAGAIN;
        if (error) {
            scheduler_critical_leave();
            for (unsigned int i = 0; i < right_count; ++i) release_right(rights[i]);
            return error;
        }
    }
    int64_t result = 0;
    uint8_t was_nonblock = socket->nonblock;
    if (receive && (flags & 0x40u)) /* MSG_DONTWAIT */
        socket->nonblock = 1;
    for (uint64_t i = 0; i < message.vector_count; ++i) {
        int64_t amount = receive ? linux_socket_read(fd, vectors[i].base, vectors[i].length)
                                 : linux_socket_write(fd, vectors[i].base, vectors[i].length);
        if (receive && socket->is_local && amount >= 0)
            trace_local_data("recvmsg concluido", fd, (uint64_t)amount, NULL);
        if (amount < 0) { if (!result) result = amount; break; }
        result += amount;
        if ((uint64_t)amount < vectors[i].length) break;
    }
    socket = socket_get(fd);
    if (socket && receive) socket->nonblock = was_nonblock;
    if (!receive) {
        if (result > 0 && right_count) {
            linux_socket_t *peer = &sockets[socket->local_peer];
            for (unsigned int i = 0; i < right_count; ++i) {
                unsigned int slot = (peer->ancillary_head + peer->ancillary_count) %
                                    LINUX_SCM_MAX_FD;
                peer->ancillary_fds[slot] = rights[i]; ++peer->ancillary_count;
            }
        } else for (unsigned int i = 0; i < right_count; ++i) release_right(rights[i]);
        if (local_send) scheduler_critical_leave();
        return result;
    }
    if (result < 0) return result;
    socket = socket_get(fd);
    uint64_t count = socket && socket->is_local ? socket->ancillary_count : 0;
    uint64_t capacity = message.control_length >= 16
        ? (message.control_length - 16u) / sizeof(uint32_t) : 0;
    uint32_t received[LINUX_SCM_MAX_FD];
    uint64_t copied = 0;
    for (uint64_t i = 0; i < count; ++i) {
        uint64_t right = socket->ancillary_fds[socket->ancillary_head];
        socket->ancillary_head = (socket->ancillary_head + 1u) % LINUX_SCM_MAX_FD;
        --socket->ancillary_count;
        if (copied == capacity) {
            release_right(right);
            continue;
        }
        int64_t new_fd = (right & socket_right_flag)
            ? local_accept_fd((unsigned int)(right & ~socket_right_flag))
            : linux_memfd_receive_right(right);
        release_right(right);
        if (new_fd < 0) continue;
        received[copied++] = (uint32_t)new_fd;
    }
    uint8_t control[LOCAL_CONTROL_RECV_SIZE] = {0};
    if (copied) {
        uint64_t cmsg_length = 16u + copied * sizeof(uint32_t);
        for (unsigned int i = 0; i < 8; ++i) control[i] = (uint8_t)(cmsg_length >> (8u*i));
        control[8] = 1; control[12] = 1;
        for (uint64_t i = 0; i < copied; ++i) {
            uint32_t passed = received[i];
            for (unsigned int b = 0; b < 4; ++b) control[16u+i*4u+b] = (uint8_t)(passed >> (8u*b));
        }
        uint64_t padded = (cmsg_length + 7u) & ~7ull;
        if (padded > message.control_length) padded = message.control_length;
        if (!memory_copy_to_user(message.control, control, (size_t)padded)) {
            for (uint64_t i = 0; i < copied; ++i) {
                if (linux_socket_fd_valid(received[i])) (void)linux_socket_close(received[i]);
                else (void)linux_memfd_close(received[i]);
            }
            return -EFAULT;
        }
        message.control_length = padded;
    } else message.control_length = 0;
    message.flags = count > copied ? 0x8u : 0; /* MSG_CTRUNC */
    message.name_length = 0;
    if (!memory_copy_to_user(address, &message, sizeof(message))) return -EFAULT;
    return result;
}

static int64_t inet_accept(uint64_t fd, uint64_t address, uint64_t address_length, int nonblock)
{
    /* O descritor vem antes: sem ele a conexão continua na fila. */
    int accepted_fd = socket_allocate();
    if (accepted_fd < 0) return -EMFILE;
    int64_t result;
    for (;;) {
        uint32_t seen = io_event_generation();
        netsock_service();
        /* Outra thread pode ter fechado o socket durante a espera. */
        linux_socket_t *server = socket_get(fd);
        result = !server || !server->net_tcp ? -EBADF : netsock_tcp_accept(server->net_tcp - 1);
        if (result != -EAGAIN || server->nonblock) break;
        if (linux_signal_interrupted()) { result = -LINUX_ERESTARTSYS; break; }
        io_event_wait(seen, scheduler_ticks() + 1u);
    }
    if (result >= 0) {
        linux_socket_t *connection = socket_get((uint64_t)accepted_fd);
        uint32_t local_ip, remote_ip; uint16_t local_port, remote_port;
        netsock_tcp_endpoints((int)result, &local_ip, &local_port, &remote_ip, &remote_port);
        connection->net_tcp = (uint8_t)(result + 1);
        connection->state = SOCKET_CONNECTED;
        connection->nonblock = nonblock != 0;
        result = address ? sockaddr_write(address, address_length, remote_port, remote_ip) : 0;
        if (!result) return accepted_fd;
    }
    (void)linux_socket_close((uint64_t)accepted_fd);
    return result;
}

int64_t linux_socket_syscall(uint64_t number, uint64_t a1, uint64_t a2,
                             uint64_t a3, uint64_t a4, uint64_t a5,
                             uint64_t a6)
{
    (void)a6;
    if (number != 41 && number != 53 && linux_socket_object(a1)) return -ENOTSOCK;
    if (number == 41) { /* socket */
        int family = (int)a1, type = (int)(a2 & 0xFu), protocol = (int)a3;
        if (family == AF_UNIX) {
            if (protocol) return -EPROTONOSUPPORT;
            if (type != SOCK_STREAM && type != SOCK_SEQPACKET) return -EOPNOTSUPP;
            int fd = socket_allocate();
            if (fd < 0) return -EMFILE;
            linux_socket_t *socket = socket_get((uint64_t)fd);
            socket->is_local = 1;
            socket->type = (uint8_t)type;
            socket->nonblock = (a2 & 0x800u) != 0;
            return fd;
        }
        if (family == AF_NETLINK) {
            if (protocol) return -EPROTONOSUPPORT;
            if (type != SOCK_RAW && type != SOCK_DGRAM) return -EOPNOTSUPP;
            int fd = socket_allocate();
            if (fd < 0) return -EMFILE;
            linux_socket_t *socket = socket_get((uint64_t)fd);
            socket->is_local = socket->is_netlink = 1;
            socket->type = (uint8_t)type;
            socket->nonblock = (a2 & 0x800u) != 0;
            socket->peer_address = linux_process_pids[task_current_id()]; /* nl_pid */
            return fd;
        }
        if (family != AF_INET) return -EAFNOSUPPORT;
        if (type != SOCK_STREAM && type != SOCK_DGRAM) return -EOPNOTSUPP;
        if (protocol && protocol != (type == SOCK_STREAM ? IPPROTO_TCP : IPPROTO_UDP))
            return -EPROTONOSUPPORT;
        int fd = socket_allocate();
        if (fd < 0) return -EMFILE;
        linux_socket_t *socket = socket_get((uint64_t)fd);
        socket->type = (uint8_t)type;
        socket->nonblock = (a2 & 0x800u) != 0;
        if (type == SOCK_DGRAM) {
            int handle = netsock_udp_open();
            if (handle < 0) { (void)linux_socket_close((uint64_t)fd); return handle; }
            socket->net_udp = (uint8_t)(handle + 1);
        }
        return fd;
    }
    if (number == 49) { /* bind */
        linux_socket_t *socket = socket_get(a1);
        if (!socket) return -EBADF;
        if (socket->is_netlink) return 0;
        if (socket->is_local) {
            char path[LOCAL_PATH_MAX] = {0};
            int error = sockaddr_un_read(a2, a3, path);
            if (error) return error;
            if (socket->state != SOCKET_CREATED) return -EINVAL;
            for (unsigned int i = 0; i < SOCKET_COUNT; ++i)
                if (&sockets[i] != socket && sockets[i].is_local &&
                    sockets[i].state != SOCKET_FREE && sockets[i].local_path[0] &&
                    strcmp(sockets[i].local_path, path) == 0) return -EADDRINUSE;
            strcpy(socket->local_path, path);
            socket->state = SOCKET_BOUND;
            trace_local_path("bind", path);
            return 0;
        }
        uint16_t port; uint32_t ip;
        if (socket->state != SOCKET_CREATED) return -EINVAL;
        if (socket->net_udp) {
            /* The port chosen when the socket was created serves for port 0. */
            if (!sockaddr_in_read(a2, a3, &port, &ip)) return -EINVAL;
            return netsock_udp_bind(socket->net_udp - 1, ip, port);
        }
        if (!maios_ssh_server_context()) {
            if (!sockaddr_in_read(a2, a3, &port, &ip) || socket->net_tcp) return -EINVAL;
            int handle = netsock_tcp_bind(ip, port);
            if (handle < 0) return handle;
            socket->net_tcp = (uint8_t)(handle + 1);
            socket->state = SOCKET_BOUND;
            return 0;
        }
        if (!sockaddr_read(a2, a3, &port, &ip)) return -EFAULT;
        uint32_t local_ip; net_get_config(&local_ip, 0, 0);
        if (ip && ip != local_ip) return -EADDRINUSE;
        socket->port = port; socket->state = SOCKET_BOUND;
        return 0;
    }
    if (number == 50) { /* listen */
        linux_socket_t *socket = socket_get(a1);
        if (!socket) return -EBADF;
        if (socket->is_local) {
            if (socket->state != SOCKET_BOUND || !socket->local_path[0]) return -EINVAL;
            socket->state = SOCKET_LISTENING;
            socket->is_server = 1;
            trace_local_path("listen", socket->local_path);
            return 0;
        }
        if (socket->net_udp) return -EOPNOTSUPP;
        if (!maios_ssh_server_context()) {
            if (!socket->net_tcp) { /* listen sem bind: porta escolhida pelo kernel */
                int handle = netsock_tcp_bind(0, 0);
                if (handle < 0) return handle;
                socket->net_tcp = (uint8_t)(handle + 1);
            }
            int error = netsock_tcp_listen(socket->net_tcp - 1, (uint32_t)a2);
            if (!error) socket->state = SOCKET_LISTENING;
            return error;
        }
        if (socket->state != SOCKET_BOUND || listening_socket >= 0 || active_socket >= 0 ||
            net_tcp_server_busy() || !net_tcp_listen_port_available(socket->port))
            return -EADDRINUSE;
        net_tcp_stream_server_begin(socket->port);
        socket->state = SOCKET_LISTENING; socket->is_server = 1;
        listening_socket = socket_index(a1);
        (void)a2; /* the current kernel backlog is fixed */
        return 0;
    }
    if (number == 43 || number == 288) { /* accept / accept4 */
        linux_socket_t *server = socket_get(a1);
        if (!server) return -EBADF;
        if (server->state != SOCKET_LISTENING) return -EINVAL;
        if (server->is_local) {
            for (;;) {
                uint32_t seen = io_event_generation();
                if (server->local_pending_count) break;
                if (server->nonblock) {
                    trace_local_eagain("accept local socket");
                    return -EAGAIN;
                }
                if (linux_signal_interrupted()) return -LINUX_ERESTARTSYS;
                io_event_wait(seen, scheduler_ticks() + 1u);
            }
            unsigned int peer = server->local_pending[server->local_pending_head];
            server->local_pending_head = (server->local_pending_head + 1u) % LOCAL_PENDING_MAX;
            --server->local_pending_count;
            trace_local_path("accept", server->local_path);
            int accepted = local_accept_fd(peer);
            if (accepted >= 0 && number == 288) {
                linux_socket_t *connection = socket_get((uint64_t)accepted);
                if (connection) connection->nonblock = (a4 & 0x800u) != 0;
            }
            return accepted;
        }
        if (server->net_tcp) return inet_accept(a1, a2, a3, number == 288 && (a4 & 0x800u));
        int fd = socket_allocate();
        if (fd < 0) return -EMFILE;
        int accepted = net_tcp_accept(server->port);
        if (accepted != 1) {
            (void)linux_socket_close((uint64_t)fd);
            return accepted < 0 ? -EINTR : -ETIMEDOUT;
        }
        linux_socket_t *connection = socket_get((uint64_t)fd);
        if (!connection) { (void)linux_socket_close((uint64_t)fd); return -EBADF; }
        connection->state = SOCKET_CONNECTED;
        connection->port = server->port;
        connection->is_server = 1;
        active_socket = socket_index((uint64_t)fd);
        if (a2) {
            if (!a3) { (void)linux_socket_close(fd); return -EFAULT; }
            uint32_t remote_ip; uint16_t remote_port;
            /* The TCP API exposes the peer details through the current connection. */
            net_tcp_peer(&remote_ip, &remote_port);
            connection->peer_address = remote_ip;
            connection->peer_port = remote_port;
            int copied = sockaddr_write(a2, a3, remote_port, remote_ip);
            if (copied) { (void)linux_socket_close(fd); return copied; }
        }
        return fd;
    }
    if (number == 42) { /* connect */
        linux_socket_t *socket = socket_get(a1);
        if (!socket) return -EBADF;
        if (socket->is_local) {
            char path[LOCAL_PATH_MAX] = {0};
            int error = sockaddr_un_read(a2, a3, path);
            if (error) return error;
            trace_local_path("connect", path);
            if (socket->state != SOCKET_CREATED) return -EISCONN;
            unsigned int listener = SOCKET_COUNT;
            for (unsigned int i = 0; i < SOCKET_COUNT; ++i)
                if (sockets[i].is_local && sockets[i].state == SOCKET_LISTENING &&
                    strcmp(sockets[i].local_path, path) == 0) { listener = i; break; }
            if (listener == SOCKET_COUNT) {
                trace_local_path("no listener for", path);
                return -ECONNREFUSED;
            }
            linux_socket_t *server = &sockets[listener];
            if (server->local_pending_count >= LOCAL_PENDING_MAX) return -EAGAIN;
            int peer = local_allocate_peer((unsigned int)socket_index(a1), socket->type);
            if (peer < 0) return -EMFILE;
            socket->state = SOCKET_CONNECTED;
            socket->local_peer = (uint8_t)peer;
            unsigned int tail = (server->local_pending_head + server->local_pending_count) %
                                LOCAL_PENDING_MAX;
            server->local_pending[tail] = (uint8_t)peer;
            ++server->local_pending_count;
            io_event_signal();
            trace_local_path("connected to", path);
            return 0;
        }
        if (socket->net_udp) {
            uint8_t family[2];
            if (a3 < 2 || !memory_copy_from_user(family, a2, sizeof(family))) return -EFAULT;
            if (family[0] == 0 && family[1] == 0) { /* AF_UNSPEC dissolves the association */
                netsock_udp_connect(socket->net_udp - 1, 0, 0);
                socket->state = SOCKET_CREATED;
                return 0;
            }
            uint16_t port; uint32_t ip;
            if (!sockaddr_read(a2, a3, &port, &ip)) return -EINVAL;
            if (!ip) ip = NETSOCK_LOOPBACK;
            netsock_udp_connect(socket->net_udp - 1, ip, port);
            socket->state = SOCKET_CONNECTED;
            socket->peer_address = ip;
            socket->peer_port = port;
            return 0;
        }
        if (socket->net_tcp) {
            int state = netsock_tcp_state(socket->net_tcp - 1);
            if (state == NETSOCK_CONNECTING) return -EALREADY;
            if (state == NETSOCK_CONNECTED || state == NETSOCK_LISTENING) return -EISCONN;
            if (state != NETSOCK_BOUND) {
                int error = netsock_tcp_take_error(socket->net_tcp - 1);
                return error ? -error : -ECONNREFUSED;
            }
        } else if (socket->state != SOCKET_CREATED) return -EISCONN;
        uint16_t port; uint32_t ip;
        if (!sockaddr_read(a2, a3, &port, &ip)) return -EINVAL;
        int handle = netsock_tcp_connect(socket->net_tcp - 1, ip, port);
        if (handle < 0) return handle;
        socket->net_tcp = (uint8_t)(handle + 1);
        socket->state = SOCKET_CONNECTED;
        socket->peer_address = ip;
        socket->peer_port = port;
        if (socket->nonblock) return -EINPROGRESS;
        for (;;) {
            uint32_t seen = io_event_generation();
            netsock_service();
            if (netsock_tcp_state(handle) != NETSOCK_CONNECTING) break;
            if (linux_signal_interrupted()) return -LINUX_EINTR;
            io_event_wait(seen, scheduler_ticks() + 1u);
        }
        if (netsock_tcp_state(handle) == NETSOCK_CONNECTED) return 0;
        int error = netsock_tcp_take_error(handle);
        return error ? -error : -ECONNREFUSED;
    }
    if (number == 44 || number == 46) { /* sendto / sendmsg (contiguous payload only) */
        if (number == 46) return linux_socket_message(a1, a2, 0, a3);
        linux_socket_t *socket = socket_get(a1);
        if (socket && (socket->net_tcp || socket->net_udp))
            return inet_send(socket, a2, a3, a4, socket->net_udp ? a5 : 0, a6);
        if (socket && socket->is_netlink) return netlink_send(socket, a2, a3);
        return linux_socket_write(a1, a2, a3);
    }
    if (number == 45 || number == 47) { /* recvfrom / recvmsg */
        if (number == 47) return linux_socket_message(a1, a2, 1, a3);
        linux_socket_t *socket = socket_get(a1);
        if (socket && (socket->net_tcp || socket->net_udp))
            return inet_receive(socket, a2, a3, a4, a5, a6);
        if (socket && socket->is_netlink) {
            linux_iovec_t vector = { a2, a3 };
            return netlink_receive(a1, &vector, 1, a4, 0);
        }
        return linux_socket_read(a1, a2, a3);
    }
    if (number == 51 || number == 52) { /* getsockname / getpeername */
        linux_socket_t *socket = socket_get(a1);
        if (!socket) return -EBADF;
        if (socket->is_netlink) {
            uint32_t name[3] = { AF_NETLINK, number == 51 ? socket->peer_address : 0, 0 }, length;
            if (!memory_copy_from_user(&length, a3, sizeof(length))) return -EFAULT;
            if (length > sizeof(name)) length = sizeof(name);
            if (!memory_copy_to_user(a2, name, length)) return -EFAULT;
            length = sizeof(name);
            return memory_copy_to_user(a3, &length, sizeof(length)) ? 0 : -EFAULT;
        }
        if (socket->net_tcp) {
            uint16_t local_port, remote_port; uint32_t local_ip, remote_ip;
            netsock_tcp_endpoints(socket->net_tcp - 1, &local_ip, &local_port, &remote_ip, &remote_port);
            if (number == 52) {
                if (netsock_tcp_state(socket->net_tcp - 1) != NETSOCK_CONNECTED) return -ENOTCONN;
                return sockaddr_write(a2, a3, remote_port, remote_ip);
            }
            return sockaddr_write(a2, a3, local_port, local_ip);
        }
        if (socket->net_udp) {
            if (number == 52) {
                if (socket->state != SOCKET_CONNECTED) return -ENOTCONN;
                return sockaddr_write(a2, a3, socket->peer_port, socket->peer_address);
            }
            uint32_t local_ip; uint16_t local_port;
            netsock_udp_local(socket->net_udp - 1, &local_ip, &local_port);
            return sockaddr_write(a2, a3, local_port, local_ip);
        }
        if (number == 52 && socket->state != SOCKET_CONNECTED) return -ENOTCONN;
        uint32_t ip = 0; uint16_t port = socket->port;
        if (number == 52) { ip = socket->peer_address; port = socket->peer_port; }
        else if (socket->is_server) ip = 0;
        else net_get_config(&ip, 0, 0);
        return sockaddr_write(a2, a3, port, ip);
    }
    if (number == 48) { /* shutdown */
        linux_socket_t *socket = socket_get(a1);
        if (!socket) return -EBADF;
        if (a2 > 2) return -EINVAL;
        if (socket->net_tcp) {
            int state = netsock_tcp_state(socket->net_tcp - 1);
            if (state == NETSOCK_BOUND || state == NETSOCK_CONNECTING) return -ENOTCONN;
            if (a2 != 1) netsock_tcp_shutdown_read(socket->net_tcp - 1);
            if (a2 != 0) netsock_tcp_shutdown_write(socket->net_tcp - 1);
            return 0;
        }
        if (socket->net_udp) return 0;
        if (socket->state != SOCKET_CONNECTED) return -ENOTSOCK;
        if (a2 != 0) return linux_socket_close(a1);
        return 0;
    }
    if (number == 54 || number == 55) { /* setsockopt / getsockopt */
        linux_socket_t *socket = socket_get(a1);
        if (!socket) return -EBADF;
        if (!socket->is_local) {
            /* AF_INET: options are accepted as hints; report what we model. */
            if (number == 54) return 0;
            if (!a4 || !a5) return -EFAULT;
            uint32_t length;
            if (!memory_copy_from_user(&length, a5, sizeof(length))) return -EFAULT;
            if (length < sizeof(int)) return -EINVAL;
            int value = 0;
            if (a2 == 1 && a3 == 4 && socket->net_tcp) /* SO_ERROR */
                value = netsock_tcp_take_error(socket->net_tcp - 1);
            else if (a2 == 1 && a3 == 3) value = socket->type ? socket->type : SOCK_STREAM;
            else if (a2 == 1 && (a3 == 7 || a3 == 8)) value = 65536; /* SO_SNDBUF / SO_RCVBUF */
            else if (a2 == 1 && a3 == 30) value = socket->state == SOCKET_LISTENING;
            else if (a2 == IPPROTO_TCP && a3 == 2) value = 1460; /* TCP_MAXSEG */
            if (!memory_copy_to_user(a4, &value, sizeof(value))) return -EFAULT;
            length = sizeof(value);
            return memory_copy_to_user(a5, &length, sizeof(length)) ? 0 : -EFAULT;
        }
        int supported = ((a2 == 1 && (a3 == 2 || a3 == 3 || a3 == 4 || a3 == 9 || a3 == 30)) ||
                         (a2 == IPPROTO_TCP && a3 == 1));
        if (socket->is_local && a2 == 1 &&
            (a3 == 7 || a3 == 8 || a3 == 16 || a3 == 17)) supported = 1;
        if (!supported) return -ENOPROTOOPT;
        if (number == 54) return 0; /* Reuse, keepalive and nodelay are best-effort no-ops. */
        if (!a4 || !a5) return -EFAULT;
        uint32_t length;
        if (!memory_copy_from_user(&length, a5, sizeof(length))) return -EFAULT;
        if (length < sizeof(int)) return -EINVAL;
        int value = 0;
        if (a2 == 1 && a3 == 3) value = socket->type;
        if (a2 == 1 && a3 == 30) value = socket->state == SOCKET_LISTENING;
        if (socket->is_local && a2 == 1 && (a3 == 7 || a3 == 8))
            value = LOCAL_SOCKET_BUFFER_SIZE; /* SO_SNDBUF / SO_RCVBUF */
        if (!memory_copy_to_user(a4, &value, sizeof(value))) return -EFAULT;
        length = sizeof(value);
        return memory_copy_to_user(a5, &length, sizeof(length)) ? 0 : -EFAULT;
    }
    if (number == 53) { /* socketpair */
        int family = (int)a1, type = (int)(a2 & 0xFu), protocol = (int)a3;
        if (family != AF_UNIX) return -EAFNOSUPPORT;
        if (protocol) return -EPROTONOSUPPORT;
        if (type != SOCK_STREAM && type != SOCK_SEQPACKET) return -EOPNOTSUPP;
        if (!a4) return -EFAULT;
        int first_fd = socket_allocate();
        if (first_fd < 0) return -EMFILE;
        int second_fd = socket_allocate();
        if (second_fd < 0) {
            (void)linux_socket_close((uint64_t)first_fd);
            return -EMFILE;
        }
        int first_index = socket_index((uint64_t)first_fd);
        int second_index = socket_index((uint64_t)second_fd);
        linux_socket_t *first = &sockets[first_index];
        linux_socket_t *second = &sockets[second_index];
        first->is_local = second->is_local = 1;
        first->state = second->state = SOCKET_CONNECTED;
        first->type = second->type = (uint8_t)type;
        first->nonblock = second->nonblock = (a2 & 0x800u) != 0;
        first->local_peer = (uint8_t)second_index;
        second->local_peer = (uint8_t)first_index;
        int descriptors[2] = { first_fd, second_fd };
        if (!memory_copy_to_user(a4, descriptors, sizeof(descriptors))) {
            (void)linux_socket_close((uint64_t)first_fd);
            (void)linux_socket_close((uint64_t)second_fd);
            return -EFAULT;
        }
        return 0;
    }
    return -38;
}
