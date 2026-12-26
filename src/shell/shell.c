/* Interpretador do terminal: linha de comando e despacho pelas tabelas de comandos. */
#include "console.h"
#include "net.h"
#include "shell.h"
#include "system.h"
#include "terminal_auth.h"

static int network_command_conflicts_with_server(const char *command)
{
    if (background_python_state != 1) return 0;
    return streq(command, "sqlite3") || starts_with(command, "sqlite3 ") ||
           streq(command, "ping") || starts_with(command, "ping ") ||
           streq(command, "dhcp") || streq(command, "dns") || starts_with(command, "dns ") ||
           starts_with(command, "tcp ") || starts_with(command, "git ") ||
           starts_with(command, "curl ") || starts_with(command, "https ") ||
           starts_with(command, "https-post ") || starts_with(command, "https-save ") ||
           starts_with(command, "pacman -S") || starts_with(command, "pacman -s") ||
           starts_with(command, "pacman -Qu");
}

/* Cada módulo de comandos publica a sua tabela, terminada por um nome nulo. */
static const shell_command_t *const command_tables[] = {
    system_commands, files_commands, python_commands, net_commands,
    https_commands, git_commands, pacman_commands, ssh_commands
};

static const shell_command_t *find_command(const char *command)
{
    for (size_t t = 0; t < sizeof(command_tables) / sizeof(command_tables[0]); ++t)
        for (const shell_command_t *entry = command_tables[t]; entry->name; ++entry) {
            size_t length = str_length(entry->name);
            int takes_arguments = entry->name[length - 1] == ' ';
            if (takes_arguments ? starts_with(command, entry->name) : streq(command, entry->name))
                return entry;
        }
    return 0;
}

void execute_command(char *command)
{
    reap_background_python();
    if (*command == '\0') return;
    /* A Ctrl+C that ended an earlier network command must not end this one. */
    net_clear_interrupt();
    if (network_command_conflicts_with_server(command)) {
        print("Comando indisponivel enquanto o servidor Python usa CPython ou a rede.\n");
        return;
    }

    const shell_command_t *entry = find_command(command);
    if (entry && entry->run) entry->run(command);
    else if (entry) print(entry->usage);
    else if (!run_from_path(command)) {
        print("Comando desconhecido: ");
        print(command);
        print("\nDigite 'help' para ver os comandos.\n");
    }
}

void prompt(void)
{
    print("maiOs:/# ");
}

void run_local_console(void)
{
    char input[INPUT_SIZE];
    static char history[16][INPUT_SIZE];
    size_t history_count = 0, history_position = 0;
    size_t length = 0;

    prompt();

    while (local_session_active) {
        char key = read_key();
        if (key == '\n') {
            put_char('\n');
            input[length] = '\0';
            if (length && (!history_count || !streq(input, history[(history_count - 1) % 16]))) {
                size_t slot = history_count % 16;
                for (size_t i = 0; i <= length; ++i) history[slot][i] = input[i];
                ++history_count;
            }
            history_position = history_count;
            execute_command(input);
            length = 0;
            if (local_session_active) prompt();
        } else if (key == '\b') {
            if (length > 0) {
                --length;
                put_char('\b');
            }
        } else if ((uint8_t)key == 0x80 || (uint8_t)key == 0x81) {
            if ((uint8_t)key == 0x80) {
                if (history_position > history_count - (history_count > 16 ? 16 : history_count))
                    --history_position;
                else continue;
            } else {
                if (history_position < history_count) ++history_position;
                else continue;
            }
            for (size_t i = 0; i < length; ++i) put_char('\b');
            if (history_position == history_count) {
                length = 0;
                input[0] = '\0';
            } else {
                size_t slot = history_position % 16;
                length = 0;
                while (length < INPUT_SIZE - 1 && history[slot][length]) {
                    input[length] = history[slot][length];
                    put_char(input[length++]);
                }
                input[length] = '\0';
            }
        } else if (key == '\t') {
            size_t has_arguments = 0;
            while (has_arguments < length && input[has_arguments] != ' ')
                ++has_arguments;
            length = has_arguments < length
                ? autocomplete_argument(input, length)
                : autocomplete_command(input, length);
        } else if ((uint8_t)key >= 0x20 && (uint8_t)key < 0x7f && length < INPUT_SIZE - 1) {
            input[length++] = key;
            put_char(key);
        }
    }
    terminal_auth_clear(input, sizeof(input));
    terminal_auth_clear(history, sizeof(history));
}
