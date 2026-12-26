/* Sockets TCP e UDP em 127.0.0.1 no maiOS: bind, listen, accept, poll, fim de
 * conexão e transferências grandes. Roda DENTRO do sistema (ver
 * tools/tests/guest_test.py), e também no Linux, que serve de referência.
 * Com "servidor PORTA", atende conexões de fora até receber "fim". */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int failures, checks;
#define CHECK(condition) do { ++checks; if (!(condition)) { ++failures; \
    printf("FALHOU %s:%d: %s (errno %d)\n", __func__, __LINE__, #condition, errno); } } while (0)
#define FAILS(call, error) CHECK((errno = 0, (call) < 0) && errno == (error))

static struct sockaddr_in at(const char *address, int port)
{
    struct sockaddr_in name = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port) };
    inet_pton(AF_INET, address, &name.sin_addr);
    return name;
}
static int bind_to(int fd, const char *address, int port)
{
    struct sockaddr_in name = at(address, port);
    return bind(fd, (struct sockaddr *)&name, sizeof(name));
}
static int connect_to(int fd, const char *address, int port)
{
    struct sockaddr_in name = at(address, port);
    return connect(fd, (struct sockaddr *)&name, sizeof(name));
}
static int port_of(int fd)
{
    struct sockaddr_in name;
    socklen_t size = sizeof(name);
    return getsockname(fd, (struct sockaddr *)&name, &size) ? -1 : ntohs(name.sin_port);
}
static int tcp(void) { return socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0); }
static int listener(int *port, int backlog)
{
    int fd = tcp(), one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    CHECK(bind_to(fd, "127.0.0.1", 0) == 0 && listen(fd, backlog) == 0);
    *port = port_of(fd);
    CHECK(*port > 0);
    return fd;
}
static short events(int fd, short wanted, int timeout)
{
    struct pollfd item = { .fd = fd, .events = wanted };
    return poll(&item, 1, timeout) < 0 ? -1 : item.revents;
}
static void pair(int ends[2])
{
    int port, server = listener(&port, 1);
    ends[0] = tcp();
    CHECK(connect_to(ends[0], "127.0.0.1", port) == 0);
    ends[1] = accept(server, NULL, NULL);
    CHECK(ends[1] >= 0 && close(server) == 0);
}

static void test_basic(void)
{
    int port, server = listener(&port, 8), client = tcp(), one = 0;
    char data[16];
    struct sockaddr_in name, own;
    socklen_t size = sizeof(name);
    CHECK(getsockname(server, (struct sockaddr *)&name, &size) == 0 && name.sin_addr.s_addr == htonl(INADDR_LOOPBACK));
    CHECK(events(server, POLLIN, 0) == 0);
    CHECK(connect_to(client, "127.0.0.1", port) == 0); /* antes do accept */
    CHECK(write(client, "cedo", 4) == 4);
    CHECK(events(server, POLLIN, 1000) == POLLIN);
    size = sizeof(name);
    int peer = accept4(server, (struct sockaddr *)&name, &size, SOCK_CLOEXEC);
    CHECK(peer >= 0 && size == sizeof(name) && name.sin_addr.s_addr == htonl(INADDR_LOOPBACK));
    size = sizeof(own);
    CHECK(getsockname(client, (struct sockaddr *)&own, &size) == 0 && own.sin_port == name.sin_port &&
          own.sin_addr.s_addr == name.sin_addr.s_addr);
    size = sizeof(own);
    CHECK(getpeername(client, (struct sockaddr *)&own, &size) == 0 && ntohs(own.sin_port) == port);
    CHECK(port_of(peer) == port && fcntl(peer, F_GETFD) == FD_CLOEXEC);
    CHECK(recv(peer, data, sizeof(data), MSG_PEEK) == 4 && read(peer, data, sizeof(data)) == 4 && !memcmp(data, "cedo", 4));
    CHECK(events(peer, POLLIN | POLLOUT, 0) == POLLOUT);
    CHECK(send(peer, "volta", 5, 0) == 5 && read(client, data, sizeof(data)) == 5 && !memcmp(data, "volta", 5));
    FAILS(recv(client, data, 1, MSG_DONTWAIT), EAGAIN);
    /* Fim em uma direção: a outra continua. */
    CHECK(shutdown(client, SHUT_WR) == 0 && read(peer, data, 1) == 0);
    CHECK(write(peer, "fim", 3) == 3 && read(client, data, sizeof(data)) == 3);
    CHECK(close(peer) == 0 && read(client, data, 1) == 0 && close(client) == 0);
    size = sizeof(one);
    CHECK(getsockopt(server, SOL_SOCKET, SO_ACCEPTCONN, &one, &size) == 0 && one == 1);
    CHECK(close(server) == 0);
}

