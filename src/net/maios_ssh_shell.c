#include <stddef.h>
#include <stdint.h>
#include "linux_compat.h"

static char line[512];
static char cwd[256];
static char prompt[] = "maiOs$ ";
static char help_text[] = "Comandos: help, pwd, cd [DIR], ls [DIR], echo TEXTO, clear, django-admin runserver &, python-stop, exit\n";
static char no_such_file[] = "Comando/arquivo nao encontrado.\n";
static char newline[] = "\n";
static char clear_screen[] = "\033[2J\033[H";

static long syscall3(long number, long first, long second, long third)
{
    long result;
    __asm__ volatile ("syscall" : "=a"(result)
                      : "a"(number), "D"(first), "S"(second), "d"(third)
                      : "rcx", "r11", "memory");
    return result;
}

/* Ctrl+C does not end the shell: the handler only interrupts the read, which
 * then returns EINTR and the loop shows a new prompt. */
static void interrupted(int number) { (void)number; }
void signal_restorer(void);
__asm__(".text\n.globl signal_restorer\nsignal_restorer: movl $15, %eax\nsyscall\n");

static void catch_interrupt(unsigned int number)
{
    struct { void (*handler)(int); unsigned long flags; void (*restorer)(void); unsigned long mask; }
        action = { interrupted, 0x04000000ul /* SA_RESTORER */, signal_restorer, 0 };
    register long size __asm__("r10") = 8;
    long result;
    __asm__ volatile ("syscall" : "=a"(result)
                      : "a"(13L), "D"((long)number), "S"(&action), "d"(0L), "r"(size)
                      : "rcx", "r11", "memory");
    (void)result;
}

static size_t length(const char *text)
{
    size_t size = 0;
    while (text[size]) ++size;
    return size;
}

static void write_text(const char *text)
{
    size_t size = length(text);
    while (size) {
        long written = syscall3(1, 1, (long)text, (long)size);
        if (written <= 0) return;
        text += written;
        size -= (size_t)written;
    }
}

static int equals(const char *left, const char *right)
{
    size_t i = 0;
    while (left[i] && right[i] && left[i] == right[i]) ++i;
    return left[i] == 0 && right[i] == 0;
}

static void django_admin(char *argument)
{
    char *option = argument;
    while (*option && *option != ' ' && *option != '\t') ++option;
    if (*option) {
        *option++ = 0;
        while (*option == ' ' || *option == '\t') ++option;
    }
    char *end = option + length(option);
    while (end > option && (end[-1] == ' ' || end[-1] == '\t')) *--end = 0;
    if (!equals(argument, "runserver") || !equals(option, "&")) {
        write_text("Uso: django-admin runserver &\n");
        return;
    }

    long result = syscall3(MAIOS_SYS_DJANGO_RUNSERVER, 0, 0, 0);
    if (result == 0)
        write_text("Django iniciando em segundo plano na porta 8070. Use python-stop para encerrar.\n");
    else if (result == -16)
        write_text("Ja existe uma tarefa Python em segundo plano.\n");
    else if (result == -98)
        write_text("A porta 8070 esta em uso.\n");
    else
        write_text("Nao foi possivel iniciar a tarefa Django.\n");
}

static void list_directory(const char *path)
{
    struct linux_dirent64 {
        uint64_t ino;
        int64_t offset;
        uint16_t record_length;
        uint8_t type;
        char name[];
    };
    static _Alignas(struct linux_dirent64) unsigned char entries[1024];
    long fd = syscall3(2, (long)path, 0x10000, 0); /* O_DIRECTORY */
    if (fd < 0) {
        write_text("ls: nao foi possivel abrir o diretorio\n");
        return;
    }

    long count;
    while ((count = syscall3(217, fd, (long)entries, sizeof(entries))) > 0) {
        for (size_t position = 0; position < (size_t)count;) {
            const struct linux_dirent64 *entry =
                (const struct linux_dirent64 *)(entries + position);
            if (entry->name[0] != '.') {
                write_text(entry->name);
                write_text(newline);
            }
            position += entry->record_length;
        }
    }
    (void)syscall3(3, fd, 0, 0);
    if (count < 0) write_text("ls: erro ao ler o diretorio\n");
}

void _start(void)
{
    catch_interrupt(2); /* SIGINT */
    catch_interrupt(3); /* SIGQUIT */
    write_text("maiOs SSH shell (experimental)\n");
    for (;;) {
        write_text(prompt);
        long count;
        do {
            count = syscall3(0, 0, (long)line, sizeof(line) - 1);
            if (count == -11) (void)syscall3(24, 0, 0, 0); /* EAGAIN */
        } while (count == -11);
        if (count == -4) { write_text(newline); continue; } /* Ctrl+C */
        if (count <= 0) break;
        line[count] = 0;
        while (count > 0 && (line[count - 1] == '\n' || line[count - 1] == '\r'))
            line[--count] = 0;
        char *command = line;
        while (*command == ' ' || *command == '\t') ++command;
        if (!*command) continue;
        char *argument = command;
        while (*argument && *argument != ' ' && *argument != '\t') ++argument;
        if (*argument) {
            *argument++ = 0;
            while (*argument == ' ' || *argument == '\t') ++argument;
        }

        if (equals(command, "exit")) break;
        if (equals(command, "help")) write_text(help_text);
        else if (equals(command, "pwd")) {
            long result = syscall3(79, (long)cwd, sizeof(cwd), 0);
            if (result < 0) write_text("pwd: erro\n");
            else { write_text(cwd); write_text(newline); }
        } else if (equals(command, "cd")) {
            if (syscall3(80, (long)(*argument ? argument : "/"), 0, 0) < 0)
                write_text("cd: diretorio nao encontrado\n");
        } else if (equals(command, "ls")) {
            list_directory(*argument ? argument : ".");
        } else if (equals(command, "echo")) {
            write_text(argument); write_text(newline);
        } else if (equals(command, "django-admin")) {
            django_admin(argument);
        } else if (equals(command, "python-stop") && !*argument) {
            if (syscall3(MAIOS_SYS_DJANGO_STOP, 0, 0, 0) == 0)
                write_text("Solicitado o encerramento do servidor Django.\n");
            else write_text("Nenhum servidor Django iniciado pelo SSH esta ativo.\n");
        } else if (equals(command, "clear")) write_text(clear_screen);
        else write_text(no_such_file);
    }
    (void)syscall3(60, 0, 0, 0);
    for (;;) __asm__ volatile ("pause");
}
