/* Tab no terminal: completa comandos e nomes de arquivos. */
#include "console.h"
#include "gui.h"
#include "scheduler.h"
#include "shell.h"
#include "system.h"

/* Completa apenas o primeiro token, que identifica o comando do terminal. */
size_t autocomplete_command(char *input, size_t length)
{
    static const char *commands[] = {
        "about", "cat", "cd", "clear", "date", "delete", "dhcp", "dns", "echo",
        "git", "halt", "help", "https", "https-post", "https-save", "edit",
        "ifconfig", "ls", "mkdir", "mv", "parallel", "ping", "pwd",
        "django-admin", "django-perf", "python", "python-stop", "logout", "reboot", "rm", "rmdir", "sqlite3",
        "ssh-server", "ssh-stop", "tasks", "tcp", "time", "touch", "write", "curl", "run", "vi", "win"
    };
    size_t token_length = 0;
    while (token_length < length && input[token_length] != ' ') ++token_length;
    if (token_length != length) return length;
    input[length] = '\0';

    size_t count = sizeof(commands) / sizeof(commands[0]);
    const char *first = 0;
    size_t matches = 0;
    for (size_t i = 0; i < count; ++i) {
        if (!gui_terminal_active && streq(commands[i], "edit")) continue;
        if (starts_with(commands[i], input)) {
            if (!first) first = commands[i];
            ++matches;
        }
    }
    if (!matches) return length;

    size_t common = str_length(first);
    for (size_t i = 0; i < count; ++i) {
        if (!gui_terminal_active && streq(commands[i], "edit")) continue;
        if (!starts_with(commands[i], input)) continue;
        size_t j = token_length;
        while (j < common && commands[i][j] == first[j]) ++j;
        common = j;
    }
    while (token_length < common && length < INPUT_SIZE - 2) {
        input[length] = first[token_length++];
        put_char(input[length++]);
        input[length] = '\0';
    }
    if (matches == 1 && length < INPUT_SIZE - 2) {
        input[length++] = ' ';
        put_char(' ');
    } else if (matches > 1) {
        put_char('\n');
        for (size_t i = 0; i < count; ++i) {
            if (!gui_terminal_active && streq(commands[i], "edit")) continue;
            if (!starts_with(commands[i], input)) continue;
            print(commands[i]);
            put_char(' ');
        }
        put_char('\n');
        prompt();
        for (size_t i = 0; i < length; ++i) put_char(input[i]);
    }
    return length;
}

size_t autocomplete_argument(char *input, size_t length)
{
    size_t token_start = 0;
    for (size_t i = 0; i < length; ++i)
        if (input[i] == ' ') token_start = i + 1;
    if (token_start == 0 || !disk_ready) return length;

    size_t basename_start = token_start;
    for (size_t i = token_start; i < length; ++i)
        if (input[i] == '/') basename_start = i + 1;
    size_t prefix_length = length - basename_start;
    if (prefix_length >= 64) return length;
    char prefix[64];
    for (size_t i = 0; i < prefix_length; ++i) prefix[i] = input[basename_start + i];
    prefix[prefix_length] = '\0';

    ext4_entry_t entries[64];
    int count = -1;
    if (basename_start == token_start) {
        count = ext4_list(entries, sizeof(entries) / sizeof(entries[0]));
    } else {
        size_t dir_length = basename_start - token_start;
        char directory[512], previous[512];
        if (dir_length >= sizeof(directory)) return length;
        for (size_t i = 0; i < dir_length; ++i) directory[i] = input[token_start + i];
        directory[dir_length] = '\0';
        scheduler_critical_enter();
        if (ext4_pwd(previous, sizeof(previous))) {
            if (ext4_chdir(directory))
                count = ext4_list(entries, sizeof(entries) / sizeof(entries[0]));
            (void)ext4_chdir(previous);
        }
        scheduler_critical_leave();
    }
    if (count <= 0) return length;
    const ext4_entry_t *first = 0;
    size_t matches = 0;
    size_t common_length = 0;
    for (int i = 0; i < count && i < (int)(sizeof(entries) / sizeof(entries[0])); ++i) {
        if (!starts_with(entries[i].name, prefix)) continue;
        size_t name_length = str_length(entries[i].name);
        if (!first) {
            first = &entries[i];
            common_length = name_length;
        } else {
            size_t j = prefix_length;
            while (j < common_length && j < name_length &&
                   entries[i].name[j] == first->name[j]) ++j;
            common_length = j;
        }
        ++matches;
    }
    if (!matches) return length;

    while (prefix_length < common_length && length < INPUT_SIZE - 2) {
        input[length] = first->name[prefix_length++];
        put_char(input[length++]);
    }
    if (matches == 1 && length < INPUT_SIZE - 2) {
        char suffix = first->directory ? '/' : ' ';
        input[length++] = suffix;
        put_char(suffix);
    } else if (matches > 1) {
        put_char('\n');
        for (int i = 0; i < count && i < (int)(sizeof(entries) / sizeof(entries[0])); ++i) {
            if (!starts_with(entries[i].name, prefix)) continue;
            print(entries[i].name);
            if (entries[i].directory) put_char('/');
            put_char(' ');
        }
        put_char('\n');
        prompt();
        for (size_t i = 0; i < length; ++i) put_char(input[i]);
    }
    return length;
}
