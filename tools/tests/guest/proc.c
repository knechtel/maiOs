/* /proc e /sys/devices/system/cpu no maiOS. Roda DENTRO do sistema (ver
 * tools/tests/guest_test.py) e também no Linux, que serve de referência. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int failures, checks;
static char self_path[512];
#define CHECK(condition) do { ++checks; if (!(condition)) { ++failures; \
    printf("FALHOU %s:%d: %s (errno %d)\n", __func__, __LINE__, #condition, errno); } } while (0)
#define FAILS(call, error) CHECK((errno = 0, (call) < 0) && errno == (error))

/* Lê um arquivo inteiro; -1 se não abre. */
static ssize_t slurp(const char *path, char *data, size_t capacity)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    size_t used = 0;
    ssize_t count;
    while (used + 1 < capacity && (count = read(fd, data + used, capacity - 1 - used)) > 0) used += (size_t)count;
    data[used] = 0;
    close(fd);
    return (ssize_t)used;
}

typedef struct {
    char name[32], state;
    int pid, parent, group, session, tty, foreground;
    unsigned long user, system, threads; /* user: com o tempo de sistema */
    unsigned long long started, size;
    long resident;
} stat_line_t;

static int read_stat(const char *path, stat_line_t *s)
{
    char data[2048], *end;
    memset(s, 0, sizeof(*s));
    if (slurp(path, data, sizeof(data)) <= 0 || !(end = strrchr(data, ')'))) return 0;
    *end = 0;
    char *name = strchr(data, '(');
    if (!name || sscanf(data, "%d", &s->pid) != 1) return 0;
    snprintf(s->name, sizeof(s->name), "%.31s", name + 1);
    int fields = sscanf(end + 2, "%c %d %d %d %d %d %*u %*u %*u %*u %*u %lu %lu %*d %*d %*d %*d %lu %*d %llu %llu %ld",
                  &s->state, &s->parent, &s->group, &s->session, &s->tty, &s->foreground, &s->user, &s->system, &s->threads,
                  &s->started, &s->size, &s->resident);
    s->user += s->system;
    return fields == 12;
}

static int read_child_stat(pid_t pid, stat_line_t *s)
{
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/stat", pid);
    return read_stat(path, s);
}

/* Espera o processo chegar a um estado. */
static int reaches(pid_t pid, char state)
{
    stat_line_t s;
    for (int i = 0; i < 300; ++i) {
        if (read_child_stat(pid, &s) && s.state == state) return 1;
        usleep(10000);
    }
    return 0;
}

static int listed(const char *path, const char *wanted, int type)
{
    DIR *directory = opendir(path);
    int found = 0;
    struct dirent *entry;
    while (directory && (entry = readdir(directory)))
        if (!strcmp(entry->d_name, wanted)) found += type < 0 || entry->d_type == type;
    if (directory) closedir(directory);
    return found;
}

