/* Servidor SSH (Dropbear): ssh-server e ssh-stop. */
#include "console.h"
#include "ext4_inode.h"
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
static volatile unsigned int background_ssh_task;
static uint16_t ssh_port;
static uint8_t ssh_foreground; /* num terminal, à espera de Ctrl+C */

/* O servidor e tudo que ele inicia têm a própria pilha TCP e o próprio diretório. */
int maios_background_ssh_context(void)
{
    unsigned int task = task_current_id();
    return (background_ssh_task && task == background_ssh_task) || linux_task_owner(task) == LINUX_OWNER_SSH;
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
    uint32_t inode;
    const ext4_info_t executable = { .mode = 0755 };
    shell_ok = shell_ok && ext4_inode_number("/bin/sh", &inode) &&
               ext4_inode_set(inode, EXT4_SET_MODE, &executable);
    (void)ext4_chdir(previous);
    return passwd_ok && shell_ok;
}

static void ssh_finished(int status);

static int64_t launch_ssh_server(int foreground)
{
    static char port_text[6];
    static const char *const arguments[] = {"dropbear", "-F", "-R", "-p", port_text};
    char digits[6];
    size_t count = 0, length = 0;
    uint16_t port = ssh_port;
    do { digits[count++] = (char)('0' + port % 10); port /= 10; } while (port);
    while (count) port_text[length++] = digits[--count];
    port_text[length] = 0;
    linux_launch_t launch = { .arguments = arguments, .argument_count = sizeof(arguments) / sizeof(arguments[0]),
        .image = _binary_ssh_server_start, .image_size = (size_t)(_binary_ssh_server_end - _binary_ssh_server_start),
        .console = LINUX_CONSOLE_SSH, .owner = LINUX_OWNER_SSH };
    net_background_ssh_reset(ssh_port);
    return foreground ? run_linux_launch(&launch, ssh_finished) : linux_launch(&launch);
}

static void background_ssh_worker(void *argument)
{
    (void)argument;
    background_ssh_task = task_current_id();
    ext4_chdir("/");
    while (!background_ssh_stop) {
        int status;
        int64_t pid = launch_ssh_server(0);
        if (pid < 0) break;
        while (!linux_launch_wait((uint32_t)pid, scheduler_ticks() + 10u, &status))
            if (background_ssh_stop) linux_owner_kill(LINUX_OWNER_SSH);
        if (status) break;
    }
    linux_owner_kill(LINUX_OWNER_SSH);
    net_background_ssh_reset(0);
    background_ssh_task = 0;
    background_ssh_stop = 0;
    background_ssh_running = 0;
}

static void ssh_finished(int status)
{
    linux_owner_kill(LINUX_OWNER_SSH); /* as conexões abertas */
    net_background_ssh_reset(0);
    ssh_foreground = 0;
    print("Servidor SSH encerrado com codigo "); print_u32((uint32_t)status); put_char('\n');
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
    if (ssh_foreground) { print("Servidor SSH ja esta ativo em outro terminal.\n"); return; }
    if (!network_stack_ready) { print("Rede indisponivel.\n"); return; }
    if (!disk_ready) { print("Disco indisponivel.\n"); return; }
    if (!net_tcp_listen_port_available(port)) { print("A porta ja esta em uso.\n"); return; }
    if (!ensure_ssh_filesystem()) {
        print("Nao foi possivel preparar /etc/passwd, /etc/dropbear, /root/.ssh e /bin/sh no ext4.\n");
        return;
    }

    ssh_port = port;
    if (token) {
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
    ssh_foreground = 1;
    if (launch_ssh_server(1) < 0) {
        net_background_ssh_reset(0);
        ssh_foreground = 0;
        print("Falha ao iniciar o servidor SSH (ELF ou recurso incompativel).\n");
    } else run_linux_wait();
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
        while (background_ssh_running) task_sleep_one_tick();
        print("Servidor SSH em segundo plano encerrado.\n");
    } else print("Nenhum servidor SSH em segundo plano.\n");
}

const shell_command_t ssh_commands[] = {
    {"ssh-server", command_ssh_server, 0},
    {"ssh-server ", command_ssh_server, 0},
    {"ssh-stop", command_ssh_stop, 0},
    {0, 0, 0}
};
