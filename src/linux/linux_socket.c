#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "linux_socket.h"
#include "linux_memfd.h"
#include "memory.h"
#include "net.h"
#include "scheduler.h"

#define SOCKET_FD_FIRST 64
#define SOCKET_FD_LIMIT 128
#define SOCKET_COUNT 96
#define LOCAL_SOCKET_BUFFER_SIZE 16384u
#define LOCAL_PATH_MAX 108u
#define LOCAL_PENDING_MAX 8u
#define AF_UNIX 1
#define AF_INET 2
#define SOCK_STREAM 1
#define SOCK_SEQPACKET 5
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

extern void maios_linux_console_write(const char *text, size_t length);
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
    maios_linux_console_write("maiOS Linux socket: ", 20);
    maios_linux_console_write(action, length);
    maios_linux_console_write(" fd=0x", 6);
    static const char digits[] = "0123456789abcdef";
    char value[16];
    for (unsigned int i = 0; i < 16; ++i)
        value[15u - i] = digits[(fd >> (i * 4u)) & 0xfu];
    maios_linux_console_write(value, sizeof(value));
    maios_linux_console_write(" bytes=0x", 9);
    for (unsigned int i = 0; i < 16; ++i)
        value[15u - i] = digits[(count >> (i * 4u)) & 0xfu];
    maios_linux_console_write(value, sizeof(value));
    if (preview) {
        maios_linux_console_write(" data=", 6);
        unsigned int preview_length = count < 12 ? (unsigned int)count : 12;
        for (unsigned int i = 0; i < preview_length; ++i) {
            char byte[2] = { digits[preview[i] >> 4], digits[preview[i] & 0xfu] };
            maios_linux_console_write(byte, sizeof(byte));
        }
    }
    maios_linux_console_write("\n", 1);
    ++socket_data_trace_count;
}

static void trace_local_path(const char *action, const char *path)
{
    if (socket_path_trace_count >= 24) return;
    size_t action_length = 0, path_length = 0;
    while (action[action_length]) ++action_length;
    while (path[path_length]) ++path_length;
    maios_linux_console_write("maiOS Linux socket: ", 20);
    maios_linux_console_write(action, action_length);
    maios_linux_console_write(" ", 1);
    maios_linux_console_write(path, path_length);
    maios_linux_console_write("\n", 1);
    ++socket_path_trace_count;
}

static void trace_local_eagain(const char *where)
{
    if (socket_eagain_trace_count >= 16) return;
    size_t length = 0;
    while (where[length]) ++length;
    maios_linux_console_write("maiOS Linux socket: ", 20);
    maios_linux_console_write(where, length);
    maios_linux_console_write(" returned EAGAIN\n", 17);
    ++socket_eagain_trace_count;
}

enum { SOCKET_FREE, SOCKET_CREATED, SOCKET_BOUND, SOCKET_LISTENING, SOCKET_CONNECTED };

typedef struct {
    uint16_t port;
    uint16_t peer_port;
    uint32_t peer_address;
    uint8_t state, is_server, is_local, type, local_peer, peer_closed, nonblock;
    uint16_t local_head, local_size;
    char local_path[LOCAL_PATH_MAX];
    uint8_t local_pending[LOCAL_PENDING_MAX], local_pending_head, local_pending_count;
    uint8_t local_buffer[LOCAL_SOCKET_BUFFER_SIZE];
    uint64_t ancillary_fds[8];
    uint8_t ancillary_head, ancillary_count;
} linux_socket_t;

static linux_socket_t sockets[SOCKET_COUNT];
/* Descriptor value -> resource index plus one, private to each process task. */
static uint8_t task_fd_socket[MAIOS_TASK_LIMIT][SOCKET_FD_LIMIT];
static uint16_t socket_references[SOCKET_COUNT];
static int active_socket = -1;
static int listening_socket = -1;

static const uint64_t socket_right_flag = 1ull << 63;
static int socket_release_transport(unsigned int index);

static void release_right(uint64_t right)
{
    if (!(right & socket_right_flag)) {
        (void)linux_memfd_close(right);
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
        socket->ancillary_head = (socket->ancillary_head + 1u) % 8u;
        --socket->ancillary_count;
        release_right(fd);
    }
}

