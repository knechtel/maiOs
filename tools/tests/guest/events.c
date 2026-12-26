/* FIFO, timerfd, signalfd e inotify no maiOS. Roda DENTRO do sistema (ver
 * tools/tests/guest_test.py) e também no Linux, que serve de referência. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int failures, checks, on_linux;
#define CHECK(condition) do { ++checks; if (!(condition)) { ++failures; \
    printf("FALHOU %s:%d: %s (errno %d)\n", __func__, __LINE__, #condition, errno); } } while (0)
#define FAILS(call, error) CHECK((errno = 0, (call) < 0) && errno == (error))

static int reap(pid_t child)
{
    int status = -1;
    while (waitpid(child, &status, 0) < 0 && errno == EINTR) {}
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}
static long now_ms(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec * 1000 + now.tv_nsec / 1000000;
}
static int events_of(int fd, int wanted, int timeout)
{
    struct pollfd item = { .fd = fd, .events = (short)wanted };
    return poll(&item, 1, timeout) < 0 ? -1 : item.revents;
}

/* ---- FIFO ---------------------------------------------------------------- */

static void fifo_in(const char *directory)
{
    char path[256], other[256], data[64], large[5000];
    struct stat info, opened;
    snprintf(path, sizeof(path), "%s/fifo", directory);
    snprintf(other, sizeof(other), "%s/outro", directory);
    mode_t mask = umask(022);
    CHECK(mkfifo(path, 0666) == 0 && stat(path, &info) == 0 && S_ISFIFO(info.st_mode));
    CHECK((info.st_mode & 07777) == 0644 && info.st_size == 0 && info.st_nlink == 1);
    umask(mask);
    FAILS(mkfifo(path, 0600), EEXIST);
    FAILS(open(path, O_RDONLY | O_DIRECTORY), ENOTDIR);
    CHECK(mknod(other, S_IFREG | 0600, 0) == 0 && stat(other, &info) == 0 && S_ISREG(info.st_mode));
    CHECK(unlink(other) == 0);
    DIR *listing = opendir(directory);
    int listed = 0;
    for (struct dirent *entry; (entry = readdir(listing));)
        if (!strcmp(entry->d_name, "fifo")) listed = entry->d_type == DT_FIFO;
    closedir(listing);
    CHECK(listed);

    /* Sem leitor, escrever não abre; sem escritor, ler abre e vê o fim. */
    FAILS(open(path, O_WRONLY | O_NONBLOCK), ENXIO);
    int reader = open(path, O_RDONLY | O_NONBLOCK);
    CHECK(reader >= 0 && read(reader, data, 1) == 0 && events_of(reader, POLLIN, 0) == 0);
    CHECK(fstat(reader, &opened) == 0 && stat(path, &info) == 0);
    CHECK(S_ISFIFO(opened.st_mode) && opened.st_ino == info.st_ino && opened.st_dev == info.st_dev);
    int writer = open(path, O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    CHECK(writer >= 0 && (fcntl(writer, F_GETFL) & O_ACCMODE) == O_WRONLY && fcntl(writer, F_GETFD) == FD_CLOEXEC);
    CHECK((fcntl(reader, F_GETFL) & (O_ACCMODE | O_NONBLOCK)) == O_NONBLOCK);
    FAILS(read(reader, data, 1), EAGAIN);
    FAILS(read(writer, data, 1), EBADF);
    FAILS(write(reader, data, 1), EBADF);
    FAILS(lseek(reader, 0, SEEK_CUR), ESPIPE);
    FAILS(send(writer, "x", 1, 0), ENOTSOCK);
    CHECK(events_of(writer, POLLOUT, 0) == POLLOUT);
    CHECK(write(writer, "abc", 3) == 3 && events_of(reader, POLLIN, 0) == POLLIN);
    int waiting = 0;
    CHECK(ioctl(reader, FIONREAD, &waiting) == 0 && waiting == 3);
    CHECK(read(reader, data, sizeof(data)) == 3 && !memcmp(data, "abc", 3));
    /* Até PIPE_BUF, tudo ou nada. */
    memset(large, 'z', sizeof(large));
    long total = 0;
    for (ssize_t size; (size = write(writer, large, 4096)) > 0; total += size) CHECK(size == 4096);
    CHECK(errno == EAGAIN && total == 65536 && events_of(writer, POLLOUT, 0) == 0);
    CHECK(read(reader, large, 100) == 100);
    FAILS(write(writer, large, 200), EAGAIN);
    /* O leitor recebe o resto e depois o fim. */
    close(writer);
    CHECK(events_of(reader, POLLIN, 0) == (POLLIN | POLLHUP));
    total -= 100;
    for (ssize_t size; (size = read(reader, large, sizeof(large))) > 0;) total -= size;
    CHECK(total == 0 && events_of(reader, POLLIN, 0) == POLLHUP);
    /* Sem leitores: SIGPIPE e EPIPE. */
    signal(SIGPIPE, SIG_IGN);
    writer = open(path, O_WRONLY);
    CHECK(writer >= 0);
    close(reader);
    FAILS(write(writer, "x", 1), EPIPE);
    CHECK(events_of(writer, POLLOUT, 0) & POLLERR);
    close(writer);
    signal(SIGPIPE, SIG_DFL);

    /* open espera a outra ponta, nos dois sentidos. */
    for (int round = 0; round < 2; ++round) {
        pid_t child = fork();
        if (!child) {
            usleep(100000);
            int fd = open(path, round ? O_RDONLY : O_WRONLY);
            if (fd < 0) _exit(1);
            _exit(round ? read(fd, data, 5) != 5 || memcmp(data, "hello", 5) : write(fd, "hello", 5) != 5);
        }
        long started = now_ms();
        int fd = open(path, round ? O_WRONLY : O_RDONLY);
        CHECK(fd >= 0 && now_ms() - started >= 80);
        if (round) CHECK(write(fd, "hello", 5) == 5);
        else CHECK(read(fd, data, 5) == 5 && !memcmp(data, "hello", 5) && read(fd, data, 5) == 0);
        close(fd);
        CHECK(reap(child) == 0);
    }
    /* Quem morre esperando não conta como leitor. */
    pid_t child = fork();
    if (!child) _exit(open(path, O_RDONLY) >= 0);
    usleep(100000);
    kill(child, SIGKILL);
    CHECK(reap(child) == -1);
    FAILS(open(path, O_WRONLY | O_NONBLOCK), ENXIO);

    /* Como no jobserver do make: O_RDWR não espera, e o dup vale em qualquer número. */
    int both = open(path, O_RDWR);
    CHECK(both >= 0 && dup2(both, 9) == 9 && write(9, "++", 2) == 2);
    child = fork();
    if (!child) {
        int fd = open(path, O_RDONLY);
        _exit(read(fd, data, 1) != 1 || data[0] != '+');
    }
    CHECK(reap(child) == 0 && read(both, data, 8) == 1);
    close(9);
    /* Apagado com ele aberto: continua valendo, e o nome novo é outro FIFO. */
    CHECK(rename(path, other) == 0 && write(both, "k", 1) == 1);
    CHECK(unlink(other) == 0 && mkfifo(path, 0600) == 0);
    reader = open(path, O_RDONLY | O_NONBLOCK);
    CHECK(reader >= 0 && read(reader, data, 1) == 0);
    CHECK(read(both, data, 1) == 1 && data[0] == 'k');
    close(reader); close(both);
    CHECK(unlink(path) == 0);
    FAILS(open(path, O_RDONLY), ENOENT);
}

static void test_fifo(void)
{
    fifo_in(".");
    CHECK(mkdir("/tmp/maios-fifo", 0755) == 0);
    fifo_in("/tmp/maios-fifo");
    CHECK(rmdir("/tmp/maios-fifo") == 0);
    CHECK(mkfifo("f1", 0600) == 0 && link("f1", "f2") == 0 && unlink("f1") == 0);
    struct stat info;
    CHECK(stat("f2", &info) == 0 && S_ISFIFO(info.st_mode) && unlink("f2") == 0);
}

/* ---- timerfd ------------------------------------------------------------- */

static struct itimerspec after(int first_ms, int interval_ms)
{
    return (struct itimerspec){ .it_value = { first_ms / 1000, first_ms % 1000 * 1000000L },
                                .it_interval = { interval_ms / 1000, interval_ms % 1000 * 1000000L } };
}

static void test_timer(void)
{
    uint64_t count = 0;
    struct itimerspec value = after(100, 0), old;
    FAILS(timerfd_create(55, 0), EINVAL);
    FAILS(timerfd_create(CLOCK_MONOTONIC, 1), EINVAL);
    int fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    CHECK(fd >= 0 && fcntl(fd, F_GETFD) == FD_CLOEXEC);
    FAILS(read(fd, &count, 8), EAGAIN);
    CHECK(timerfd_gettime(fd, &old) == 0 && !old.it_value.tv_sec && !old.it_value.tv_nsec);
    CHECK(timerfd_settime(fd, 0, &value, NULL) == 0);
    CHECK(timerfd_gettime(fd, &old) == 0 && old.it_value.tv_nsec > 50000000 && old.it_value.tv_nsec <= 100000000);
    CHECK(events_of(fd, POLLIN, 0) == 0);
    long started = now_ms();
    CHECK(events_of(fd, POLLIN, 2000) == POLLIN);
    long waited = now_ms() - started;
    CHECK(waited >= 80 && waited < 400);
    FAILS(read(fd, &count, 4), EINVAL);
    CHECK(read(fd, &count, 8) == 8 && count == 1);
    FAILS(read(fd, &count, 8), EAGAIN);
    /* Periódico: as vezes perdidas se acumulam. */
    value = after(20, 20);
    CHECK(timerfd_settime(fd, 0, &value, NULL) == 0);
    usleep(210000);
    CHECK(read(fd, &count, 8) == 8 && count >= 9 && count < 40);
    CHECK(timerfd_gettime(fd, &old) == 0 && old.it_interval.tv_nsec == 20000000 && old.it_value.tv_nsec <= 20000000);
    value = after(0, 0);
    CHECK(timerfd_settime(fd, 0, &value, &old) == 0 && old.it_interval.tv_nsec == 20000000);
    CHECK(events_of(fd, POLLIN, 60) == 0);
    value.it_value.tv_nsec = 1000000000;
    FAILS(timerfd_settime(fd, 0, &value, NULL), EINVAL);
    FAILS(timerfd_settime(0, 0, &old, NULL), EINVAL);
    FAILS(timerfd_settime(1000, 0, &old, NULL), EBADF);
    FAILS(write(fd, &count, 8), EINVAL);
    close(fd);
    /* Leitura bloqueante, com hora absoluta no relógio real. */
    fd = timerfd_create(CLOCK_REALTIME, 0);
    clock_gettime(CLOCK_REALTIME, &value.it_value);
    value.it_value.tv_nsec += 150000000;
    if (value.it_value.tv_nsec >= 1000000000) { value.it_value.tv_nsec -= 1000000000; ++value.it_value.tv_sec; }
    started = now_ms();
    CHECK(timerfd_settime(fd, TFD_TIMER_ABSTIME, &value, NULL) == 0 && read(fd, &count, 8) == 8 && count == 1);
    waited = now_ms() - started;
    CHECK(waited >= 120 && waited < 500);
    value.it_value = (struct timespec){ 1, 0 }; /* já passou */
    CHECK(timerfd_settime(fd, TFD_TIMER_ABSTIME, &value, NULL) == 0 && read(fd, &count, 8) == 8);
    /* O filho herda o mesmo timer. */
    value = after(50, 0);
    CHECK(timerfd_settime(fd, 0, &value, NULL) == 0);
    pid_t child = fork();
    if (!child) _exit(read(fd, &count, 8) != 8 || count != 1);
    CHECK(reap(child) == 0 && events_of(fd, POLLIN, 0) == 0);
    /* epoll e select. */
    int epoll = epoll_create1(0);
    struct epoll_event event = { .events = EPOLLIN, .data.u32 = 77 };
    CHECK(epoll_ctl(epoll, EPOLL_CTL_ADD, fd, &event) == 0 && epoll_wait(epoll, &event, 1, 0) == 0);
    CHECK(timerfd_settime(fd, 0, &value, NULL) == 0);
    event.data.u32 = 0;
    CHECK(epoll_wait(epoll, &event, 1, 2000) == 1 && event.data.u32 == 77);
    fd_set reads;
    FD_ZERO(&reads); FD_SET(fd, &reads);
    struct timeval none = { 0, 0 };
    CHECK(select(fd + 1, &reads, NULL, NULL, &none) == 1 && FD_ISSET(fd, &reads));
    close(epoll); close(fd);
}

/* ---- signalfd ------------------------------------------------------------ */

static void test_signals(void)
{
    struct signalfd_siginfo info[4];
    sigset_t set, previous;
    sigemptyset(&set);
    sigaddset(&set, SIGUSR1); sigaddset(&set, SIGCHLD); sigaddset(&set, SIGRTMIN);
    CHECK(sigprocmask(SIG_BLOCK, &set, &previous) == 0);
    int fd = signalfd(-1, &set, SFD_NONBLOCK | SFD_CLOEXEC);
    CHECK(fd >= 0 && fcntl(fd, F_GETFD) == FD_CLOEXEC && events_of(fd, POLLIN, 0) == 0);
    FAILS(read(fd, info, sizeof(info)), EAGAIN);
    CHECK(kill(getpid(), SIGUSR1) == 0 && kill(getpid(), SIGUSR1) == 0);
    CHECK(sigqueue(getpid(), SIGRTMIN, (union sigval){ .sival_int = 5 }) == 0);
    CHECK(sigqueue(getpid(), SIGRTMIN, (union sigval){ .sival_int = 6 }) == 0);
    CHECK(events_of(fd, POLLIN, 0) == POLLIN);
    FAILS(read(fd, info, 100), EINVAL);
    CHECK(read(fd, info, sizeof(info)) == 3 * (ssize_t)sizeof(info[0]));
    CHECK(info[0].ssi_signo == SIGUSR1 && info[0].ssi_pid == (uint32_t)getpid() && info[0].ssi_code == SI_USER);
    CHECK(info[1].ssi_signo == (uint32_t)SIGRTMIN && info[1].ssi_int == 5 && info[1].ssi_code == SI_QUEUE);
    CHECK(info[2].ssi_int == 6 && info[2].ssi_ptr != 0);
    CHECK(events_of(fd, POLLIN, 0) == 0);
    /* O fim de um filho acorda o poll. */
    pid_t child = fork();
    if (!child) { usleep(80000); _exit(7); }
    CHECK(events_of(fd, POLLIN, 3000) == POLLIN && read(fd, info, sizeof(info)) == (ssize_t)sizeof(info[0]));
    CHECK(info[0].ssi_signo == SIGCHLD && info[0].ssi_pid == (uint32_t)child);
    CHECK(info[0].ssi_status == 7 && info[0].ssi_code == CLD_EXITED && reap(child) == 7);
    /* O filho lê os sinais dele, não os do pai. */
    CHECK(kill(getpid(), SIGUSR1) == 0);
    child = fork();
    if (!child) _exit(read(fd, info, sizeof(info)) != -1 || errno != EAGAIN);
    CHECK(reap(child) == 0);
    /* Trocar o conjunto, e a leitura bloqueante. */
    while (read(fd, info, sizeof(info)) > 0) {}
    sigemptyset(&set); sigaddset(&set, SIGUSR1); sigaddset(&set, SIGKILL);
    CHECK(signalfd(fd, &set, 0) == fd);
    CHECK(raise(SIGRTMIN) == 0 && events_of(fd, POLLIN, 0) == 0);
    CHECK(fcntl(fd, F_SETFL, 0) == 0);
    child = fork();
    if (!child) { usleep(80000); kill(getppid(), SIGUSR1); _exit(0); }
    CHECK(read(fd, info, sizeof(info)) == (ssize_t)sizeof(info[0]) && info[0].ssi_pid == (uint32_t)child);
    CHECK(reap(child) == 0);
    FAILS(signalfd(0, &set, 0), EINVAL);
    FAILS(write(fd, info, 128), EINVAL);
    close(fd);
    /* Consome os que sobraram antes de desbloquear. */
    const struct timespec none = { 0, 0 };
    sigaddset(&set, SIGCHLD); sigaddset(&set, SIGRTMIN);
    while (sigtimedwait(&set, NULL, &none) > 0) {}
    CHECK(sigprocmask(SIG_SETMASK, &previous, NULL) == 0);
}

/* ---- inotify ------------------------------------------------------------- */

static int notify_fd;
static uint32_t last_cookie;

/* Os eventos na fila, como "vigia:evento[:nome] ...". */
static const char *drain(void)
{
    static char text[2048];
    static const char *const names[] = { "ACCESS", "MODIFY", "ATTRIB", "CLOSE_W", "CLOSE_R", "OPEN", "FROM",
        "TO", "CREATE", "DELETE", "DELETE_SELF", "MOVE_SELF", "?", "UNMOUNT", "OVERFLOW", "IGNORED" };
    char data[8192] __attribute__((aligned(8)));
    size_t used = 0;
    text[0] = 0;
    for (ssize_t size; (size = read(notify_fd, data, sizeof(data))) > 0;)
        for (ssize_t at = 0; at < size;) {
            struct inotify_event *event = (struct inotify_event *)(data + at);
            unsigned bit = (unsigned)__builtin_ctz(event->mask);
            used += (size_t)snprintf(text + used, sizeof(text) - used, "%s%d:%s%s%s%s", used ? " " : "", event->wd,
                bit < 16 ? names[bit] : "?", event->mask & IN_ISDIR ? "/" : "", event->len ? ":" : "",
                event->len ? event->name : "");
            if (event->mask & IN_MOVED_FROM) last_cookie = event->cookie;
            if (event->mask & IN_MOVED_TO) CHECK(event->cookie && event->cookie == last_cookie);
            CHECK(event->len % 16 == 0);
            at += (ssize_t)(sizeof(*event) + event->len);
        }
    return text;
}
#define EVENTS(expected) do { const char *got = drain(); ++checks; if (strcmp(got, expected)) { ++failures; \
    printf("FALHOU %s:%d:\n  veio     %s\n  esperado %s\n", __func__, __LINE__, got, expected); } } while (0)

