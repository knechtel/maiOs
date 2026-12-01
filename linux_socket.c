#include <stddef.h>
#include <stdint.h>
#include "linux_socket.h"
#include "memory.h"
#include "net.h"
#include "scheduler.h"

#define SOCKET_FD_FIRST 64
#define SOCKET_FD_LIMIT 128
#define SOCKET_COUNT 4
#define LINUX_TASK_LIMIT 8
#define AF_INET 2
#define SOCK_STREAM 1
#define IPPROTO_TCP 6
#define EACCES 13
#define EADDRINUSE 98
#define EAFNOSUPPORT 97
#define EAGAIN 11
#define EBADF 9
#define EFAULT 14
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

enum { SOCKET_FREE, SOCKET_CREATED, SOCKET_BOUND, SOCKET_LISTENING, SOCKET_CONNECTED };

typedef struct {
    uint16_t port;
    uint16_t peer_port;
    uint32_t peer_address;
    uint8_t state;
    uint8_t is_server;
} linux_socket_t;

static linux_socket_t sockets[SOCKET_COUNT];
/* Descriptor value -> resource index plus one, private to each process task. */
static uint8_t task_fd_socket[LINUX_TASK_LIMIT][SOCKET_FD_LIMIT];
static uint16_t socket_references[SOCKET_COUNT];
static int active_socket = -1;
static int listening_socket = -1;

static int socket_release_transport(unsigned int index)
{
    linux_socket_t *socket = &sockets[index];
    int result = 1;
    if (socket->state == SOCKET_CONNECTED && active_socket == (int)index) {
        result = net_tcp_close();
        active_socket = -1;
    }
    if (socket->state == SOCKET_LISTENING && listening_socket == (int)index) {
        net_tcp_server_end();
        listening_socket = -1;
    }
    *socket = (linux_socket_t){0};
    return result;
}

static linux_socket_t *socket_get(uint64_t fd)
{
    if (fd >= SOCKET_FD_LIMIT) return 0;
    unsigned int task = task_current_id();
    if (task >= LINUX_TASK_LIMIT || !task_fd_socket[task][fd]) return 0;
    unsigned int index = (unsigned int)task_fd_socket[task][fd] - 1u;
    linux_socket_t *socket = &sockets[index];
    return socket->state != SOCKET_FREE ? socket : 0;
}

static int socket_index(uint64_t fd)
{
    if (fd >= SOCKET_FD_LIMIT) return -1;
    unsigned int task = task_current_id();
    if (task >= LINUX_TASK_LIMIT || !task_fd_socket[task][fd]) return -1;
    return (int)task_fd_socket[task][fd] - 1;
}

static int socket_allocate(void)
{
    unsigned int task = task_current_id();
    if (task >= LINUX_TASK_LIMIT) return -1;
    for (int i = 0; i < SOCKET_COUNT; ++i) {
        if (sockets[i].state == SOCKET_FREE) {
            uint64_t fd;
            for (fd = SOCKET_FD_FIRST; fd < SOCKET_FD_LIMIT; ++fd)
                if (!task_fd_socket[task][fd]) break;
            if (fd == SOCKET_FD_LIMIT) return -1;
            sockets[i] = (linux_socket_t){0};
            sockets[i].state = SOCKET_CREATED;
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
    if (listening_socket >= 0) net_tcp_server_end();
    else if (active_socket >= 0) (void)net_tcp_close();
    for (int i = 0; i < SOCKET_COUNT; ++i) sockets[i] = (linux_socket_t){0};
    for (unsigned int task = 0; task < LINUX_TASK_LIMIT; ++task)
        for (unsigned int fd = 0; fd < SOCKET_FD_LIMIT; ++fd)
            task_fd_socket[task][fd] = 0;
    for (unsigned int i = 0; i < SOCKET_COUNT; ++i) socket_references[i] = 0;
    active_socket = listening_socket = -1;
}

void linux_socket_process_fork(unsigned int parent_task, unsigned int child_task)
{
    if (parent_task >= LINUX_TASK_LIMIT || child_task >= LINUX_TASK_LIMIT) return;
    for (unsigned int fd = 0; fd < SOCKET_FD_LIMIT; ++fd) {
        uint8_t resource = task_fd_socket[parent_task][fd];
        task_fd_socket[child_task][fd] = resource;
        if (resource && socket_references[resource - 1u] != UINT16_MAX)
            ++socket_references[resource - 1u];
    }
}

void linux_socket_process_exit(unsigned int task)
{
    if (task >= LINUX_TASK_LIMIT) return;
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

int64_t linux_socket_close(uint64_t fd)
{
    linux_socket_t *socket = socket_get(fd);
    if (!socket) return -EBADF;
    int index = socket_index(fd);
    if (index < 0) return -EBADF;
    unsigned int task = task_current_id();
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
    unsigned int task = task_current_id();
    if (task >= LINUX_TASK_LIMIT) return -EBADF;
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
    if (task_fd_socket[task_current_id()][target])
        (void)linux_socket_close(target);
    task_fd_socket[task_current_id()][target] = (uint8_t)(index + 1);
    ++socket_references[index];
    return (int64_t)target;
}

int64_t linux_socket_read(uint64_t fd, uint64_t buffer, uint64_t count)
{
    linux_socket_t *socket = socket_get(fd);
    if (!socket) return -EBADF;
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

int64_t linux_socket_syscall(uint64_t number, uint64_t a1, uint64_t a2,
                             uint64_t a3, uint64_t a4, uint64_t a5,
                             uint64_t a6)
{
    (void)a6;
    if (number == 41) { /* socket */
        int family = (int)a1, type = (int)(a2 & 0xFu), protocol = (int)a3;
        if (family != AF_INET) return -EAFNOSUPPORT;
        if (type != SOCK_STREAM) return -EOPNOTSUPP;
        if (protocol && protocol != IPPROTO_TCP) return -EPROTONOSUPPORT;
        int fd = socket_allocate();
        return fd < 0 ? -EMFILE : fd;
    }
    if (number == 49) { /* bind */
        linux_socket_t *socket = socket_get(a1);
        if (!socket) return -EBADF;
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
        if (number == 46) return -EOPNOTSUPP;
        return linux_socket_write(a1, a2, a3);
    }
    if (number == 45 || number == 47) { /* recvfrom / recvmsg */
        (void)a4; (void)a5;
        if (number == 47) return -EOPNOTSUPP;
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
        if (!supported) return -ENOPROTOOPT;
        if (number == 54) return 0; /* Reuse, keepalive and nodelay are best-effort no-ops. */
        if (!a4 || !a5) return -EFAULT;
        uint32_t length;
        if (!memory_copy_from_user(&length, a5, sizeof(length))) return -EFAULT;
        if (length < sizeof(int)) return -EINVAL;
        int value = 0;
        if (a2 == 1 && a3 == 3) value = SOCK_STREAM;
        if (a2 == 1 && a3 == 30) value = socket->state == SOCKET_LISTENING;
        if (!memory_copy_to_user(a4, &value, sizeof(value))) return -EFAULT;
        length = sizeof(value);
        return memory_copy_to_user(a5, &length, sizeof(length)) ? 0 : -EFAULT;
    }
    if (number == 53) return -EOPNOTSUPP; /* socketpair */
    return -38;
}
