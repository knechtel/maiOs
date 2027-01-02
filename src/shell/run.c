/* Execução de programas Linux (ELF) pelo terminal, com busca no PATH. */
#include "console.h"
#include "gui.h"
#include "linux_elf.h"
#include "linux_fs.h"
#include "scheduler.h"
#include "shell.h"
#include "system.h"

/* Set by vi: the program gets its own screen, and the shell screen comes
 * back when it exits (console_reset leaves the alternate screen). */
uint8_t run_linux_full_screen;
static uint8_t run_linux_quiet;

int64_t run_linux_launch(const linux_launch_t *launch, void (*finished)(int status))
{
    console_shared = 1;
    linux_launch_t program = *launch;
    program.console = (uint8_t)(console - consoles);
    int64_t pid = linux_launch(&program);
    if (pid < 0) return pid;
    console_reset();
    console->program = (uint32_t)pid;
    console->finished = finished;
    return pid;
}

/* No desktop o programa fica com o terminal e o resto continua; no modo texto,
 * espera aqui. */
void run_linux_wait(void)
{
    if (gui_desktop_active) return;
    int status = console_program_wait(console->program);
    run_linux_finished(status);
    console_program_unread(console);
}

void run_linux_finished(int status)
{
    void (*finished)(int) = console->finished;
    uint8_t silent = console->quiet || console->full_screen;
    console->program = 0;
    console->finished = 0;
    console->quiet = console->full_screen = 0;
    console_reset();
    if (!finished && !status && silent) return;
    if (console->x) put_char('\n'); /* after "^C" or an unfinished line */
    if (finished) { finished(status); return; }
    print("Processo encerrado com codigo "); print_u32((uint32_t)status); put_char('\n');
}

int run_linux_program(const char *const *arguments, size_t argument_count, volatile uint32_t *running)
{
    int job = pacman_job_current(), status;
    console_shared = 1;
    int64_t pid = linux_launch(&(linux_launch_t){ .arguments = arguments, .argument_count = argument_count,
        .console = job ? LINUX_CONSOLE_CAPTURE : (uint8_t)(console - consoles) });
    if (pid < 0) return -1;
    *running = (uint32_t)pid;
    if (job) (void)linux_launch_wait((uint32_t)pid, UINT64_MAX, &status);
    else {
        console_reset();
        status = console_program_wait((uint32_t)pid);
        console_reset();
    }
    *running = 0;
    return status;
}

static void print_launch_error(int64_t error, const char *missing_message)
{
    if (linux_elf_refused_fixed_dynamic())
        print("Executavel nao-PIE (endereco fixo baixo, como o gcc do Arch): o maiOS\n"
              "so carrega programas PIE. Para compilar C, use o clang (pacman -S clang).\n");
    else if (error == -2) print(linux_launch_script() ? "Interpretador do script nao encontrado.\n" : missing_message);
    else if (error == -5) print("Erro ao ler executavel do ext4.\n");
    else if (error == -7) print("Argumentos demais.\n");
    else if (error == -11) print("Limite de processos atingido; feche algum programa.\n");
    else if (error == -12) print("Memoria insuficiente para carregar o executavel.\n");
    else if (error == -13 || error == -21) print("Nao e um arquivo executavel.\n");
    else if (error == -40) print("O interpretador do script tambem e um script; nao suportado.\n");
    else print("ELF invalido, interpretador ausente ou recurso incompativel.\n");
}

void run_linux_file(char *command_arguments, const char *missing_message)
{
    uint8_t full_screen = run_linux_full_screen && gui_desktop_active, quiet = run_linux_quiet;
    run_linux_full_screen = run_linux_quiet = 0;
    const char *arguments[64];
    size_t argument_count = 0;
    char *cursor = command_arguments;
    while (argument_count < sizeof(arguments) / sizeof(arguments[0])) {
        char *argument = next_argument(&cursor);
        if (!argument) break;
        arguments[argument_count++] = argument;
    }
    if (!argument_count || next_argument(&cursor)) {
        print("Uso: run EXECUTAVEL [ARGUMENTOS...]\n");
        return;
    }
    scheduler_critical_enter(); /* a mensagem sai antes do que o programa escrever */
    int64_t pid = run_linux_launch(&(linux_launch_t){ .arguments = arguments, .argument_count = argument_count }, 0);
    if (pid >= 0) {
        console->quiet = quiet;
        console->full_screen = full_screen;
        if (full_screen) {
            static const char enter[] = "\033[?1049h\033[H\033[2J";
            maios_linux_console_write(enter, sizeof(enter) - 1);
        } else if (!quiet) print("Iniciando ELF64 Linux...\n");
    }
    scheduler_critical_leave();
    if (pid < 0) print_launch_error(pid, missing_message);
    else run_linux_wait();
}

