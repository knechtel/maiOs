/* Arquivos no maiOS: diretório atual, /tmp, permissões, datas, openat e rename.
 * Roda DENTRO do sistema (ver tools/tests/guest_test.py), e também no Linux, como
 * root (unshare -r), que serve de referência para o comportamento esperado. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int failures, checks;
#define CHECK(condition) do { ++checks; if (!(condition)) { ++failures; \
    printf("FALHOU %s:%d: %s (errno %d)\n", __func__, __LINE__, #condition, errno); } } while (0)
#define FAILS(call, error) CHECK((errno = 0, (call) < 0) && errno == (error))

static char self[512], base[256];

static int reap(pid_t child)
{
    int status = -1;
    while (waitpid(child, &status, 0) < 0 && errno == EINTR) {}
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}
static void put(const char *path, const char *text, int mode)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, mode);
    CHECK(fd >= 0);
    CHECK(write(fd, text, strlen(text)) == (ssize_t)strlen(text));
    CHECK(close(fd) == 0);
}
static int holds(const char *path, const char *text)
{
    char data[256];
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    ssize_t size = read(fd, data, sizeof(data));
    close(fd);
    return size == (ssize_t)strlen(text) && !memcmp(data, text, (size_t)size);
}
static unsigned mode_of(const char *path)
{
    struct stat info;
    return stat(path, &info) ? 0xffffu : info.st_mode & 07777;
}
static int directory_is(const char *path)
{
    char now[512];
    if (getcwd(now, sizeof(now)) && !strcmp(now, path)) return 1;
    printf("diretorio: %s, esperado %s\n", now, path);
    return 0;
}

static void test_directory(void)
{
    char path[512];
    CHECK(mkdir("cwd", 0755) == 0 && mkdir("cwd/sub", 0755) == 0);
    /* O chdir do filho não mexe no pai, e o filho herda o do pai. */
    pid_t child = fork();
    if (!child) _exit(chdir("cwd/sub") || !getcwd(path, sizeof(path)) || !strstr(path, "/cwd/sub"));
    CHECK(reap(child) == 0 && directory_is(base));
    CHECK(chdir("cwd") == 0);
    child = fork();
    if (!child) _exit(access("sub", F_OK) != 0);
    CHECK(reap(child) == 0);
    int above = open("..", O_RDONLY | O_DIRECTORY);
    CHECK(above >= 0 && fchdir(above) == 0 && directory_is(base));
    close(above);
    put("arquivo", "x", 0644);
    FAILS(chdir("arquivo"), ENOTDIR);
    FAILS(chdir("nada"), ENOENT);
    CHECK(symlink("cwd/sub", "atalho") == 0 && chdir("atalho") == 0);
    snprintf(path, sizeof(path), "%s/cwd/sub", base);
    CHECK(directory_is(path) && chdir(base) == 0);
    /* Renomear um diretório acima do atual leva o processo junto. */
    CHECK(chdir("cwd/sub") == 0 && rename("../../cwd", "../../cwd2") == 0);
    snprintf(path, sizeof(path), "%s/cwd2/sub", base);
    CHECK(directory_is(path) && chdir(base) == 0);
    CHECK(rmdir("cwd2/sub") == 0 && rmdir("cwd2") == 0 && unlink("atalho") == 0 && unlink("arquivo") == 0);
}