static void test_tree(void)
{
    char text[512], pid[16];
    struct stat info, other;
    struct statfs fs;
    snprintf(pid, sizeof(pid), "%d", getpid());
    CHECK(listed("/proc", pid, DT_DIR) == 1 && listed("/proc", "self", DT_LNK) == 1);
    CHECK(listed("/proc", "stat", DT_REG) == 1 && listed("/proc", ".", DT_DIR) == 1);
    CHECK(listed("/proc/self", "task", DT_DIR) == 1 && listed("/proc/self/", "exe", DT_LNK) == 1);
    CHECK(statfs("/proc", &fs) == 0 && fs.f_type == 0x9fa0);
    CHECK(statfs("/proc/self/stat", &fs) == 0 && fs.f_type == 0x9fa0);
    ssize_t length = readlink("/proc/self", text, sizeof(text));
    CHECK(length == (ssize_t)strlen(pid) && !memcmp(text, pid, (size_t)length));
    CHECK(lstat("/proc/self", &info) == 0 && S_ISLNK(info.st_mode));
    CHECK(stat("/proc/self", &info) == 0 && S_ISDIR(info.st_mode) && info.st_uid == geteuid());
    CHECK(stat("/proc/meminfo", &info) == 0 && S_ISREG(info.st_mode) && info.st_size == 0);
    CHECK(stat("/", &other) == 0 && other.st_dev != info.st_dev);
    FAILS(open("/proc/nao-existe", O_RDONLY), ENOENT);
    FAILS(open("/proc/99999999/stat", O_RDONLY), ENOENT);
    FAILS(open("/proc/01/stat", O_RDONLY), ENOENT);
    FAILS(open("/proc/stat/x", O_RDONLY), ENOTDIR);
    FAILS(open("/proc/stat", O_RDONLY | O_DIRECTORY), ENOTDIR);
    CHECK(access("/proc/self/stat", R_OK) == 0);
    FAILS(access("/proc/self/stat", X_OK), EACCES);
    /* Caminhos relativos, diretórios abertos e "..". */
    int directory = open("/proc/self", O_RDONLY | O_DIRECTORY);
    int file = openat(directory, "stat", O_RDONLY);
    CHECK(directory >= 0 && file >= 0 && read(file, text, sizeof(text)) > 0 && atoi(text) == getpid());
    close(file);
    char before[512];
    CHECK(getcwd(before, sizeof(before)) != NULL && fchdir(directory) == 0);
    CHECK(getcwd(text, sizeof(text)) && !strncmp(text, "/proc/", 6) && atoi(text + 6) == getpid());
    CHECK(access("../uptime", R_OK) == 0 && access("../../proc/./self/../stat", R_OK) == 0);
    CHECK(chdir(before) == 0);
    close(directory);
    /* Nada se cria nem se apaga. */
    CHECK(open("/proc/novo", O_RDWR | O_CREAT, 0600) < 0);
    CHECK(mkdir("/proc/novo", 0700) < 0 && symlink("x", "/proc/novo") < 0);
    CHECK(unlink("/proc/self/stat") < 0 && rmdir("/proc/self") < 0 && rename("/proc/stat", "/proc/x") < 0);
    CHECK(rename("/proc/stat", "/tmp/x") < 0 && link("/proc/stat", "/tmp/x") < 0);
    CHECK(access("/proc/stat", R_OK) == 0);
    FAILS(mkdir("/proc", 0700), EEXIST);
}

