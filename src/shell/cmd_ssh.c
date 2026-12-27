/* Servidor SSH (Dropbear): ssh-server e ssh-stop. */
#include "console.h"
#include "gui.h"
#include "linux_elf.h"
#include "net.h"
#include "scheduler.h"
#include "shell.h"
#include "system.h"

extern const uint8_t _binary_ssh_server_start[];
extern const uint8_t _binary_ssh_server_end[];
extern const uint8_t _binary_maios_ssh_shell_start[];
extern const uint8_t _binary_maios_ssh_shell_end[];
volatile int background_ssh_running;
static volatile int background_ssh_stop;
static unsigned int background_ssh_task;
static uint16_t background_ssh_port;

int maios_background_ssh_context(void)
{
    return background_ssh_task &&
           (task_current_id() == background_ssh_task || task_is_linux_user());
}

int maios_background_ssh_should_exit(void)
{
    return background_ssh_task && background_ssh_stop && task_current_id() == background_ssh_task;
}

static int ensure_directory_path(const char *path)
{
    char previous[512];
    if (!ext4_pwd(previous, sizeof(previous)) || !ext4_chdir("/")) return 0;
    while (*path == '/') ++path;
    while (*path) {
        char component[64];
        size_t length = 0;
        while (path[length] && path[length] != '/') {
            if (length >= sizeof(component) - 1) { (void)ext4_chdir(previous); return 0; }
            component[length] = path[length];
            ++length;
        }
        component[length] = '\0';
        int type = ext4_entry_type(component);
        if (!type) {
            if (!ext4_mkdir(component)) { (void)ext4_chdir(previous); return 0; }
            type = ext4_entry_type(component);
        }
        if (type != 2 || !ext4_chdir(component)) { (void)ext4_chdir(previous); return 0; }
        path += length;
        while (*path == '/') ++path;
    }
    (void)ext4_chdir(previous);
    return 1;
}

static int ensure_ssh_filesystem(void)
{
    static const uint8_t root_account[] = "root:x:0:0:root:/root:/bin/sh\n";
    char previous[512];
    if (!ensure_directory_path("/etc") ||
        !ensure_directory_path("/etc/dropbear") ||
        !ensure_directory_path("/root/.ssh") ||
        !ensure_directory_path("/bin") ||
        !ext4_pwd(previous, sizeof(previous))) return 0;

    if (!ext4_chdir("/etc")) return 0;
    int passwd_type = ext4_entry_type("passwd");
    int passwd_ok = passwd_type == 1 ||
        (!passwd_type && ext4_write("passwd", root_account, sizeof(root_account) - 1));
    if (!ext4_chdir("/bin")) { (void)ext4_chdir(previous); return 0; }
    int shell_ok = ext4_write("sh", _binary_maios_ssh_shell_start,
        (size_t)(_binary_maios_ssh_shell_end - _binary_maios_ssh_shell_start));
    (void)ext4_chdir(previous);
    return passwd_ok && shell_ok;
}

/* O Dropbear ainda usa a pilha TCP antiga (net.c); os outros programas, o netsock. */
static int ssh_server_task = -1;

int maios_ssh_server_context(void) { return ssh_server_task == (int)task_current_id(); }

static int run_ssh_server(uint16_t port)
{
    char port_buffer[6];
    size_t digits = 0;
    do { port_buffer[digits++] = (char)('0' + port % 10); port /= 10; } while (port);
    for (size_t i = 0; i < digits / 2; ++i) {
        char swap = port_buffer[i];
        port_buffer[i] = port_buffer[digits - i - 1];
        port_buffer[digits - i - 1] = swap;
    }
    port_buffer[digits] = '\0';
    const char *arguments[] = {"dropbear", "-F", "-R", "-p", port_buffer};
    ssh_server_task = (int)task_current_id();
    int status = linux_elf_run(_binary_ssh_server_start,
                         (size_t)(_binary_ssh_server_end - _binary_ssh_server_start),
                         arguments, sizeof(arguments) / sizeof(arguments[0]));
    ssh_server_task = -1;
    return status;
}

static void background_ssh_worker(void *argument)
{
    (void)argument;
    background_ssh_task = task_current_id();
    ext4_chdir("/");
    while (!background_ssh_stop) {
        net_background_ssh_reset(background_ssh_port);
        if (run_ssh_server(background_ssh_port) != 0) break;
        task_yield();
    }
    net_background_ssh_reset(0);
    background_ssh_task = 0;
    background_ssh_stop = 0;
    background_ssh_running = 0;
}

static void start_ssh_server(char *options)
{
    uint16_t port = 22;
    char *token = next_argument(&options);
    if (token && !streq(token, "&")) {
        if (!parse_port(token, &port)) {
            print("Uso: ssh-server [PORTA 1-65535] [&]\n");
            return;
        }
        token = next_argument(&options);
    }
    if ((token && !streq(token, "&")) || next_argument(&options)) {
        print("Uso: ssh-server [PORTA 1-65535] [&]\n");
        return;
    }
    if (background_ssh_running) { print("Servidor SSH ja esta em segundo plano.\n"); return; }
    if (!linux_session_begin()) { print("Outro programa Linux esta em execucao; aguarde.\n"); return; }
    linux_session_end();
    if (!network_stack_ready) { print("Rede indisponivel.\n"); return; }
    if (!disk_ready) { print("Disco indisponivel.\n"); return; }
    if (!net_tcp_listen_port_available(port)) { print("A porta ja esta em uso.\n"); return; }
    if (!ensure_ssh_filesystem()) {
        print("Nao foi possivel preparar /etc/passwd, /etc/dropbear, /root/.ssh e /bin/sh no ext4.\n");
        return;
    }

    if (token) {
        background_ssh_port = port;
        background_ssh_stop = 0;
        background_ssh_running = 1;
        net_background_ssh_reset(port);
        if (task_create(background_ssh_worker, 0) < 0) {
            net_background_ssh_reset(0);
            background_ssh_running = 0;
            print("Nao foi possivel iniciar o servidor SSH em segundo plano.\n");
            return;
        }
        print("Servidor SSH iniciado em segundo plano na porta "); print_u32(port); put_char('.');
        print(" Use ssh-stop para encerrar.\n");
        return;
    }
    print("Servidor SSH ativo na porta "); print_u32(port);
    print(". Autenticacao somente por chave; Ctrl+C encerra.\n");
    int status = run_ssh_server(port);
    if (status < 0) print("Falha ao iniciar o servidor SSH (ELF ou recurso incompativel).\n");
    else { print("Servidor SSH encerrado com codigo "); print_u32((uint32_t)status); put_char('\n'); }
}

static void command_ssh_server(char *command)
{
    start_ssh_server(command + 10);
}

static void command_ssh_stop(char *command)
{
    (void)command;
    if (background_ssh_running) {
        background_ssh_stop = 1;
        net_background_ssh_interrupt();
        while (background_ssh_running) task_yield();
        print("Servidor SSH em segundo plano encerrado.\n");
    } else print("Nenhum servidor SSH em segundo plano.\n");
}

const shell_command_t ssh_commands[] = {
    {"ssh-server", command_ssh_server, 0},
    {"ssh-server ", command_ssh_server, 0},
    {"ssh-stop", command_ssh_stop, 0},
    {0, 0, 0}
};