static void test_temporary(void)
{
    char *none[] = { "x", NULL };
    CHECK(chdir("/tmp") == 0 && directory_is("/tmp"));
    CHECK(mkdir("maios-teste", 0755) == 0 && chdir("maios-teste") == 0 && directory_is("/tmp/maios-teste"));
    put("a", "conteudo", 0644);
    CHECK(holds("a", "conteudo") && holds("/tmp/maios-teste/a", "conteudo") && holds("./../maios-teste/a", "conteudo"));
    CHECK(mkdir("d", 0755) == 0 && rename("a", "d/a") == 0 && holds("d/a", "conteudo"));
    /* Links que atravessam os dois sistemas de arquivos, nos dois sentidos. */
    char target[600];
    put("d/b", "b", 0644);
    CHECK(symlink("/tmp/maios-teste/d", "volta") == 0 && holds("volta/b", "b"));
    snprintf(target, sizeof(target), "%s/para-tmp", base);
    CHECK(symlink("/tmp/maios-teste", target) == 0);
    strcat(target, "/d/a");
    CHECK(holds(target, "conteudo"));
    snprintf(target, sizeof(target), "%s/no-disco", base);
    put(target, "disco", 0644);
    CHECK(symlink(target, "disco") == 0 && holds("disco", "disco"));
    CHECK(unlink(target) == 0);
    snprintf(target, sizeof(target), "%s/para-tmp", base);
    CHECK(unlink(target) == 0);
    /* Um programa iniciado com o diretório em /tmp. */
    put("script", "", 0755);
    FILE *file = fopen("script", "w");
    fprintf(file, "#!%s ok\n", self);
    fclose(file);
    pid_t child = fork();
    if (!child) { execv("./script", none); _exit(errno); }
    CHECK(reap(child) == 42);
    /* Nomes longos, que o /tmp recusava. */
    char name[201];
    memset(name, 'n', 200); name[200] = 0;
    put(name, "longo", 0600);
    CHECK(holds(name, "longo") && mode_of(name) == 0600 && unlink(name) == 0);
    CHECK(unlink("script") == 0 && unlink("disco") == 0 && unlink("volta") == 0);
    CHECK(unlink("d/a") == 0 && unlink("d/b") == 0 && rmdir("d") == 0);
    CHECK(chdir(base) == 0 && rmdir("/tmp/maios-teste") == 0);
}

static void permissions(const char *directory)
{
    char *none[] = { "x", NULL };
    struct stat info;
    CHECK(chdir(directory) == 0);
    mode_t old = umask(027);
    put("p", "", 0666);
    CHECK(mode_of("p") == 0640 && mkdir("pd", 0777) == 0 && mode_of("pd") == 0750 && rmdir("pd") == 0);
    CHECK(umask(old) == 027);
    FILE *file = fopen("p", "w");
    fprintf(file, "#!%s ok\n", self);
    fclose(file);
    CHECK(mode_of("p") == 0640 && access("p", R_OK | W_OK) == 0);
    FAILS(access("p", X_OK), EACCES);
    pid_t child = fork();
    if (!child) { execv("./p", none); _exit(errno); }
    CHECK(reap(child) == EACCES);
    CHECK(chmod("p", 0700) == 0 && mode_of("p") == 0700 && access("p", X_OK) == 0);
    child = fork();
    if (!child) { execv("./p", none); _exit(errno); }
    CHECK(reap(child) == 42);
    int fd = open("p", O_RDONLY);
    CHECK(fchmod(fd, 0604) == 0 && fstat(fd, &info) == 0 && (info.st_mode & 07777) == 0604);
    close(fd);
    CHECK(fchmodat(AT_FDCWD, "p", 0711, 0) == 0 && mode_of("p") == 0711);
    CHECK(stat("p", &info) == 0 && S_ISREG(info.st_mode) && info.st_uid == 0 && info.st_gid == 0 && info.st_nlink == 1);
    FAILS(chmod("nada", 0600), ENOENT);
    child = fork();
    if (!child) { execv(".", none); _exit(errno); }
    CHECK(reap(child) == EACCES);
    CHECK(unlink("p") == 0 && chdir(base) == 0);
}
static void test_permissions(void) { permissions(base); permissions("/tmp"); }

static void test_times(void)
{
    static const char *const paths[] = { "hora", "/tmp/maios-hora" };
    for (int i = 0; i < 2; ++i) {
        struct stat before, after;
        time_t now = time(NULL);
        put(paths[i], "1", 0644);
        CHECK(stat(paths[i], &before) == 0 && before.st_mtime >= now - 1 && before.st_mtime <= now + 2);
        struct timespec times[2] = { { 1000000000, 0 }, { 1100000000, 0 } };
        int fd = open(paths[i], O_RDWR);
        CHECK(write(fd, "22", 2) == 2 && futimens(fd, times) == 0 && close(fd) == 0);
        CHECK(stat(paths[i], &after) == 0 && after.st_mtime == 1100000000 && after.st_atime == 1000000000 && after.st_size == 2);
        /* O stat antes e depois do close são iguais (o git compara os dois). */
        fd = open(paths[i], O_RDWR);
        CHECK(write(fd, "333", 3) == 3 && fstat(fd, &before) == 0 && close(fd) == 0);
        CHECK(stat(paths[i], &after) == 0 && before.st_mtime == after.st_mtime && before.st_size == after.st_size &&
              before.st_ino == after.st_ino && before.st_mtime >= now - 1);
        CHECK(chmod(paths[i], 0600) == 0 && stat(paths[i], &before) == 0 && before.st_mtime == after.st_mtime);
        CHECK(utimensat(AT_FDCWD, paths[i], NULL, 0) == 0 && unlink(paths[i]) == 0);
        FAILS(utimensat(AT_FDCWD, paths[i], NULL, 0), ENOENT);
    }
}