static void test_system(void)
{
    char data[16384], other[16384], line[64];
    struct utsname name;
    unsigned long long total = 0, available = 0, busy, idle;
    CHECK(slurp("/proc/meminfo", data, sizeof(data)) > 0);
    char *found = strstr(data, "MemTotal:");
    CHECK(found && sscanf(found, "MemTotal: %llu kB", &total) == 1 && total > 100000);
    found = strstr(data, "MemAvailable:");
    CHECK(found && sscanf(found, "MemAvailable: %llu kB", &available) == 1 && available && available <= total);
    CHECK(slurp("/proc/stat", data, sizeof(data)) > 0 && sscanf(data, "cpu %llu %*u %*u %llu", &busy, &idle) == 2);
    CHECK(busy + idle > 0 && strstr(data, "\ncpu0 ") && strstr(data, "\nbtime ") && strstr(data, "\nprocs_running "));
    unsigned long long boot = 0;
    found = strstr(data, "\nbtime ");
    if (found) sscanf(found, "\nbtime %llu", &boot);
    struct timespec now;
    clock_gettime(CLOCK_BOOTTIME, &now);
    long long difference = (long long)time(NULL) - (long long)boot - now.tv_sec;
    CHECK(difference >= -3 && difference <= 3);
    unsigned int cpus = 0, processors = 0, listed_cpus = 0;
    for (char *p = data; (p = strstr(p, "\ncpu")); ++p) ++cpus;
    CHECK(slurp("/proc/cpuinfo", data, sizeof(data)) > 0);
    for (char *p = data; (p = strstr(p, "processor\t:")); ++p) ++processors;
    CHECK(strstr(data, "model name\t: ") && strstr(data, " sse2 "));
    DIR *directory = opendir("/sys/devices/system/cpu");
    for (struct dirent *entry; directory && (entry = readdir(directory));)
        listed_cpus += !strncmp(entry->d_name, "cpu", 3) && entry->d_name[3] >= '0' && entry->d_name[3] <= '9';
    if (directory) closedir(directory);
    CHECK(slurp("/sys/devices/system/cpu/online", data, sizeof(data)) > 0 && data[0] == '0');
    CHECK(cpus && listed_cpus >= cpus && processors);
    double one, five, fifteen, up, later;
    int running, all, last;
    CHECK(slurp("/proc/loadavg", data, sizeof(data)) > 0 &&
          sscanf(data, "%lf %lf %lf %d/%d %d", &one, &five, &fifteen, &running, &all, &last) == 6);
    CHECK(running >= 1 && all >= running && last > 0);
    /* lseek ao começo lê de novo; no meio, o texto não muda. */
    int fd = open("/proc/uptime", O_RDONLY);
    memset(line, 0, sizeof(line));
    CHECK(fd >= 0 && read(fd, line, 3) == 3 && read(fd, line + 3, sizeof(line) - 4) > 0 && read(fd, data, 10) == 0);
    CHECK(sscanf(line, "%lf", &up) == 1);
    usleep(60000);
    memset(line, 0, sizeof(line));
    CHECK(lseek(fd, 0, SEEK_SET) == 0 && read(fd, line, sizeof(line) - 1) > 0 && sscanf(line, "%lf", &later) == 1);
    CHECK(later > up && later < up + 30);
    usleep(60000);
    memset(line, 0, sizeof(line));
    CHECK(pread(fd, line, sizeof(line) - 1, 0) > 0 && sscanf(line, "%lf", &up) == 1 && up > later);
    close(fd);
    uname(&name);
    ssize_t length = slurp("/proc/sys/kernel/osrelease", data, sizeof(data));
    CHECK(length == (ssize_t)strlen(name.release) + 1 && !strncmp(data, name.release, strlen(name.release)));
    CHECK(slurp("/proc/version", data, sizeof(data)) > 0 && strstr(data, name.release));
    CHECK(slurp("/proc/sys/kernel/pid_max", data, sizeof(data)) > 0 && atoi(data) > getpid());
    CHECK(slurp("/proc/sys/kernel/random/uuid", data, sizeof(data)) == 37 && data[14] == '4');
    CHECK(slurp("/proc/sys/kernel/random/uuid", other, sizeof(other)) == 37 && strcmp(data, other));
    CHECK(slurp("/proc/sys/kernel/random/boot_id", data, sizeof(data)) == 37);
    CHECK(slurp("/proc/sys/kernel/random/boot_id", other, sizeof(other)) == 37 && !strcmp(data, other));
    CHECK(slurp("/proc/mounts", data, sizeof(data)) > 0 && strstr(data, " / ") && strstr(data, " /proc proc "));
    CHECK(slurp("/proc/self/mountinfo", data, sizeof(data)) > 0 && strstr(data, " - proc "));
    CHECK(slurp("/proc/filesystems", data, sizeof(data)) > 0 && strstr(data, "\text4\n"));
}