static void inotify_in(const char *directory)
{
    char data[64], base[512];
    struct stat info;
    CHECK(getcwd(base, sizeof(base)) && chdir(directory) == 0);
    CHECK(mkdir("d", 0755) == 0 && mkdir("e", 0755) == 0);
    notify_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    CHECK(notify_fd >= 0 && fcntl(notify_fd, F_GETFD) == FD_CLOEXEC);
    FAILS(read(notify_fd, data, sizeof(data)), EAGAIN);
    CHECK(inotify_add_watch(notify_fd, "d", IN_ALL_EVENTS) == 1);
    CHECK(inotify_add_watch(notify_fd, "e", IN_ALL_EVENTS) == 2);
    CHECK(inotify_add_watch(notify_fd, "./d/../d", IN_ALL_EVENTS) == 1);

    int fd = open("d/a", O_RDWR | O_CREAT, 0644);
    CHECK(write(fd, "um", 2) == 2 && write(fd, "dois", 4) == 4);
    CHECK(pread(fd, data, 6, 0) == 6 && ftruncate(fd, 1) == 0 && fchmod(fd, 0600) == 0);
    close(fd);
    EVENTS("1:CREATE:a 1:OPEN:a 1:MODIFY:a 1:ACCESS:a 1:MODIFY:a 1:ATTRIB:a 1:CLOSE_W:a");
    CHECK(inotify_add_watch(notify_fd, "d/a", IN_ALL_EVENTS) == 3);
    fd = open("d/a", O_RDONLY);
    close(fd);
    EVENTS("1:OPEN:a 3:OPEN 1:CLOSE_R:a 3:CLOSE_R");
    fd = open("d/a", O_WRONLY | O_TRUNC);
    CHECK(events_of(notify_fd, POLLIN, 0) == POLLIN);
    /* Renomear com o arquivo aberto: ele passa a avisar no diretório novo. */
    CHECK(rename("d/a", "e/b") == 0 && write(fd, "x", 1) == 1);
    close(fd);
    EVENTS("1:OPEN:a 3:OPEN 1:MODIFY:a 3:MODIFY 1:FROM:a 2:TO:b 3:MOVE_SELF "
           "2:MODIFY:b 3:MODIFY 2:CLOSE_W:b 3:CLOSE_W");
    /* Datas: uma só, ou as duas. */
    const struct timespec modified[2] = { { 0, UTIME_OMIT }, { 1000, 0 } }, both[2] = { { 5, 0 }, { 5, 0 } };
    CHECK(utimensat(AT_FDCWD, "e/b", modified, 0) == 0 && utimensat(AT_FDCWD, "e/b", both, 0) == 0);
    EVENTS("2:MODIFY:b 3:MODIFY 2:ATTRIB:b 3:ATTRIB");
    /* Substituir um arquivo vigiado, como fazem os editores. */
    fd = open("d/novo", O_WRONLY | O_CREAT, 0644);
    close(fd);
    (void)drain();
    CHECK(rename("d/novo", "e/b") == 0);
    EVENTS("1:FROM:novo 2:TO:b 3:ATTRIB 3:DELETE_SELF 3:IGNORED");
    CHECK(unlink("e/b") == 0);
    EVENTS("2:DELETE:b");
    /* Diretórios, links e FIFOs. */
    CHECK(mkdir("d/s", 0755) == 0 && symlink("x", "d/l") == 0 && mkfifo("d/f", 0600) == 0);
    EVENTS("1:CREATE/:s 1:CREATE:l 1:CREATE:f");
    CHECK(inotify_add_watch(notify_fd, "d/s", IN_ALL_EVENTS | IN_ONLYDIR) == 4);
    FAILS(inotify_add_watch(notify_fd, "d/f", IN_ALL_EVENTS | IN_ONLYDIR), ENOTDIR);
    CHECK(rename("d/s", "e/s") == 0 && lstat("e/s", &info) == 0);
    fd = open("e/s/dentro", O_WRONLY | O_CREAT, 0644);
    close(fd);
    CHECK(unlink("e/s/dentro") == 0 && rmdir("e/s") == 0);
    EVENTS("1:FROM/:s 2:TO/:s 4:MOVE_SELF 4:CREATE:dentro 4:OPEN:dentro 4:CLOSE_W:dentro 4:DELETE:dentro "
           "4:DELETE_SELF 4:IGNORED 2:DELETE/:s");
    CHECK(unlink("d/l") == 0 && unlink("d/f") == 0);
    EVENTS("1:DELETE:l 1:DELETE:f");
    DIR *listing = opendir("d");
    while (readdir(listing)) {}
    closedir(listing);
    EVENTS("1:OPEN/ 1:ACCESS/ 1:CLOSE_R/");

    /* Opções das vigias. */
    CHECK(inotify_rm_watch(notify_fd, 2) == 0);
    EVENTS("2:IGNORED");
    FAILS(inotify_rm_watch(notify_fd, 2), EINVAL);
    FAILS(inotify_add_watch(notify_fd, "nada", IN_CREATE), ENOENT);
    FAILS(inotify_add_watch(notify_fd, "d", 0), EINVAL);
    FAILS(inotify_add_watch(notify_fd, "d", IN_CREATE | IN_MASK_CREATE), EEXIST);
    FAILS(inotify_add_watch(0, "d", IN_CREATE), EINVAL);
    FAILS(inotify_add_watch(1000, "d", IN_CREATE), EBADF);
    CHECK(inotify_add_watch(notify_fd, "d", IN_CREATE) == 1);
    CHECK(inotify_add_watch(notify_fd, "d", IN_DELETE | IN_MASK_ADD) == 1);
    fd = open("d/c", O_WRONLY | O_CREAT, 0644);
    CHECK(unlink("d/c") == 0);
    close(fd);
    EVENTS("1:CREATE:c 1:DELETE:c");
    /* Apagado e ainda aberto: só IN_EXCL_UNLINK cala o nome. */
    for (int quiet = 0; quiet < 2; ++quiet) {
        CHECK(inotify_add_watch(notify_fd, "d", IN_MODIFY | (quiet ? IN_EXCL_UNLINK : 0)) == 1);
        fd = open("d/c", O_WRONLY | O_CREAT, 0644);
        CHECK(unlink("d/c") == 0 && write(fd, "x", 1) == 1);
        close(fd);
        EVENTS(quiet ? "" : "1:MODIFY:c");
    }
    CHECK(inotify_add_watch(notify_fd, "d", IN_CREATE | IN_ONESHOT) == 1);
    CHECK(mkdir("d/1", 0755) == 0 && mkdir("d/2", 0755) == 0 && rmdir("d/1") == 0 && rmdir("d/2") == 0);
    EVENTS("1:CREATE/:1 1:IGNORED");

    /* Um evento por vez, e o buffer pequeno demais. */
    CHECK(inotify_add_watch(notify_fd, "d", IN_CREATE | IN_DELETE) == 5);
    CHECK(mkdir("d/1", 0755) == 0 && rmdir("d/1") == 0);
    int waiting = 0;
    CHECK(ioctl(notify_fd, FIONREAD, &waiting) == 0 && waiting == 64);
    FAILS(read(notify_fd, data, 20), EINVAL);
    CHECK(read(notify_fd, data, 40) == 32 && read(notify_fd, data, 40) == 32);
    fd = open("d/w", O_WRONLY | O_CREAT, 0644);
    close(fd);
    CHECK(inotify_add_watch(notify_fd, "d/w", IN_ATTRIB | IN_DELETE_SELF) == 6);
    CHECK(link("d/w", "e/w") == (strcmp(directory, ".") && !on_linux ? -1 : 0)); /* o /tmp do maiOS não tem links */
    (void)drain();
    (void)unlink("e/w");
    (void)drain();
    CHECK(unlink("d/w") == 0);
    EVENTS("6:ATTRIB 6:DELETE_SELF 6:IGNORED 5:DELETE:w");
    /* A leitura bloqueante acorda com o que outro processo faz. */
    CHECK(fcntl(notify_fd, F_SETFL, 0) == 0);
    pid_t child = fork();
    if (!child) { usleep(80000); _exit(mkdir("d/z", 0755)); }
    CHECK(read(notify_fd, data, sizeof(data)) == 32 && !strcmp(data + sizeof(struct inotify_event), "z"));
    CHECK(reap(child) == 0 && rmdir("d/z") == 0);
    close(notify_fd);
    CHECK(rmdir("d") == 0 && rmdir("e") == 0 && chdir(base) == 0);
}