static void test_at(void)
{
    struct stat info;
    CHECK(mkdir("at", 0755) == 0);
    int directory = open("at", O_RDONLY | O_DIRECTORY);
    CHECK(directory >= 0);
    int fd = openat(directory, "f", O_CREAT | O_EXCL | O_WRONLY, 0644);
    CHECK(fd >= 0 && write(fd, "at", 2) == 2 && close(fd) == 0 && holds("at/f", "at"));
    FAILS(openat(directory, "f", O_CREAT | O_EXCL | O_WRONLY, 0644), EEXIST);
    FAILS(openat(1000, "f", O_RDONLY), EBADF);
    CHECK(mkdirat(directory, "s", 0700) == 0 && fstatat(directory, "s", &info, 0) == 0 && S_ISDIR(info.st_mode));
    CHECK(symlinkat("f", directory, "l") == 0 && fstatat(directory, "l", &info, AT_SYMLINK_NOFOLLOW) == 0 && S_ISLNK(info.st_mode) && info.st_size == 1);
    CHECK(fstatat(directory, "l", &info, 0) == 0 && S_ISREG(info.st_mode) && info.st_size == 2);
    CHECK(lstat("at/l", &info) == 0 && S_ISLNK(info.st_mode));
    char target[8];
    CHECK(readlinkat(directory, "l", target, sizeof(target)) == 1 && target[0] == 'f');
    FAILS(readlink("at/f", target, sizeof(target)), EINVAL);
    FAILS(openat(directory, "l", O_RDONLY | O_NOFOLLOW), ELOOP);
    CHECK(renameat(directory, "f", directory, "s/g") == 0 && holds("at/s/g", "at"));
    FAILS(fstatat(directory, "l", &info, 0), ENOENT);
    CHECK(linkat(directory, "s/g", directory, "h", 0) == 0 && stat("at/h", &info) == 0 && info.st_nlink == 2);
    FAILS(link("at/h", "at/s/g"), EEXIST);
    FAILS(unlinkat(directory, "s", 0), EISDIR);
    FAILS(unlinkat(directory, "s", AT_REMOVEDIR), ENOTEMPTY);
    FAILS(unlinkat(directory, "h", AT_REMOVEDIR), ENOTDIR);
    CHECK(unlinkat(directory, "s/g", 0) == 0 && stat("at/h", &info) == 0 && info.st_nlink == 1 && holds("at/h", "at"));
    CHECK(unlinkat(directory, "h", 0) == 0 && unlinkat(directory, "l", 0) == 0 && unlinkat(directory, "s", AT_REMOVEDIR) == 0);
    FAILS(open("at/h/x", O_RDONLY), ENOENT);
    CHECK(close(directory) == 0 && rmdir("at") == 0);
    /* Destinos em volta do limite de 60 bytes guardados no próprio inode. */
    for (size_t size = 59; size <= 61; ++size) {
        char name[62] = "", read_back[80];
        memset(name, 's', size);
        CHECK(symlink(name, "longo") == 0 && readlink("longo", read_back, sizeof(read_back)) == (ssize_t)size);
        CHECK(!memcmp(name, read_back, size) && lstat("longo", &info) == 0 && info.st_size == (off_t)size);
        CHECK(unlink("longo") == 0);
    }
    CHECK(symlink("ciclo", "ciclo") == 0);
    FAILS(open("ciclo", O_RDONLY), ELOOP);
    CHECK(unlink("ciclo") == 0);
}