static void test_self(void)
{
    stat_line_t s;
    char data[16384], path[512];
    CHECK(read_stat("/proc/self/stat", &s) && s.pid == getpid() && s.state == 'R');
    CHECK(s.parent == getppid() && s.group == getpgrp() && s.session == getsid(0) && s.threads == 1);
    CHECK(s.size > 0 && s.resident > 0 && (unsigned long long)s.resident * 4096 <= s.size);
    ssize_t length = readlink("/proc/self/exe", path, sizeof(path) - 1);
    CHECK(length > 0 && path[0] == '/');
    path[length > 0 ? length : 0] = 0;
    struct stat a, b;
    CHECK(stat("/proc/self/exe", &a) == 0 && stat(path, &b) == 0 && a.st_ino == b.st_ino && S_ISREG(a.st_mode));
    CHECK(!strncmp(strrchr(path, '/') + 1, s.name, strlen(s.name)));
    CHECK(slurp("/proc/self/cmdline", data, sizeof(data)) > 0 && strstr(data, "proc"));
    /* O diretório atual, também como parte de um caminho. */
    char directory[] = "/tmp/proc-XXXXXX", before[512];
    CHECK(getcwd(before, sizeof(before)) && mkdtemp(directory) && chdir(directory) == 0);
    int fd = open("arquivo", O_CREAT | O_RDWR, 0600);
    CHECK(write(fd, "oi", 2) == 2);
    length = readlink("/proc/self/cwd", path, sizeof(path) - 1);
    CHECK(length == (ssize_t)strlen(directory) && !memcmp(path, directory, (size_t)length));
    CHECK(slurp("/proc/self/cwd/arquivo", data, sizeof(data)) == 2);
    CHECK(stat("/proc/self/root/tmp", &a) == 0 && stat("/tmp", &b) == 0 && a.st_ino == b.st_ino);
    /* Descritores. */
    char link[64], expected[600];
    snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
    snprintf(expected, sizeof(expected), "%s/arquivo", directory);
    length = readlink(link, path, sizeof(path) - 1);
    CHECK(length == (ssize_t)strlen(expected) && !memcmp(path, expected, (size_t)length));
    CHECK(lstat(link, &a) == 0 && S_ISLNK(a.st_mode) && stat(link, &a) == 0 && S_ISREG(a.st_mode) && a.st_size == 2);
    CHECK(listed("/proc/self/fd", strrchr(link, '/') + 1, DT_LNK) == 1);
    CHECK(unlink("arquivo") == 0);
    length = readlink(link, path, sizeof(path) - 1);
    CHECK(length > 10 && !memcmp(path + length - 10, " (deleted)", 10));
    close(fd);
    FAILS(readlink(link, path, sizeof(path)), ENOENT);
    int ends[2], event = eventfd(0, 0), null = open("/dev/null", O_RDWR);
    CHECK(pipe(ends) == 0 && fstat(ends[0], &a) == 0);
    snprintf(link, sizeof(link), "/proc/%d/fd/%d", getpid(), ends[0]);
    snprintf(expected, sizeof(expected), "pipe:[%lu]", (unsigned long)a.st_ino);
    length = readlink(link, path, sizeof(path) - 1);
    CHECK(length == (ssize_t)strlen(expected) && !memcmp(path, expected, (size_t)length));
    /* Abrir o link de um pipe dá no mesmo pipe. */
    int again = open(link, O_RDONLY);
    CHECK(again >= 0 && write(ends[1], "x", 1) == 1 && read(again, data, 4) == 1 && data[0] == 'x');
    close(again);
    snprintf(link, sizeof(link), "/proc/self/fd/%d", event);
    length = readlink(link, path, sizeof(path) - 1);
    CHECK(length > 0 && !strncmp(path, "anon_inode:[eventfd", 19));
    snprintf(link, sizeof(link), "/proc/self/fd/%d", null);
    length = readlink(link, path, sizeof(path) - 1);
    CHECK(length == 9 && !memcmp(path, "/dev/null", 9));
    close(ends[0]); close(ends[1]); close(event); close(null);
    CHECK(chdir(before) == 0 && rmdir(directory) == 0);
}

static void test_memory(void)
{
    stat_line_t before, after;
    const size_t size = 8u << 20;
    CHECK(read_stat("/proc/self/stat", &before));
    char *memory = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(read_stat("/proc/self/stat", &after) && after.size >= before.size + size &&
          after.resident < before.resident + 1024);
    for (size_t i = 0; i < size; i += 4096) memory[i] = 1;
    CHECK(read_stat("/proc/self/stat", &after) && after.resident >= before.resident + 1900);
    mprotect(memory, 4096, PROT_READ);
    /* maps cobre o código, a pilha e a área nova, com as permissões certas. */
    FILE *maps = fopen("/proc/self/maps", "r");
    char line[1024], modes[5];
    unsigned long long start, end, last = 0;
    int code = 0, stack = 0, readonly = 0, writable = 0, ordered = 1;
    while (maps && fgets(line, sizeof(line), maps)) {
        if (sscanf(line, "%llx-%llx %4s", &start, &end, modes) != 3) { ordered = 0; break; }
        if (start < last || end <= start) ordered = 0;
        last = end;
#define INSIDE(address) ((uintptr_t)(address) >= start && (uintptr_t)(address) < end)
        if (INSIDE(&test_memory)) code = modes[0] == 'r' && modes[2] == 'x';
        if (INSIDE(&before)) stack = modes[1] == 'w' && strstr(line, "[stack]");
        if (INSIDE(memory)) readonly = modes[0] == 'r' && modes[1] == '-';
        if (INSIDE(memory + 4096)) writable = modes[1] == 'w';
    }
    if (maps) fclose(maps);
    CHECK(maps && ordered && code && stack && readonly && writable);
    munmap(memory, size);
    unsigned long pages = 0, resident = 0;
    char data[256];
    CHECK(slurp("/proc/self/statm", data, sizeof(data)) > 0 && sscanf(data, "%lu %lu", &pages, &resident) == 2);
    CHECK(pages >= resident && resident > 0);
    /* Tempo de CPU. */
    struct timespec first, now;
    clock_gettime(CLOCK_MONOTONIC, &first);
    CHECK(read_stat("/proc/self/stat", &before));
    do clock_gettime(CLOCK_MONOTONIC, &now);
    while ((now.tv_sec - first.tv_sec) * 1000 + (now.tv_nsec - first.tv_nsec) / 1000000 < 500);
    stat_line_t thread;
    CHECK(read_stat("/proc/self/stat", &after) && read_stat("/proc/thread-self/stat", &thread));
    CHECK(after.user > before.user + 25 && after.user < before.user + 100 && thread.user + 20 > after.user);
}

