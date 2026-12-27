/* Execução de programas Linux (ELF) pelo terminal, com busca no PATH. */
#include "console.h"
#include "gui.h"
#include "linux_elf.h"
#include "linux_fs.h"
#include "memory.h"
#include "scheduler.h"
#include "shell.h"
#include "system.h"

/* Set by vi: the program gets its own screen, and the shell screen comes
 * back when it exits (maios_linux_console_reset leaves the alternate screen). */
uint8_t run_linux_full_screen, linux_full_screen_pending;
static uint8_t run_linux_quiet;

static void run_linux_arguments(char **arguments, size_t argument_count, const char *missing_message,
                                uint8_t full_screen, uint8_t quiet);

enum { LOAD_OK, LOAD_MISSING, LOAD_SIZE, LOAD_MEMORY, LOAD_READ };

/* Lê um arquivo para páginas seguidas. Em caso de erro, quem chama volta a memória
 * ao ponto anterior (memory_reset_user). */
static int load_executable(const char *name, uint64_t *first_page, uint32_t *size)
{
    enum { MAX_ELF_SIZE = 64u * 1024u * 1024u };
    if (!ext4_read_start(name, size)) return LOAD_MISSING;
    if (!*size || *size > MAX_ELF_SIZE) { ext4_read_end(); return LOAD_SIZE; }
    uint64_t pages = (*size + 4095u) / 4096u;
    for (uint64_t i = 0; i < pages; ++i) {
        uint64_t page = memory_alloc_page();
        if (!page || (i && page != *first_page + i * 4096u)) { ext4_read_end(); return LOAD_MEMORY; }
        if (!i) *first_page = page;
    }
    uint8_t block[1024];
    int ok = 1;
    for (uint32_t offset = 0; ok && offset < *size; offset += sizeof(block)) {
        ok = ext4_read_block(offset / sizeof(block), block);
        uint32_t count = *size - offset < sizeof(block) ? *size - offset : sizeof(block);
        uint8_t *destination = (uint8_t *)(uintptr_t)(*first_page + offset);
        for (uint32_t i = 0; ok && i < count; ++i) destination[i] = block[i];
    }
    ext4_read_end();
    return ok ? LOAD_OK : LOAD_READ;
}

int run_linux_program(const char *const *arguments, size_t argument_count)
{
    if (!linux_session_begin()) return -1;
    uint64_t checkpoint = memory_checkpoint(), first_page = 0;
    uint32_t size = 0;
    int status = -1;
    if (load_executable(arguments[0], &first_page, &size) == LOAD_OK)
        status = linux_elf_run((const void *)(uintptr_t)first_page, size, arguments, argument_count);
    memory_reset_user(checkpoint);
    linux_session_end();
    return status;
}

void run_linux_file(char *command_arguments, const char *missing_message)
{
    uint8_t full_screen = run_linux_full_screen;
    uint8_t quiet = run_linux_quiet;
    run_linux_full_screen = 0;
    run_linux_quiet = 0;
    if (background_ssh_running) {
        print("Use ssh-stop antes de iniciar outro executavel Linux.\n");
        return;
    }
    if (gui_firefox_pending && task_current_id() == 0) {
        print("Feche o Firefox antes de iniciar outro executavel Linux.\n");
        return;
    }
    char *arguments[16];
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
    /* Reservada antes de alocar: a memória é devolvida em pilha. */
    if (!linux_session_begin()) {
        print("Outro programa Linux esta em execucao (ou o pacman roda um script); aguarde.\n");
        return;
    }
    run_linux_arguments(arguments, argument_count, missing_message, full_screen, quiet);
    linux_session_end();
}