static void test_rename(void)
{
    struct stat one, two;
    CHECK(mkdir("r1", 0755) == 0 && mkdir("r2", 0755) == 0 && mkdir("r1/d", 0755) == 0);
    put("r1/d/f", "f", 0755);
    CHECK(rename("r1/d", "r2/d") == 0 && holds("r2/d/f", "f") && mode_of("r2/d/f") == 0755);
    CHECK(stat("r2/d/..", &one) == 0 && stat("r2", &two) == 0 && one.st_ino == two.st_ino && two.st_nlink >= 1);
    FAILS(rename("r2", "r2/d/x"), EINVAL);
    FAILS(rename("nada", "r1/x"), ENOENT);
    put("r1/velho", "velho", 0644);
    put("r1/novo", "novo", 0644);
    CHECK(rename("r1/novo", "r1/velho") == 0 && holds("r1/velho", "novo") && access("r1/novo", F_OK) < 0);
    FAILS(rename("r1/velho", "r2/d"), EISDIR);
    FAILS(rename("r2/d", "r1/velho"), ENOTDIR);
    FAILS(rename("r1", "r2"), ENOTEMPTY);
    FAILS(renameat2(AT_FDCWD, "r1/velho", AT_FDCWD, "r2/d/f", RENAME_NOREPLACE), EEXIST);
    /* Renomear um arquivo aberto e ainda não gravado. */
    int fd = open("r1/log", O_WRONLY | O_CREAT, 0644);
    CHECK(write(fd, "a", 1) == 1 && rename("r1/log", "r2/log") == 0 && write(fd, "b", 1) == 1 && close(fd) == 0);
    CHECK(holds("r2/log", "ab") && access("r1/log", F_OK) < 0);
    CHECK(unlink("r1/velho") == 0 && unlink("r2/log") == 0 && unlink("r2/d/f") == 0 && rmdir("r2/d") == 0);
    CHECK(rmdir("r1") == 0 && rmdir("r2") == 0);
}

static void test_open_files(void)
{
    char data[8] = "";
    struct stat info;
    /* Apagado enquanto aberto: continua utilizável e não reaparece no close. */
    int fd = open("u", O_RDWR | O_CREAT, 0644);
    CHECK(write(fd, "abc", 3) == 3 && unlink("u") == 0 && fstat(fd, &info) == 0 && info.st_nlink == 0);
    put("outro", "outro", 0644); /* pode receber o mesmo inode */
    CHECK(write(fd, "def", 3) == 3 && lseek(fd, 0, SEEK_SET) == 0 && read(fd, data, 6) == 6 && !memcmp(data, "abcdef", 6));
    CHECK(close(fd) == 0 && access("u", F_OK) < 0 && holds("outro", "outro") && unlink("outro") == 0);
    /* Dois processos acrescentando ao mesmo log, abertos separadamente. */
    int one = open("log", O_WRONLY | O_CREAT | O_APPEND, 0644), two = open("log", O_WRONLY | O_APPEND);
    int reader = open("log", O_RDONLY);
    CHECK(write(one, "1", 1) == 1 && write(two, "2", 1) == 1 && write(one, "3", 1) == 1);
    CHECK(read(reader, data, 8) == 3 && !memcmp(data, "123", 3) && stat("log", &info) == 0 && info.st_size == 3);
    CHECK(close(one) == 0 && close(two) == 0 && close(reader) == 0 && holds("log", "123"));
    /* Buraco: o que foi pulado é zero. */
    fd = open("log", O_RDWR | O_TRUNC);
    CHECK(pwrite(fd, "z", 1, 5000) == 1 && close(fd) == 0);
    fd = open("log", O_RDONLY);
    CHECK(pread(fd, data, 2, 4999) == 2 && data[0] == 0 && data[1] == 'z' && close(fd) == 0 && unlink("log") == 0);
}

static void test_listing(void)
{
    enum { COUNT = 1100 }; /* mais que as 1024 entradas que o getdents via */
    char name[32];
    CHECK(mkdir("ls", 0755) == 0 && chdir("ls") == 0);
    for (int i = 0; i < COUNT; ++i) {
        snprintf(name, sizeof(name), "arquivo-%d", i);
        int fd = open(name, O_WRONLY | O_CREAT, 0644);
        if (fd < 0) { CHECK(fd >= 0); break; }
        close(fd);
    }
    CHECK(mkdir("dir", 0755) == 0 && symlink("dir", "link") == 0);
    DIR *directory = opendir(".");
    int files = 0, others = 0;
    for (struct dirent *entry; (entry = readdir(directory));) {
        struct stat info;
        if (entry->d_name[0] == '.') continue;
        if (entry->d_type == DT_REG) ++files;
        else if (entry->d_type == (strcmp(entry->d_name, "dir") ? DT_LNK : DT_DIR)) ++others;
        if (files % 100 == 0) CHECK(lstat(entry->d_name, &info) == 0 && info.st_ino == entry->d_ino);
        /* Apagar durante a leitura não pula entradas. */
        if (entry->d_type == DT_REG) unlink(entry->d_name);
    }
    closedir(directory);
    CHECK(files == COUNT && others == 2);
    CHECK(rmdir("dir") == 0 && unlink("link") == 0 && chdir(base) == 0 && rmdir("ls") == 0);
}