/* Unknown shell commands are looked up like a PATH (/usr/local/bin, /usr/bin,
 * /bin), so programs installed with pacman run by name: "nano arquivo.txt". */
/* 1 se DIRECTORY/NAME existe e é arquivo ou link. Muda o diretório atual. */
static int path_has_program(const char *directory, const char *name)
{
    return ext4_chdir(directory) && (ext4_entry_type(name) == 1 || ext4_entry_type(name) == 3);
}

/* Diretório de executáveis dos gems do usuário (gem install põe o rails, por
 * exemplo, em /.local/share/gem/ruby/3.4.0/bin), sem fixar a versão do Ruby. */
static int gem_bin_with_program(const char *name, char *directory, size_t capacity)
{
    static const char base[] = "/.local/share/gem/ruby/";
    static ext4_entry_t versions[8];
    if (!ext4_chdir(base)) return 0;
    int count = ext4_list(versions, sizeof(versions) / sizeof(versions[0]));
    if (count > (int)(sizeof(versions) / sizeof(versions[0])))
        count = (int)(sizeof(versions) / sizeof(versions[0]));
    for (int i = 0; i < count; ++i) {
        if (!versions[i].directory) continue;
        size_t used = 0;
        for (const char *p = base; *p && used + 1 < capacity; ++p) directory[used++] = *p;
        for (const char *p = versions[i].name; *p && used + 1 < capacity; ++p) directory[used++] = *p;
        for (const char *p = "/bin/"; *p && used + 1 < capacity; ++p) directory[used++] = *p;
        directory[used] = 0;
        if (path_has_program(directory, name)) return 1;
    }
    return 0;
}

int run_from_path(const char *command)
{
    static const char *const directories[] = {"/usr/local/bin/", "/usr/bin/", "/bin/"};
    if (!disk_ready) return 0;
    if (command[0] == '/' || (command[0] == '.' && command[1] == '/') ||
        (command[0] == '.' && command[1] == '.' && command[2] == '/')) {
        /* Caminho explícito, como num shell: /caminho/programa ARGS. */
        char invocation[INPUT_SIZE + 32];
        size_t used = 0;
        while (command[used] && used + 1 < sizeof(invocation)) {
            invocation[used] = command[used];
            ++used;
        }
        invocation[used] = 0;
        size_t path_length = 0;
        while (invocation[path_length] && invocation[path_length] != ' ') ++path_length;
        invocation[path_length] = 0;
        uint32_t inode;
        ext4_info_t info;
        int denied = ext4_inode_number(invocation, &inode) && ext4_inode_info(inode, &info) &&
                     !(info.mode & 0111);
        if (denied) {
            print("Permissao negada: o arquivo nao e executavel (chmod +x ou run ARQUIVO).\n");
            return 1;
        }
        invocation[path_length] = command[path_length];
        run_linux_file(invocation, "Executavel nao encontrado.\n");
        return 1;
    }
    size_t name_length = 0;
    while (command[name_length] && command[name_length] != ' ') {
        char c = command[name_length];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              c == '-' || c == '_' || c == '.' || c == '+')) return 0;
        ++name_length;
    }
    if (!name_length || name_length > 63) return 0;
    char original[1100];
    if (!ext4_pwd(original, sizeof(original))) return 0;
    char leaf[64];
    for (size_t i = 0; i < name_length; ++i) leaf[i] = command[i];
    leaf[name_length] = 0;
    char directory[160];
    int found = 0;
    for (size_t d = 0; d < sizeof(directories) / sizeof(directories[0]) && !found; ++d) {
        size_t n = 0;
        for (const char *p = directories[d]; *p; ++p) directory[n++] = *p;
        directory[n] = 0;
        found = path_has_program(directory, leaf);
    }
    if (!found) found = gem_bin_with_program(leaf, directory, sizeof(directory));
    (void)ext4_chdir(original);
    if (!found) return 0;
    char invocation[INPUT_SIZE + 192];
    size_t used = 0;
    for (const char *p = directory; *p; ++p) invocation[used++] = *p;
    for (size_t i = 0; command[i] && used + 1 < sizeof(invocation); ++i)
        invocation[used++] = command[i];
    invocation[used] = 0;
    run_linux_quiet = 1;
    run_linux_file(invocation, "Executavel ilegivel.\n");
    return 1;
}