static void run_linux_arguments(char **arguments, size_t argument_count, const char *missing_message,
                                uint8_t full_screen, uint8_t quiet)
{
    uint64_t checkpoint = memory_checkpoint(), first_page = 0;
    uint32_t size = 0;
    int loaded = load_executable(arguments[0], &first_page, &size);
    if (loaded != LOAD_OK) {
        memory_reset_user(checkpoint);
        print(loaded == LOAD_MISSING ? missing_message :
              loaded == LOAD_SIZE ? "ELF vazio ou maior que o limite de 64 MiB.\n" :
              loaded == LOAD_MEMORY ? "Memoria insuficiente para carregar o executavel.\n" :
              "Erro ao ler executavel do ext4.\n");
        return;
    }

    /* Scripts ("#!/usr/bin/ruby", "#!/usr/bin/env python3") run through
     * their interpreter: INTERPRETADOR [ARG] SCRIPT ARGUMENTOS... */
    const uint8_t *image = (const uint8_t *)(uintptr_t)first_page;
    if (size > 2 && image[0] == '#' && image[1] == '!') {
        static uint8_t script_depth;
        static char script_command[INPUT_SIZE + 160];
        char line[160];
        size_t length = 0;
        for (uint32_t i = 2; i < size && image[i] != '\n' && length + 1 < sizeof(line); ++i)
            line[length++] = (char)image[i];
        while (length && (line[length - 1] == '\r' || line[length - 1] == ' ' || line[length - 1] == '\t')) --length;
        line[length] = 0;
        memory_reset_user(checkpoint);
        if (script_depth) {
            print("O interpretador do script tambem e um script; nao suportado.\n");
            return;
        }
        char *interpreter = line;
        while (*interpreter == ' ' || *interpreter == '\t') ++interpreter;
        char *option = interpreter;
        while (*option && *option != ' ' && *option != '\t') ++option;
        if (*option) {
            *option++ = 0;
            while (*option == ' ' || *option == '\t') ++option;
        }
        if (!*interpreter) { print("Script sem interpretador na linha #!.\n"); return; }
        size_t used = 0;
        const char *base = interpreter;
        for (const char *p = interpreter; *p; ++p) if (*p == '/') base = p + 1;
        if (streq(base, "env") && *option) {
            /* "#!/usr/bin/env NAME": NAME from /usr/bin (bin is a link to it). */
            char *program = option;
            while (*option && *option != ' ' && *option != '\t') ++option;
            if (*option) { *option++ = 0; while (*option == ' ' || *option == '\t') ++option; }
            if (*program != '/') for (const char *p = "/usr/bin/"; *p; ++p) script_command[used++] = *p;
            interpreter = program;
        }
        for (const char *p = interpreter; *p && used + 1 < sizeof(script_command); ++p) script_command[used++] = *p;
        if (*option && used + 1 < sizeof(script_command)) {
            script_command[used++] = ' ';
            for (const char *p = option; *p && used + 1 < sizeof(script_command); ++p) script_command[used++] = *p;
        }
        for (size_t a = 0; a < argument_count; ++a) {
            if (used + 1 < sizeof(script_command)) script_command[used++] = ' ';
            for (const char *p = arguments[a]; *p && used + 1 < sizeof(script_command); ++p) script_command[used++] = *p;
        }
        script_command[used] = 0;
        run_linux_full_screen = full_screen;
        run_linux_quiet = quiet;
        ++script_depth;
        run_linux_file(script_command, "Interpretador do script nao encontrado.\n");
        --script_depth;
        return;
    }

    /* linux_elf_run resets the console first, so the alternate screen is
       entered when the process starts (maios_linux_console_process_active). */
    if (full_screen && gui_desktop_active) linux_full_screen_pending = 1;
    else if (!quiet) print("Iniciando ELF64 Linux...\n");
    int status = linux_elf_run((const void *)(uintptr_t)first_page, size,
                               (const char *const *)arguments, argument_count);
    linux_full_screen_pending = 0;
    memory_reset_user(checkpoint);
    if (status < 0 && linux_elf_refused_fixed_dynamic())
        print("Executavel nao-PIE (endereco fixo baixo, como o gcc do Arch): o maiOS\n"
              "so carrega programas PIE. Para compilar C, use o clang (pacman -S clang).\n");
    else if (status < 0) print("ELF invalido, interpretador ausente ou recurso incompativel.\n");
    else if (status || (!full_screen && !quiet)) {
        if (cursor_x) put_char('\n'); /* after "^C" or an unfinished line */
        print("Processo encerrado com codigo "); print_u32((uint32_t)status); put_char('\n');
    }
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