static void test_capabilities(void)
{
    struct { unsigned int version; int pid; } header = { 0, 0 };
    unsigned int data[2][3];
    unsigned long long effective = 1, permitted = 1;
    char text[8192], *found;
    CHECK(syscall(SYS_capget, &header, NULL) == 0 && header.version == 0x20080522);
    CHECK(syscall(SYS_capget, &header, data) == 0);
    CHECK(slurp("/proc/self/status", text, sizeof(text)) > 0);
    CHECK((found = strstr(text, "CapEff:")) && sscanf(found, "CapEff: %llx", &effective) == 1);
    CHECK((found = strstr(text, "CapPrm:")) && sscanf(found, "CapPrm: %llx", &permitted) == 1);
    CHECK(effective == ((unsigned long long)data[1][0] << 32 | data[0][0]));
    CHECK(permitted == ((unsigned long long)data[1][1] << 32 | data[0][1]));
    CHECK(syscall(SYS_capset, &header, data) == 0);
    header.version = 1;
    FAILS(syscall(SYS_capget, &header, data), EINVAL);
    CHECK(header.version == 0x20080522);
    header.pid = 99999999;
    FAILS(syscall(SYS_capget, &header, data), ESRCH);
    CHECK(prctl(PR_CAPBSET_READ, 0) >= 0);
    FAILS(prctl(PR_CAPBSET_READ, 63), EINVAL);
}

static int thread_tid;
static pthread_barrier_t barrier;
static void *other_thread(void *argument)
{
    (void)argument;
    char name[16] = {0}, text[64], expected[64];
    thread_tid = (int)syscall(SYS_gettid);
    prctl(PR_SET_NAME, "ajudante");
    ssize_t length = readlink("/proc/thread-self", text, sizeof(text) - 1);
    text[length > 0 ? length : 0] = 0;
    snprintf(expected, sizeof(expected), "%d/task/%d", getpid(), thread_tid);
    CHECK(!strcmp(text, expected));
    pthread_barrier_wait(&barrier);
    pthread_barrier_wait(&barrier);
    prctl(PR_GET_NAME, name);
    CHECK(!strcmp(name, "de-fora"));
    return NULL;
}

