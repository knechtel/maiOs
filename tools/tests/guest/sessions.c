/* Várias sessões no desktop: cada papel roda num terminal (guest_test.py os abre)
 * e anota em /tmp/sessoes o que viu. No fim, no modo texto, "resultado" confere as
 * anotações: por isso o /tmp também precisa durar mais que os programas. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#define NOTES "/tmp/sessoes"
#define SOCKET "/tmp/sessoes.sock"
enum { PORT = 7100 };

static volatile sig_atomic_t caught;
static void on_signal(int number) { caught = number; }

static void note(const char *text)
{
    int fd = open(NOTES, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd < 0 || write(fd, text, strlen(text)) < 0 || write(fd, "\n", 1) < 0) perror(NOTES);
    close(fd);
}

static void note_terminal(const char *role)
{
    char text[128];
    struct stat by_name, by_fd;
    struct winsize size = {0};
    const char *name = ttyname(0);
    int same = name && !stat(name, &by_name) && !fstat(0, &by_fd) && by_name.st_rdev == by_fd.st_rdev;
    ioctl(0, TIOCGWINSZ, &size);
    snprintf(text, sizeof(text), "%s terminal %s %s %s %s", role, name ? name : "?", same ? "certo" : "errado",
             tcgetpgrp(0) == getpgrp() && getsid(0) == getpid() ? "lider" : "sem-controle",
             size.ws_row && size.ws_col ? "com-tamanho" : "sem-tamanho");
    note(text);
}

static int inet_endpoint(struct sockaddr_in *address)
{
    *address = (struct sockaddr_in){ .sin_family = AF_INET, .sin_port = htons(PORT),
                                     .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    return socket(AF_INET, SOCK_STREAM, 0);
}

static int unix_endpoint(struct sockaddr_un *address)
{
    *address = (struct sockaddr_un){ .sun_family = AF_UNIX, .sun_path = SOCKET };
    return socket(AF_UNIX, SOCK_STREAM, 0);
}

/* Responde o próprio pid a cada conexão, até o Ctrl+C. */
static int server(void)
{
    struct sockaddr_in in;
    struct sockaddr_un un;
    struct pollfd fds[2] = { { .fd = inet_endpoint(&in), .events = POLLIN }, { .fd = unix_endpoint(&un), .events = POLLIN } };
    note_terminal("servidor");
    if (bind(fds[0].fd, (struct sockaddr *)&in, sizeof(in)) || listen(fds[0].fd, 4) ||
        bind(fds[1].fd, (struct sockaddr *)&un, sizeof(un)) || listen(fds[1].fd, 4)) {
        perror("servidor");
        return 1;
    }
    note("servidor pronto");
    while (!caught) {
        if (poll(fds, 2, -1) < 0) continue;
        for (int i = 0; i < 2; ++i) {
            if (!(fds[i].revents & POLLIN)) continue;
            int client = accept(fds[i].fd, 0, 0), pid = getpid();
            if (write(client, &pid, sizeof(pid)) != sizeof(pid)) perror("write");
            close(client);
        }
    }
    note(caught == SIGINT ? "servidor SIGINT" : "servidor outro sinal");
    return 0;
}

static int ask(int fd, const struct sockaddr *address, socklen_t length)
{
    int pid = 0;
    if (connect(fd, address, length) || read(fd, &pid, sizeof(pid)) != sizeof(pid)) perror("cliente");
    close(fd);
    return pid;
}

static int client(void)
{
    struct sockaddr_in in;
    struct sockaddr_un un;
    char path[64], text[128] = "";
    note_terminal("cliente");
    int fd = inet_endpoint(&in), by_inet = ask(fd, (struct sockaddr *)&in, sizeof(in));
    fd = unix_endpoint(&un);
    int by_unix = ask(fd, (struct sockaddr *)&un, sizeof(un));
    snprintf(path, sizeof(path), "/proc/%d/cmdline", by_inet);
    fd = open(path, O_RDONLY);
    ssize_t length = read(fd, text, sizeof(text) - 1);
    for (ssize_t i = 0; i + 1 < length; ++i) if (!text[i]) text[i] = ' ';
    note(by_inet > 1 && by_inet == by_unix ? "cliente atendido" : "cliente sem resposta");
    note(strstr(text, "servidor") ? "cliente ve o servidor em /proc" : "cliente nao ve o servidor");
    while (!caught) pause();
    note(caught == SIGINT ? "cliente SIGINT" : "cliente outro sinal");
    usleep(300000); /* o Ctrl+C não pode ter chegado ao outro terminal */
    fd = inet_endpoint(&in);
    note(ask(fd, (struct sockaddr *)&in, sizeof(in)) == by_inet ? "servidor continua" : "servidor morreu junto");
    return 0;
}

/* A janela fecha com ele rodando. */
static int closed(void)
{
    note_terminal("janela");
    note("janela pronta");
    while (!caught) pause();
    note(caught == SIGHUP ? "janela SIGHUP" : "janela outro sinal");
    errno = 0;
    char byte;
    note(read(0, &byte, 1) <= 0 ? "janela sem terminal" : "janela ainda le");
    return 0;
}

static int failures, checks;
static void check(const char *notes, const char *wanted)
{
    ++checks;
    if (!strstr(notes, wanted)) { ++failures; printf("FALHA: falta \"%s\"\n", wanted); }
}

static int result(void)
{
    static char notes[8192];
    int fd = open(NOTES, O_RDONLY);
    if (fd < 0 || read(fd, notes, sizeof(notes) - 1) <= 0) perror(NOTES);
    static const char *const wanted[] = {
        "servidor terminal /dev/tty2 certo lider com-tamanho\n", "cliente terminal /dev/tty3 certo lider com-tamanho\n",
        "janela terminal /dev/tty3 certo lider com-tamanho\n",
        "cliente atendido\n", "cliente ve o servidor em /proc\n", "cliente SIGINT\nservidor continua\n",
        "janela SIGHUP\njanela sem terminal\n", "servidor SIGINT\n" };
    for (size_t i = 0; i < sizeof(wanted) / sizeof(wanted[0]); ++i) check(notes, wanted[i]);
    ++checks; /* quem cuidava dos sockets acabou */
    struct sockaddr_in in;
    fd = inet_endpoint(&in);
    if (!connect(fd, (struct sockaddr *)&in, sizeof(in))) { ++failures; puts("FALHA: a porta continua aberta"); }
    ++checks;
    if (strcmp(ttyname(0) ? ttyname(0) : "?", "/dev/tty1")) { ++failures; puts("FALHA: o modo texto nao e /dev/tty1"); }
    if (failures) fputs(notes, stdout);
    printf("SESSOES: %d falhas em %d verificacoes\n", failures, checks);
    return failures != 0;
}

int main(int argc, char **argv)
{
    const char *role = argc > 1 ? argv[1] : "";
    struct sigaction action = { .sa_handler = on_signal };
    sigaction(SIGINT, &action, 0);
    sigaction(SIGHUP, &action, 0);
    if (!strcmp(role, "servidor")) return server();
    if (!strcmp(role, "cliente")) return client();
    if (!strcmp(role, "janela")) return closed();
    return result();
}