static void test_errors(void)
{
    int port, server = listener(&port, 4), other = tcp();
    char byte;
    FAILS(bind_to(other, "127.0.0.1", port), EADDRINUSE);
    FAILS(bind_to(other, "0.0.0.0", port), EADDRINUSE);
    FAILS(bind_to(other, "8.8.8.8", port), EADDRNOTAVAIL);
    FAILS(accept(other, NULL, NULL), EINVAL);
    FAILS(read(other, &byte, 1), ENOTCONN);
    CHECK(fcntl(server, F_SETFL, O_NONBLOCK) == 0);
    FAILS(accept(server, NULL, NULL), EAGAIN);
    CHECK(close(server) == 0);
    FAILS(connect_to(other, "127.0.0.1", port), ECONNREFUSED);
    CHECK(close(other) == 0);
    /* Sem bloquear: o erro aparece no poll e no SO_ERROR. */
    other = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    int result = connect_to(other, "127.0.0.1", port), error = 0;
    CHECK(result < 0 && (errno == EINPROGRESS || errno == ECONNREFUSED));
    if (errno == EINPROGRESS) {
        socklen_t size = sizeof(error);
        CHECK(events(other, POLLOUT, 1000) & POLLERR);
        CHECK(getsockopt(other, SOL_SOCKET, SO_ERROR, &error, &size) == 0 && error == ECONNREFUSED);
    }
    close(other);
    /* A porta fica livre com conexões ainda abertas. */
    server = listener(&port, 4);
    int client = tcp();
    CHECK(connect_to(client, "127.0.0.1", port) == 0);
    int peer = accept(server, NULL, NULL), one = 1;
    close(server);
    server = tcp();
    setsockopt(server, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    CHECK(bind_to(server, "127.0.0.1", port) == 0 && listen(server, 1) == 0);
    CHECK(write(client, "x", 1) == 1 && read(peer, &byte, 1) == 1);
    close(client); close(peer); close(server);
}

static void test_reset(void)
{
    int ends[2], port;
    char byte;
    signal(SIGPIPE, SIG_IGN);
    pair(ends);
    CHECK(write(ends[0], "nao lido", 8) == 8 && close(ends[1]) == 0); /* fecha sem ler */
    CHECK(events(ends[0], POLLIN, 1000) & POLLERR);
    FAILS(read(ends[0], &byte, 1), ECONNRESET);
    FAILS(send(ends[0], "x", 1, 0), EPIPE);
    close(ends[0]);
    /* Quem está na fila cai junto com o servidor. */
    int server = listener(&port, 4), client = tcp();
    CHECK(connect_to(client, "127.0.0.1", port) == 0 && close(server) == 0);
    FAILS(read(client, &byte, 1), ECONNRESET);
    close(client);
    signal(SIGPIPE, SIG_DFL);
}

static void *shut(void *argument)
{
    usleep(100000);
    shutdown(*(int *)argument, SHUT_RDWR);
    return NULL;
}
static void test_shutdown(void)
{
    /* shutdown em outra thread acorda quem está em read e em accept. */
    int ends[2], port;
    char byte;
    pthread_t thread;
    pair(ends);
    pthread_create(&thread, NULL, shut, &ends[0]);
    CHECK(read(ends[0], &byte, 1) == 0 && read(ends[1], &byte, 1) == 0);
    pthread_join(thread, NULL);
    close(ends[0]); close(ends[1]);
    int server = listener(&port, 1);
    pthread_create(&thread, NULL, shut, &server);
    FAILS(accept(server, NULL, NULL), EINVAL);
    pthread_join(thread, NULL);
    close(server);
}

static void test_bulk(void)
{
    enum { TOTAL = 20 * 1024 * 1024, PIECE = 200000 };
    static unsigned char data[PIECE];
    int ends[2];
    pair(ends);
    struct timespec start, stop;
    clock_gettime(CLOCK_MONOTONIC, &start);
    pid_t child = fork();
    if (!child) {
        close(ends[0]);
        unsigned value = 0;
        for (long left = TOTAL; left > 0;) {
            size_t size = left < PIECE ? (size_t)left : PIECE;
            for (size_t i = 0; i < size; ++i) data[i] = (unsigned char)(value++ * 31u >> 3);
            if (write(ends[1], data, size) != (ssize_t)size) _exit(1); /* bloqueante: tudo de uma vez */
            left -= (long)size;
        }
        _exit(0);
    }
    close(ends[1]);
    long total = 0;
    unsigned value = 0, wrong = 0;
    for (;;) {
        ssize_t size = read(ends[0], data, sizeof(data));
        if (size <= 0) break;
        for (ssize_t i = 0; i < size; ++i) wrong += data[i] != (unsigned char)(value++ * 31u >> 3);
        total += size;
    }
    int status;
    clock_gettime(CLOCK_MONOTONIC, &stop);
    CHECK(waitpid(child, &status, 0) == child && status == 0 && total == TOTAL && !wrong);
    double seconds = (double)(stop.tv_sec - start.tv_sec) + (double)(stop.tv_nsec - start.tv_nsec) / 1e9;
    printf("20 MiB em %.2f s\n", seconds);
    close(ends[0]);
    /* Escritor sem bloqueio: para em EAGAIN e volta com POLLOUT. */
    pair(ends);
    CHECK(fcntl(ends[0], F_SETFL, O_NONBLOCK) == 0);
    long sent = 0;
    for (ssize_t size; (size = write(ends[0], data, sizeof(data))) > 0;) sent += size;
    CHECK(errno == EAGAIN && sent > 0 && events(ends[0], POLLOUT, 0) == 0);
    while (sent > 0) {
        ssize_t size = read(ends[1], data, sizeof(data));
        if (size <= 0) break;
        sent -= size;
    }
    CHECK(sent == 0 && events(ends[0], POLLOUT, 1000) == POLLOUT);
    close(ends[0]); close(ends[1]);
}

static void test_server(void)
{
    /* Servidor com epoll e clientes simultâneos em outro processo. */
    enum { CLIENTS = 20, ROUNDS = 10 };
    int port, server = listener(&port, 5);
    pid_t child = fork();
    if (!child) {
        int fds[CLIENTS];
        char text[32], back[32];
        close(server);
        for (int round = 0; round < ROUNDS; ++round) {
            for (int i = 0; i < CLIENTS; ++i) {
                fds[i] = tcp();
                if (connect_to(fds[i], "127.0.0.1", port)) _exit(1);
            }
            for (int i = CLIENTS - 1; i >= 0; --i) {
                int size = snprintf(text, sizeof(text), "cliente %d", i);
                if (write(fds[i], text, (size_t)size) != size) _exit(2);
                if (read(fds[i], back, sizeof(back)) != size || memcmp(text, back, (size_t)size)) _exit(3);
                close(fds[i]);
            }
        }
        _exit(0);
    }
    int epoll = epoll_create1(0), closed = 0;
    struct epoll_event event = { .events = EPOLLIN, .data.fd = server }, ready[1100];
    CHECK(fcntl(server, F_SETFL, O_NONBLOCK) == 0 && epoll_ctl(epoll, EPOLL_CTL_ADD, server, &event) == 0);
    while (closed < CLIENTS * ROUNDS) {
        int count = epoll_wait(epoll, ready, 1100, 10000);
        if (count <= 0) { CHECK(count > 0); break; }
        for (int i = 0; i < count; ++i) {
            char data[32];
            int fd = ready[i].data.fd;
            if (fd == server) {
                while ((fd = accept4(server, NULL, NULL, SOCK_NONBLOCK)) >= 0) {
                    event.data.fd = fd;
                    epoll_ctl(epoll, EPOLL_CTL_ADD, fd, &event);
                }
                continue;
            }
            ssize_t size = read(fd, data, sizeof(data));
            if (size > 0) { if (write(fd, data, (size_t)size) != size) CHECK(0); }
            else { close(fd); ++closed; }
        }
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && status == 0);
    close(server);
    /* EPOLLONESHOT avisa uma vez até o EPOLL_CTL_MOD; fechar tira do epoll. */
    int ends[2];
    pair(ends);
    event = (struct epoll_event){ .events = EPOLLIN | EPOLLONESHOT, .data.fd = ends[0] };
    CHECK(epoll_ctl(epoll, EPOLL_CTL_ADD, ends[0], &event) == 0 && write(ends[1], "x", 1) == 1);
    CHECK(epoll_wait(epoll, ready, 8, 1000) == 1 && epoll_wait(epoll, ready, 8, 20) == 0);
    CHECK(epoll_ctl(epoll, EPOLL_CTL_MOD, ends[0], &event) == 0 && epoll_wait(epoll, ready, 8, 1000) == 1);
    event.events = EPOLLIN;
    CHECK(epoll_ctl(epoll, EPOLL_CTL_MOD, ends[0], &event) == 0 && close(ends[0]) == 0);
    CHECK(epoll_wait(epoll, ready, 8, 20) == 0);
    close(ends[1]); close(epoll);
}

static void test_udp(void)
{
    int one = socket(AF_INET, SOCK_DGRAM, 0), two = socket(AF_INET, SOCK_DGRAM, 0);
    char data[2000] = "";
    struct sockaddr_in name;
    socklen_t size = sizeof(name);
    CHECK(bind_to(one, "127.0.0.1", 0) == 0 && port_of(one) > 0);
    FAILS(bind_to(two, "127.0.0.1", port_of(one)), EADDRINUSE);
    name = at("127.0.0.1", port_of(one));
    CHECK(sendto(two, "ola", 3, 0, (struct sockaddr *)&name, size) == 3);
    CHECK(events(one, POLLIN, 1000) == POLLIN);
    CHECK(recvfrom(one, data, sizeof(data), 0, (struct sockaddr *)&name, &size) == 3 && !memcmp(data, "ola", 3));
    CHECK(name.sin_addr.s_addr == htonl(INADDR_LOOPBACK));
    CHECK(sendto(one, "oi", 2, 0, (struct sockaddr *)&name, size) == 2 && read(two, data, sizeof(data)) == 2);
    /* Ligado a si mesmo, como faz o PostgreSQL. */
    size = sizeof(name);
    CHECK(getsockname(one, (struct sockaddr *)&name, &size) == 0 && connect(one, (struct sockaddr *)&name, size) == 0);
    CHECK(send(one, "eu", 2, 0) == 2 && recv(one, data, sizeof(data), 0) == 2);
    close(one); close(two);
}

static void test_interfaces(void)
{
    struct ifaddrs *list = NULL;
    int loopback = 0;
    CHECK(getifaddrs(&list) == 0);
    for (struct ifaddrs *item = list; item; item = item->ifa_next)
        if (item->ifa_addr && item->ifa_addr->sa_family == AF_INET && !strcmp(item->ifa_name, "lo") &&
            ((struct sockaddr_in *)item->ifa_addr)->sin_addr.s_addr == htonl(INADDR_LOOPBACK) &&
            ((struct sockaddr_in *)item->ifa_netmask)->sin_addr.s_addr == htonl(0xff000000)) ++loopback;
    CHECK(loopback == 1);
    freeifaddrs(list);
}

/* Eco em todas as interfaces: o hospedeiro abre várias conexões ao mesmo tempo. */
static int serve(int port)
{
    static char data[65536];
    struct pollfd items[33];
    int count = 1, one = 1, end = 0;
    items[0] = (struct pollfd){ .fd = tcp(), .events = POLLIN };
    setsockopt(items[0].fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    if (bind_to(items[0].fd, "0.0.0.0", port) || listen(items[0].fd, 16)) { perror("servidor"); return 1; }
    puts("SERVIDOR pronto");
    while (!end) {
        if (poll(items, (nfds_t)count, 30000) <= 0) return 1;
        if ((items[0].revents & POLLIN) && count < 33) {
            int fd = accept(items[0].fd, NULL, NULL);
            if (fd >= 0) items[count++] = (struct pollfd){ .fd = fd, .events = POLLIN };
        }
        for (int i = count - 1; i > 0; --i) {
            if (!items[i].revents) continue;
            ssize_t size = read(items[i].fd, data, sizeof(data));
            if (size == 3 && !memcmp(data, "fim", 3)) end = 1;
            if (size > 0 && write(items[i].fd, data, (size_t)size) == size) continue;
            close(items[i].fd);
            items[i] = items[--count];
        }
    }
    puts("SERVIDOR encerrado");
    return 0;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc > 2) return serve(atoi(argv[2]));
    static const struct { const char *name; void (*run)(void); } tests[] = {
        { "basico", test_basic }, { "erros", test_errors }, { "reset", test_reset },
        { "shutdown", test_shutdown }, { "volume", test_bulk }, { "servidor", test_server },
        { "udp", test_udp }, { "interfaces", test_interfaces },
    };
    for (unsigned i = 0; i < sizeof(tests) / sizeof(tests[0]); ++i) {
        int before = failures;
        printf("teste %s\n", tests[i].name);
        tests[i].run();
        printf("teste %s: %s\n", tests[i].name, failures == before ? "ok" : "FALHOU");
    }
    printf("REDE: %d falhas em %d verificacoes\n", failures, checks);
    return failures != 0;
}