static void test_threads(void)
{
    pthread_t thread;
    stat_line_t s;
    char path[128], data[8192], number[16], original[16] = {0};
    prctl(PR_GET_NAME, original);
    pthread_barrier_init(&barrier, NULL, 2);
    CHECK(pthread_create(&thread, NULL, other_thread, NULL) == 0);
    pthread_barrier_wait(&barrier);
    CHECK(read_stat("/proc/self/stat", &s) && s.threads == 2 && !strcmp(s.name, original));
    snprintf(number, sizeof(number), "%d", thread_tid);
    CHECK(listed("/proc/self/task", number, DT_DIR) == 1);
    snprintf(number, sizeof(number), "%d", getpid());
    CHECK(listed("/proc/self/task", number, DT_DIR) == 1);
    snprintf(path, sizeof(path), "/proc/self/task/%d/stat", thread_tid);
    CHECK(read_stat(path, &s) && s.pid == thread_tid && !strcmp(s.name, "ajudante"));
    snprintf(path, sizeof(path), "/proc/self/task/%d/status", thread_tid);
    char *found;
    int value = 0;
    CHECK(slurp(path, data, sizeof(data)) > 0 && !strncmp(data, "Name:\tajudante\n", 15));
    CHECK((found = strstr(data, "\nTgid:")) && sscanf(found, "\nTgid: %d", &value) == 1 && value == getpid());
    CHECK((found = strstr(data, "\nPid:")) && sscanf(found, "\nPid: %d", &value) == 1 && value == thread_tid);
    CHECK((found = strstr(data, "\nThreads:")) && sscanf(found, "\nThreads: %d", &value) == 1 && value == 2);
    snprintf(path, sizeof(path), "/proc/self/task/%d/comm", thread_tid);
    int fd = open(path, O_RDWR);
    CHECK(fd >= 0 && write(fd, "de-fora", 7) == 7);
    close(fd);
    pthread_barrier_wait(&barrier);
    pthread_join(thread, NULL);
    for (int i = 0; i < 100 && access(path, F_OK) == 0; ++i) usleep(10000);
    FAILS(access(path, F_OK), ENOENT);
    pthread_barrier_destroy(&barrier);
}

static void test_children(void)
{
    stat_line_t s;
    char path[64], data[4096];
    pid_t child = fork();
    if (!child) {
        signal(SIGUSR1, SIG_IGN);
        execl(self_path, "nome-falso", "dorme", "com espaco", NULL);
        _exit(9);
    }
    const char expected[] = "nome-falso\0dorme\0com espaco";
    snprintf(path, sizeof(path), "/proc/%d/cmdline", child);
    ssize_t length = 0;
    for (int i = 0; i < 300; ++i) {
        length = slurp(path, data, sizeof(data));
        if (length == sizeof(expected)) break;
        usleep(10000);
    }
    CHECK(length == sizeof(expected) && !memcmp(data, expected, sizeof(expected)));
    CHECK(reaches(child, 'S') && read_child_stat(child, &s) && s.pid == child && s.parent == getpid());
    /* O nome é o do arquivo, não o argv[0]. */
    CHECK(!strncmp(strrchr(self_path, '/') + 1, s.name, 15));
    snprintf(path, sizeof(path), "/proc/%d/status", child);
    unsigned long long mask = 0;
    char *found;
    CHECK(slurp(path, data, sizeof(data)) > 0 && (found = strstr(data, "SigIgn:")) &&
          sscanf(found, "SigIgn: %llx", &mask) == 1 && (mask >> (SIGUSR1 - 1) & 1));
    CHECK(kill(child, SIGSTOP) == 0 && reaches(child, 'T'));
    CHECK(kill(child, SIGCONT) == 0 && reaches(child, 'S'));
    /* O arquivo aberto de um processo que acabou. */
    snprintf(path, sizeof(path), "/proc/%d/stat", child);
    int open_stat = open(path, O_RDONLY);
    CHECK(kill(child, SIGKILL) == 0 && reaches(child, 'Z'));
    snprintf(path, sizeof(path), "/proc/%d/cmdline", child);
    CHECK(slurp(path, data, sizeof(data)) == 0);
    CHECK(waitpid(child, NULL, 0) == child);
    FAILS(read(open_stat, data, sizeof(data)), ESRCH);
    close(open_stat);
    FAILS(open(path, O_RDONLY), ENOENT);
    snprintf(path, sizeof(path), "%d", child);
    CHECK(listed("/proc", path, -1) == 0);
}

int main(int count, char **arguments)
{
    if (count > 1 && !strcmp(arguments[1], "dorme")) { pause(); return 0; }
    ssize_t length = readlink("/proc/self/exe", self_path, sizeof(self_path) - 1);
    if (length <= 0) { printf("PROC: 1 falhas em 1 verificacoes (/proc/self/exe)\n"); return 1; }
    setvbuf(stdout, NULL, _IOLBF, 0);
    test_tree();
    test_system();
    test_self();
    test_memory();
    test_capabilities();
    test_threads();
    test_children();
    printf("PROC: %d falhas em %d verificacoes\n", failures, checks);
    return failures != 0;
}