static int socket_release_transport(unsigned int index)
{
    linux_socket_t *socket = &sockets[index];
    int result = 1;
    if (socket->is_local) {
        if (socket->local_peer < SOCKET_COUNT &&
            sockets[socket->local_peer].state != SOCKET_FREE)
            sockets[socket->local_peer].peer_closed = 1;
    } else if (socket->state == SOCKET_CONNECTED && active_socket == (int)index) {
        result = net_tcp_close();
        active_socket = -1;
    }
    if (socket->state == SOCKET_LISTENING && listening_socket == (int)index) {
        net_tcp_server_end();
        listening_socket = -1;
    }
    socket_release_rights(socket);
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

static int socket_allocate(void)
{
    unsigned int task = task_linux_files_group(task_current_id());
    if (task >= MAIOS_TASK_LIMIT) return -1;
    for (int i = 0; i < SOCKET_COUNT; ++i) {
        if (sockets[i].state == SOCKET_FREE) {
            uint64_t fd;
            for (fd = SOCKET_FD_FIRST; fd < SOCKET_FD_LIMIT; ++fd)
                if (!task_fd_socket[task][fd]) break;
            if (fd == SOCKET_FD_LIMIT) return -1;
            sockets[i] = (linux_socket_t){0};
            sockets[i].state = SOCKET_CREATED;
            sockets[i].type = SOCK_STREAM;
            sockets[i].local_peer = UINT8_MAX;
            task_fd_socket[task][fd] = (uint8_t)(i + 1);
            socket_references[i] = 1;
            return (int)fd;
        }
    }
    return -1;
}

static int sockaddr_read(uint64_t address, uint64_t length, uint16_t *port,
                         uint32_t *ip)
{
    uint8_t data[16];
    if (length < sizeof(data) || !memory_copy_from_user(data, address, sizeof(data))) return 0;
    if (((uint16_t)data[0] | ((uint16_t)data[1] << 8)) != AF_INET) return 0;
    *port = (uint16_t)((uint16_t)data[2] << 8 | data[3]);
    *ip = (uint32_t)data[4] << 24 | (uint32_t)data[5] << 16 |
          (uint32_t)data[6] << 8 | data[7];
    return *port != 0;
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
    uint64_t fd;
    for (fd = SOCKET_FD_FIRST; fd < SOCKET_FD_LIMIT; ++fd)
        if (!task_fd_socket[task][fd]) break;
    if (fd == SOCKET_FD_LIMIT) return -EMFILE;
    task_fd_socket[task][fd] = (uint8_t)(socket_index_value + 1u);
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
    for (int i = 0; i < SOCKET_COUNT; ++i) {
        socket_release_rights(&sockets[i]);
        sockets[i] = (linux_socket_t){0};
    }
    for (unsigned int task = 0; task < MAIOS_TASK_LIMIT; ++task)
        for (unsigned int fd = 0; fd < SOCKET_FD_LIMIT; ++fd)
            task_fd_socket[task][fd] = 0;
    for (unsigned int i = 0; i < SOCKET_COUNT; ++i) socket_references[i] = 0;
    active_socket = listening_socket = -1;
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

int linux_socket_read_ready(uint64_t fd)
{
    linux_socket_t *socket = socket_get(fd);
    if (!socket) return 0;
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
    if (!socket->is_local) return socket->state == SOCKET_CONNECTED;
    if (socket->state != SOCKET_CONNECTED || socket->peer_closed || socket->local_peer >= SOCKET_COUNT)
        return 0;
    linux_socket_t *peer = &sockets[socket->local_peer];
    return peer->state != SOCKET_FREE && peer->local_size < LOCAL_SOCKET_BUFFER_SIZE;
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
        int was_connected = socket->state == SOCKET_CONNECTED && active_socket == index;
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
    uint64_t candidate = minimum < SOCKET_FD_FIRST ? SOCKET_FD_FIRST : minimum;
    while (candidate < SOCKET_FD_LIMIT && task_fd_socket[task][candidate]) ++candidate;
    if (candidate >= SOCKET_FD_LIMIT) return -EMFILE;
    int index = socket_index(fd);
    if (socket_references[index] == UINT16_MAX) return -EMFILE;
    task_fd_socket[task][candidate] = (uint8_t)(index + 1);
    ++socket_references[index];
    return (int64_t)candidate;
}

int64_t linux_socket_dup_to(uint64_t fd, uint64_t target)
{
    linux_socket_t *socket = socket_get(fd);
    if (!socket) return -EBADF;
    if (target >= SOCKET_FD_LIMIT || (target >= 3 && target < SOCKET_FD_FIRST))
        return -EBADF;
    if (fd == target) return (int64_t)fd;
    int index = socket_index(fd);
    if (socket_references[index] == UINT16_MAX) return -EMFILE;
    unsigned int task = task_linux_files_group(task_current_id());
    if (task_fd_socket[task][target])
        (void)linux_socket_close(target);
    task_fd_socket[task][target] = (uint8_t)(index + 1);
    ++socket_references[index];
    return (int64_t)target;
}

int64_t linux_socket_getfl(uint64_t fd)
{
    linux_socket_t *socket = socket_get(fd);
    return socket ? (int64_t)(socket->nonblock ? 0x800u : 0u) : -EBADF;
}

int64_t linux_socket_setfl(uint64_t fd, uint64_t flags)
{
    linux_socket_t *socket = socket_get(fd);
    if (!socket) return -EBADF;
    socket->nonblock = (flags & 0x800u) != 0;
    return 0;
}

int64_t linux_socket_read(uint64_t fd, uint64_t buffer, uint64_t count)
{
    linux_socket_t *socket = socket_get(fd);
    if (!socket) return -EBADF;
    if (socket->is_local) {
        if (!count) return 0;
        while (!socket->local_size && !socket->peer_closed) {
            if (socket->nonblock) {
                trace_local_eagain("recv local socket");
                return -EAGAIN;
            }
            task_yield();
        }
        if (!socket->local_size) return 0;
        uint64_t length = count < socket->local_size ? count : socket->local_size;
        trace_local_data("local recv data", fd, length,
                         socket->local_buffer + socket->local_head);
        uint64_t first = LOCAL_SOCKET_BUFFER_SIZE - socket->local_head;
        if (first > length) first = length;
        if (!memory_copy_to_user(buffer, socket->local_buffer + socket->local_head,
                                 (size_t)first) ||
            (first < length && !memory_copy_to_user(buffer + first,
                socket->local_buffer, (size_t)(length - first)))) return -EFAULT;
        socket->local_head = (uint16_t)((socket->local_head + length) %
                                        LOCAL_SOCKET_BUFFER_SIZE);
        socket->local_size = (uint16_t)(socket->local_size - length);
        return (int64_t)length;
    }
    if (socket->state != SOCKET_CONNECTED || active_socket != socket_index(fd))
        return -ENOTSOCK;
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

int64_t linux_socket_write(uint64_t fd, uint64_t buffer, uint64_t count)
{
    linux_socket_t *socket = socket_get(fd);
    if (!socket) return -EBADF;
    if (socket->is_local) {
        if (!count) return 0;
        if (socket->peer_closed || socket->local_peer >= SOCKET_COUNT ||
            sockets[socket->local_peer].state == SOCKET_FREE) return -EPIPE;
        linux_socket_t *peer = &sockets[socket->local_peer];
        uint32_t available = LOCAL_SOCKET_BUFFER_SIZE - peer->local_size;
        if (!available) return -EAGAIN;
        uint64_t length = count < available ? count : available;
        uint16_t tail = (uint16_t)((peer->local_head + peer->local_size) %
                                   LOCAL_SOCKET_BUFFER_SIZE);
        uint64_t first = LOCAL_SOCKET_BUFFER_SIZE - tail;
        if (first > length) first = length;
        if (!memory_copy_from_user(peer->local_buffer + tail, buffer, (size_t)first) ||
            (first < length && !memory_copy_from_user(peer->local_buffer,
                buffer + first, (size_t)(length - first)))) return -EFAULT;
        trace_local_data("local send data", fd, length, peer->local_buffer + tail);
        peer->local_size = (uint16_t)(peer->local_size + length);
        return (int64_t)length;
    }
    if (socket->state != SOCKET_CONNECTED || active_socket != socket_index(fd))
        return -ENOTSOCK;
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

static int64_t linux_socket_message(uint64_t fd, uint64_t address, int receive,
                                    uint64_t flags)
{
    linux_socket_t *socket = socket_get(fd);
    if (!socket) return -EBADF;
    linux_msghdr_t message;
    if (!memory_copy_from_user(&message, address, sizeof(message))) return -EFAULT;
    if (message.vector_count > 16 || (!receive && message.control_length > 256)) return -EINVAL;
    linux_iovec_t vectors[16];
    if (message.vector_count && !memory_copy_from_user(vectors, message.vectors,
            (size_t)message.vector_count * sizeof(vectors[0]))) return -EFAULT;
    uint64_t rights[8]; unsigned int right_count = 0;
    if (!receive && message.control_length) {
        uint8_t control[256];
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
                ((length - 16u) & 3u) || (length - 16u) / 4u > 8u - right_count) {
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
                    int64_t queued_fd = index >= 0 ? -EMFILE : linux_memfd_dup_min(passed, 0);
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
        if (socket->local_peer >= SOCKET_COUNT ||
            right_count > 8u - sockets[socket->local_peer].ancillary_count) {
            for (unsigned int i = 0; i < right_count; ++i) release_right(rights[i]);
            return -EAGAIN;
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
                unsigned int slot = (peer->ancillary_head + peer->ancillary_count) % 8u;
                peer->ancillary_fds[slot] = rights[i]; ++peer->ancillary_count;
            }
        } else for (unsigned int i = 0; i < right_count; ++i) release_right(rights[i]);
        return result;
    }
    if (result < 0) return result;
    socket = socket_get(fd);
    uint64_t count = socket && socket->is_local ? socket->ancillary_count : 0;
    uint64_t capacity = message.control_length >= 16
        ? (message.control_length - 16u) / sizeof(uint32_t) : 0;
    uint32_t received[8];
    uint64_t copied = 0;
    for (uint64_t i = 0; i < count; ++i) {
        uint64_t right = socket->ancillary_fds[socket->ancillary_head];
        socket->ancillary_head = (socket->ancillary_head + 1u) % 8u;
        --socket->ancillary_count;
        if (copied == capacity) {
            release_right(right);
            continue;
        }
        if (right & socket_right_flag) {
            int new_fd = local_accept_fd((unsigned int)(right & ~socket_right_flag));
            release_right(right);
            if (new_fd < 0) continue;
            right = (uint64_t)new_fd;
        }
        received[copied++] = (uint32_t)right;
    }
    uint8_t control[256] = {0};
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
    if (count > copied) message.flags |= 0x8u; /* MSG_CTRUNC */
    message.name_length = 0;
    if (!memory_copy_to_user(address, &message, sizeof(message))) return -EFAULT;
    return result;
}

int64_t linux_socket_syscall(uint64_t number, uint64_t a1, uint64_t a2,
                             uint64_t a3, uint64_t a4, uint64_t a5,
                             uint64_t a6)
{
    (void)a6;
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
        if (family != AF_INET) return -EAFNOSUPPORT;
        if (type != SOCK_STREAM) return -EOPNOTSUPP;
        if (protocol && protocol != IPPROTO_TCP) return -EPROTONOSUPPORT;
        int fd = socket_allocate();
        return fd < 0 ? -EMFILE : fd;
    }
    if (number == 49) { /* bind */
        linux_socket_t *socket = socket_get(a1);
        if (!socket) return -EBADF;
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
            while (!server->local_pending_count) {
                if (server->nonblock) {
                    trace_local_eagain("accept local socket");
                    return -EAGAIN;
                }
                task_yield();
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
            trace_local_path("connected to", path);
            return 0;
        }
        if (socket->state != SOCKET_CREATED || active_socket >= 0 || listening_socket >= 0 ||
            net_tcp_server_busy())
            return -EADDRINUSE;
        uint16_t port; uint32_t ip;
        if (!sockaddr_read(a2, a3, &port, &ip)) return -EFAULT;
        if (!net_tcp_connect(ip, port)) return -ETIMEDOUT;
        socket->state = SOCKET_CONNECTED;
        socket->peer_address = ip;
        socket->peer_port = port;
        active_socket = socket_index(a1);
        return 0;
    }
    if (number == 44 || number == 46) { /* sendto / sendmsg (contiguous payload only) */
        (void)a4; (void)a5;
        if (number == 46) return linux_socket_message(a1, a2, 0, a3);
        return linux_socket_write(a1, a2, a3);
    }
    if (number == 45 || number == 47) { /* recvfrom / recvmsg */
        (void)a4; (void)a5;
        if (number == 47) return linux_socket_message(a1, a2, 1, a3);
        return linux_socket_read(a1, a2, a3);
    }
    if (number == 51 || number == 52) { /* getsockname / getpeername */
        linux_socket_t *socket = socket_get(a1);
        if (!socket) return -EBADF;
        if (number == 52 && socket->state != SOCKET_CONNECTED) return -ENOTSOCK;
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
        if (socket->state != SOCKET_CONNECTED) return -ENOTSOCK;
        if (a2 != 0) return linux_socket_close(a1);
        return 0;
    }
    if (number == 54 || number == 55) { /* setsockopt / getsockopt */
        linux_socket_t *socket = socket_get(a1);
        if (!socket) return -EBADF;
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