static void test_inotify(void)
{
    inotify_in(".");
    CHECK(mkdir("/tmp/maios-inotify", 0755) == 0);
    inotify_in("/tmp/maios-inotify");
    CHECK(rmdir("/tmp/maios-inotify") == 0);
    /* Fila cheia: um aviso só, no fim. */
    notify_fd = inotify_init1(IN_NONBLOCK);
    CHECK(inotify_add_watch(notify_fd, ".", IN_CREATE | IN_DELETE) == 1);
    if (!on_linux) { /* no Linux cabem muito mais eventos */
        for (int i = 0; i < 1200; ++i)
            if (mkdir("cheio", 0755) || rmdir("cheio")) { CHECK(!"mkdir"); break; }
        static char data[131072];
        ssize_t size = read(notify_fd, data, sizeof(data));
        struct inotify_event last;
        CHECK(size > 60000);
        memcpy(&last, data + size - sizeof(last), sizeof(last));
        CHECK(last.wd == -1 && last.mask == IN_Q_OVERFLOW);
        CHECK(mkdir("cheio", 0755) == 0 && rmdir("cheio") == 0);
        EVENTS("1:CREATE/:cheio 1:DELETE/:cheio");
    }
    close(notify_fd);
}

/* Muitas aberturas: nada pode vazar das tabelas do kernel. */
static void test_leaks(void)
{
    sigset_t set;
    sigemptyset(&set);
    CHECK(mkfifo("vaza", 0600) == 0);
    int good = 1;
    for (int i = 0; i < 400 && good; ++i) {
        int fds[4] = { open("vaza", O_RDWR), timerfd_create(CLOCK_MONOTONIC, 0), signalfd(-1, &set, 0), inotify_init() };
        for (int k = 0; k < 4; ++k) good &= fds[k] >= 0;
        good &= inotify_add_watch(fds[3], ".", IN_CREATE) == 1;
        if (i % 40 == 0) {
            pid_t child = fork();
            if (!child) _exit(0); /* sai com os descritores abertos */
            good &= reap(child) == 0;
        }
        for (int k = 0; k < 4; ++k) close(fds[k]);
    }
    CHECK(good);
    CHECK(unlink("vaza") == 0);
}

int main(void)
{
    struct utsname system;
    setvbuf(stdout, NULL, _IOLBF, 0);
    on_linux = uname(&system) != 0 || strcmp(system.nodename, "maiOS") != 0;
    CHECK(mkdir("teste-eventos", 0755) == 0 && chdir("teste-eventos") == 0);
    static const struct { const char *name; void (*run)(void); } tests[] = {
        { "fifo", test_fifo }, { "timerfd", test_timer }, { "signalfd", test_signals },
        { "inotify", test_inotify }, { "vazamentos", test_leaks },
    };
    for (unsigned i = 0; i < sizeof(tests) / sizeof(tests[0]); ++i) {
        int before = failures;
        printf("teste %s\n", tests[i].name);
        tests[i].run();
        printf("teste %s: %s\n", tests[i].name, failures == before ? "ok" : "FALHOU");
    }
    CHECK(chdir("..") == 0 && rmdir("teste-eventos") == 0);
    /* Fica no disco de teste do maiOS para o e2fsck conferir. */
    if (!on_linux) CHECK(mkfifo("fifo-no-disco", 0600) == 0);
    printf("EVENTOS: %d falhas em %d verificacoes\n", failures, checks);
    return failures != 0;
}