static void test_descriptors(void)
{
    int ends[2];
    char byte;
    struct stat info;
    CHECK(pipe2(ends, O_CLOEXEC) == 0 && fcntl(ends[1], F_GETFD) == FD_CLOEXEC);
    CHECK(fstat(ends[0], &info) == 0 && S_ISFIFO(info.st_mode));
    FAILS(lseek(ends[0], 0, SEEK_CUR), ESPIPE);
    /* O execve fecha a cópia do filho: a leitura termina com ele ainda vivo. */
    int hold[2];
    CHECK(pipe(hold) == 0 && fcntl(hold[0], F_GETFD) == 0);
    pid_t child = fork();
    if (!child) { dup2(hold[0], 0); close(hold[1]); execl(self, self, "wait", NULL); _exit(99); }
    close(ends[1]);
    close(hold[0]);
    CHECK(read(ends[0], &byte, 1) == 0);
    close(hold[1]);
    CHECK(reap(child) == 0);
    close(ends[0]);
    CHECK(pipe(ends) == 0);
    /* Cabem 64 KiB sem leitor: o bash conta com isso nos here-documents. */
    static char whole[65536];
    CHECK(fcntl(ends[1], F_GETPIPE_SZ) == 65536);
    CHECK(write(ends[1], whole, sizeof(whole)) == sizeof(whole));
    for (size_t left = sizeof(whole); left;) {
        ssize_t size = read(ends[0], whole, left);
        if (size <= 0) { CHECK(size > 0); break; }
        left -= (size_t)size;
    }
    /* Uma escrita maior que o pipe espera o leitor, sem EAGAIN nem escrita parcial. */
    child = fork();
    if (!child) {
        static char block[300000];
        memset(block, 'p', sizeof(block));
        close(ends[0]);
        _exit(write(ends[1], block, sizeof(block)) != sizeof(block));
    }
    long total = 0;
    static char data[7000];
    while (total < 300000) {
        ssize_t size = read(ends[0], data, sizeof(data));
        if (size <= 0) break;
        total += size;
    }
    CHECK(total == 300000 && reap(child) == 0);
    char path[32];
    snprintf(path, sizeof(path), "/dev/fd/%d", ends[1]);
    int copy = open(path, O_WRONLY);
    CHECK(copy >= 0 && write(copy, "x", 1) == 1 && read(ends[0], &byte, 1) == 1 && byte == 'x');
    close(copy); close(ends[0]); close(ends[1]);
}

int main(int argc, char **argv)
{
    char byte;
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc > 1 && !strcmp(argv[1], "ok")) return 42;
    if (argc > 1 && !strcmp(argv[1], "wait")) return read(0, &byte, 1) != 0;
    ssize_t length = readlink("/proc/self/exe", self, sizeof(self) - 1);
    CHECK(length > 0);
    CHECK(mkdir("teste-arquivos", 0755) == 0 && chdir("teste-arquivos") == 0 && getcwd(base, sizeof(base)));
    static const struct { const char *name; void (*run)(void); } tests[] = {
        { "diretorio", test_directory }, { "tmp", test_temporary }, { "permissoes", test_permissions },
        { "datas", test_times }, { "at", test_at }, { "rename", test_rename },
        { "abertos", test_open_files }, { "listagem", test_listing }, { "descritores", test_descriptors },
    };
    for (unsigned i = 0; i < sizeof(tests) / sizeof(tests[0]); ++i) {
        int before = failures;
        printf("teste %s\n", tests[i].name);
        tests[i].run();
        printf("teste %s: %s\n", tests[i].name, failures == before ? "ok" : "FALHOU");
    }
    CHECK(chdir("..") == 0 && rmdir("teste-arquivos") == 0);
    /* Fica no disco de teste do maiOS para o e2fsck conferir o destino de 60 bytes. */
    struct utsname system;
    if (uname(&system) == 0 && !strcmp(system.nodename, "maiOS"))
        CHECK(symlink("123456789012345678901234567890123456789012345678901234567890", "link60") == 0);
    printf("ARQUIVOS: %d falhas em %d verificacoes\n", failures, checks);
    return failures != 0;
}
