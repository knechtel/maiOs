#include "klock.h"
#include "desktop_theme.h"
#include <stdint.h>
#include <stddef.h>
#include "ext4.h"
#include "ext4_inode.h"
#include "fslock.h"
#include "virtio_blk.h"
#include "netthread.h"
#include "e1000.h"
#include "net.h"
#include "gitpack.h"
#include "pacman.h"
#include "archpkg.h"
#include "archrepo.h"
#include "memory.h"
#include "linux_elf.h"
#include "linux_compat.h"
#include "linux_fs.h"
#include "maios_display.h"
#include "cpython_port.h"
#include "scheduler.h"
#include "terminal_auth.h"
#include "login_screen.h"
#include "platform_power.h"
#include "apic.h"
#include "smp.h"
#include "percpu.h"

extern const uint8_t _binary_ssh_server_start[];
extern const uint8_t _binary_ssh_server_end[];
extern const uint8_t _binary_maios_ssh_shell_start[];
extern const uint8_t _binary_maios_ssh_shell_end[];
extern uint8_t _kernel_end[];

int maios_sqlite_shell(const char *filename);

/* Character grid of the console. Without a framebuffer it is the VGA text
 * buffer (80x25); on the desktop it is a RAM grid sized to the terminal
 * window, so full-screen programs such as Vim get a real screen. */
#define TERM_MAX_COLS 240
#define TERM_MAX_ROWS 90
static uint16_t term_shadow[TERM_MAX_COLS * TERM_MAX_ROWS];
static volatile uint16_t *term_cells = (volatile uint16_t *)0xB8000;
static size_t term_cols = 80, term_rows = 25;
#define VGA_MEMORY term_cells
#define VGA_WIDTH term_cols
#define VGA_HEIGHT term_rows
#define VGA_COLOR 0x0Fu
#define INPUT_SIZE 1100
/* The RTC is UTC; show local time for Sao Paulo without changing system time. */
#define LOCAL_UTC_OFFSET_HOURS (-3)
static size_t cursor_x;
static size_t cursor_y;
static uint8_t color = VGA_COLOR;
static int serial_console_ready;
static uint8_t linux_console_batch;
static uint8_t linux_console_echo = 1;
static uint8_t ansi_state, ansi_private, ansi_param_count, ansi_param_index;
/* VT100 "pending wrap": a Linux program that writes the last column leaves the
 * cursor there; the line only breaks when the next printable character comes.
 * ncurses (terminfo xenl) counts on it and positions relative to that column. */
static uint8_t linux_wrap_pending;
static uint8_t ansi_string_escape, linux_application_cursor_keys;
static uint16_t ansi_params[4], saved_cursor_x, saved_cursor_y;
static size_t ansi_scroll_top, ansi_scroll_bottom = 24;
static uint8_t sgr_fg = 15, sgr_bg, sgr_bold, sgr_reverse; /* ANSI color indexes */
static uint8_t ansi_cursor_visible = 1;
static uint16_t linux_primary_screen[TERM_MAX_COLS * TERM_MAX_ROWS];
static size_t linux_primary_cursor_x, linux_primary_cursor_y;
static size_t linux_primary_scroll_top, linux_primary_scroll_bottom = 24;
static uint8_t linux_primary_cursor_visible = 1, linux_alt_screen_active;
static int disk_ready;
static int local_session_active;
static uint32_t *gui_fb;
static uint8_t gui_desktop_active;
static uint32_t gui_pitch, gui_width, gui_height;
/* The desktop is laid out in logical units (gui_ui_width x gui_ui_height) and
 * drawn at gui_ui_scale percent, so large screens get bigger, crisp widgets. */
static int gui_ui_scale = 100, gui_ui_width, gui_ui_height;
static int gui_mouse_x, gui_mouse_y, gui_mouse_buttons;
static uint8_t gui_mouse_packet[4], gui_mouse_packet_pos;
static uint8_t gui_mouse_packet_size = 3; /* 4 when the IntelliMouse wheel is on */
static int gui_vmmouse; /* absolute pointer through the VMware backdoor (QEMU vmport) */
static int gui_mouse_available;
static int gui_dragging_window, gui_drag_last_x, gui_drag_last_y;
/* Window ids: 1-5 are the built-in windows; 6 and 7 only launch NetSurf and
 * Firefox; 1 and 8-11 are the terminals. */
enum { GUI_WINDOWS = 12, GUI_TERMINALS = 5 };
static int gui_window_pos_x[GUI_WINDOWS], gui_window_pos_y[GUI_WINDOWS];
static uint8_t gui_window_positioned[GUI_WINDOWS];
static int gui_menu_selection;
/* Taskbar along the top edge; windows and the browser view live below it. */
enum { GUI_BAR_HEIGHT = 32 };
/* macOS-like dock along the bottom edge (logical units). */
enum {
 GUI_DOCK_BASE = 48, GUI_DOCK_GROW = 26, GUI_DOCK_RANGE = 120, GUI_DOCK_GAP = 10,
 GUI_DOCK_PAD = 12, GUI_DOCK_PANEL = 66, GUI_DOCK_MARGIN = 8, GUI_DOCK_SEPARATOR = 14,
 GUI_DOCK_RESERVE = GUI_DOCK_PANEL + GUI_DOCK_MARGIN + 6, GUI_DOCK_MAX_ITEMS = 8
};
enum { GUI_CURSOR_SAVE = 64 }; /* largest cursor area saved under the pointer */
static uint32_t gui_cursor_saved[GUI_CURSOR_SAVE * GUI_CURSOR_SAVE];
static int gui_cursor_saved_x, gui_cursor_saved_y, gui_cursor_is_drawn;
static int gui_cursor_saved_width, gui_cursor_saved_height;
/* Cursor image set by the browser (hand over links, I-beam over text...). */
static uint32_t gui_custom_cursor[MAIOS_CURSOR_MAX * MAIOS_CURSOR_MAX];
static int gui_custom_cursor_active, gui_custom_cursor_hidden;
static int gui_custom_cursor_width, gui_custom_cursor_height;
static int gui_custom_cursor_hot_x, gui_custom_cursor_hot_y;
static uint8_t gui_terminal_active;
/* Each terminal window has its own screen, cursor, command line and working
 * directory. Only one of them lives in the console globals (term_shadow,
 * cursor_x...) at a time: the others wait here until they get the focus. */
static const int gui_terminal_ids[GUI_TERMINALS] = {1, 8, 9, 10, 11};
typedef struct {
 uint8_t open, started, maximized, color, sgr_fg, sgr_bg, sgr_bold, sgr_reverse, cursor_visible;
 uint16_t saved_x, saved_y;
 size_t cols, rows, cursor_x, cursor_y, scroll_top, scroll_bottom, command_length;
 uint16_t cells[TERM_MAX_COLS * TERM_MAX_ROWS];
 char command[INPUT_SIZE];
 char cwd[512];
} gui_terminal_t;
static gui_terminal_t gui_terminals[GUI_TERMINALS];
static int gui_terminal_current = -1; /* slot whose state is in the globals */
static char gui_command[INPUT_SIZE];
static size_t gui_command_length;
/* Histórico do terminal gráfico (compartilhado entre as janelas): seta para
 * cima volta ao comando anterior, seta para baixo avança até a linha vazia. */
#define GUI_HISTORY 32u
static char gui_history[GUI_HISTORY][INPUT_SIZE];
static size_t gui_history_count, gui_history_position;
static int gui_terminal_slot(int window)
{
 for (int i = 0; i < GUI_TERMINALS; ++i) if (gui_terminal_ids[i] == window) return i;
 return -1;
}
static int gui_is_terminal(int window) { return gui_terminal_slot(window) >= 0; }
static int gui_terminal_window(void)
{
 return gui_terminal_current >= 0 ? gui_terminal_ids[gui_terminal_current] : 1;
}
static int gui_terminal_maximized(int window)
{
 int slot = gui_terminal_slot(window);
 return slot >= 0 && gui_terminals[slot].maximized;
}
/* Minimized windows, indexed by window id: 0 = not minimized, otherwise the
 * order in which it was minimized (the taskbar lists them in that order). */
static int gui_minimized[GUI_WINDOWS], gui_minimize_serial;
static int gui_editor_maximized,gui_editor_return_window=2;
static volatile int background_ssh_running, background_ssh_stop;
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

static int network_stack_ready;
static volatile unsigned int parallel_finished;
static volatile uint8_t background_python_state;
static volatile int background_python_result;
static volatile uint8_t background_python_stop;
static volatile uint8_t background_python_kind;
static uint8_t background_django_from_ssh;
static char background_python_filename[64];
static char background_django_arguments[INPUT_SIZE];
static uint8_t interactive_write_buffer[64u * 1024u];
static uint64_t django_perf_ticks[9];
static uint64_t django_perf_end;
static volatile unsigned int django_perf_stage;
static volatile uint8_t django_perf_started, django_perf_running;
static char django_perf_output[4096];
static size_t django_perf_output_next, django_perf_output_size;

static int streq(const char *left, const char *right);
static int starts_with(const char *text, const char *prefix);
static void print(const char *text);
static void put_char(char c);
static void print_cpu_summary(void);
static char read_key(void);
static char read_key_mode(int wait);
static void prompt(void);
static inline uint8_t inb(uint16_t port);
static void update_hardware_cursor(void);
static char *next_argument(char **cursor);
static void win_desktop(void);
static void gui_console_char(char c);
static void gui_terminal_flush(int force);
static void ansi_reset_attributes(void);
static int gui_netsurf_active;
static uint8_t rtc_read_register(uint8_t reg);
static void execute_command(char *command);
static void run_linux_file(char *arguments, const char *missing_message);
void maios_linux_console_write(const char *text, size_t length);
static void django_perf_begin(void);
static void django_perf_report(void);
void maios_django_perf_stage(unsigned int stage);
static size_t autocomplete_command(char *input, size_t length);
static size_t autocomplete_argument(char *input, size_t length);

static volatile uint8_t keyboard_ctrl_down;
static volatile uint8_t keyboard_interrupt;
static volatile uint8_t linux_process_active;
static int keyboard_unread_waiting(void);

/* pacman in the desktop runs in its own task (a "job") so the desktop keeps
 * working. Its output goes to a buffer that the desktop copies into the
 * terminal that started it, when that terminal is the live one. */
#define PACMAN_JOB_OUTPUT 65536u
/* 0: no job; PACMAN_JOB_STARTING until the task fills in its own id. */
#define PACMAN_JOB_STARTING 0xFFFFFFFFu
static volatile unsigned int pacman_job_task;
static volatile uint8_t pacman_job_cancel, pacman_job_finished;
static volatile int pacman_job_slot = -1;      /* terminal slot; -1: output dropped */
static char pacman_job_arguments[INPUT_SIZE];
static char pacman_job_output[PACMAN_JOB_OUTPUT];
static volatile uint32_t pacman_job_head, pacman_job_tail;

static int pacman_job_current(void)
{
    unsigned int task = pacman_job_task;
    return task && task_current_id() == task;
}

static void pacman_job_put(char c)
{
    while (pacman_job_head - pacman_job_tail >= PACMAN_JOB_OUTPUT) {
        if (pacman_job_slot < 0) return;
        /* Wait for the desktop to copy it; it may be waiting for our disk. */
        ext4_yield();
        task_yield();
    }
    if (pacman_job_slot < 0) return;
    pacman_job_output[pacman_job_head % PACMAN_JOB_OUTPUT] = c;
    __atomic_store_n(&pacman_job_head, pacman_job_head + 1, __ATOMIC_RELEASE);
}

static int pacman_job_owns(int slot)
{
    return pacman_job_task && slot >= 0 && pacman_job_slot == slot;
}

/* Stops showing the job's output (its terminal closed or the desktop ended). */
static void pacman_job_detach(void)
{
    if (!pacman_job_task) return;
    pacman_job_slot = -1;
    pacman_job_cancel = 1;
    pacman_job_tail = pacman_job_head;
}

/* Network waits run in C, so they must poll the PS/2 controller too. */
void maios_busy_pump(void);

int maios_poll_keyboard_interrupt(void)
{
    /* The job must not read the keyboard: the desktop owns it. Ctrl+C in
     * the job's terminal sets pacman_job_cancel. */
    if (pacman_job_current()) {
        kernel_lock_yield_if_contended(); /* let the desktop run */
        return pacman_job_cancel;
    }
    maios_busy_pump();
    if (background_python_state == 1 || linux_process_active) return 0;
    while ((inb(0x64) & 0x21) == 1) {
        uint8_t scan = inb(0x60);
        if (scan == 0xE0) continue;
        uint8_t released = (scan & 0x80) != 0;
        uint8_t code = scan & 0x7f;
        if (code == 0x1d) keyboard_ctrl_down = !released;
        else if (!released && keyboard_ctrl_down && code == 0x2e)
            keyboard_interrupt = 1;
    }
    return keyboard_interrupt != 0;
}

void maios_clear_keyboard_interrupt(void) { keyboard_interrupt = 0; }
static void write_interactive(const char *name);

static void parallel_worker(void *argument)
{
    unsigned int id = (unsigned int)(uintptr_t)argument;
    volatile uint32_t value = id + 1;
    for (uint32_t i = 0; i < 2000000; ++i) {
        value = value * 1664525u + 1013904223u;
        if ((i & 0x3fff) == 0) task_yield();
    }
    (void)value;
    ++parallel_finished;
}

int maios_background_server_active(void)
{
    return background_python_state == 1;
}

static void background_python_worker(void *argument)
{
    (void)argument;
    int from_ssh = background_django_from_ssh;
    int owns_http_context = background_python_kind == 1;
    if (owns_http_context) {
        ext4_use_background_directory();
        net_background_http_begin();
        if (background_python_stop) net_background_http_interrupt();
    }
    int result = maios_cpython_initialize();
    if (background_python_kind == 1 && django_perf_running && result == 0)
        maios_django_perf_stage(1);
    if (result == 0 && background_python_kind == 1) {
        char *arguments[16];
        int count = 1;
        char *cursor = background_django_arguments;
        arguments[0] = "django-admin";
        while (count < (int)(sizeof(arguments) / sizeof(arguments[0]))) {
            char *argument = next_argument(&cursor);
            if (argument == 0) break;
            arguments[count++] = argument;
        }
        if (*cursor) result = -1;
        else result = maios_cpython_django_admin(count, arguments);
    } else if (result == 0) {
        result = maios_cpython_run_file(background_python_filename);
    }
    if (owns_http_context) {
        net_tcp_server_end();
        net_background_http_end();
        ext4_release_background_directory();
    }
    if (from_ssh) {
        maios_cpython_finalize();
    }
    background_django_from_ssh = 0;
    background_python_result = result;
    if (background_python_kind == 1 && django_perf_running) {
        django_perf_end = scheduler_ticks();
        django_perf_running = 0;
    }
    background_python_state = 2;
}

int maios_ssh_django_runserver(void)
{
    if (background_python_state == 1) return -16;
    if (!disk_ready || !network_stack_ready) return -19;
    if (!net_background_http_port_available(8070)) return -98;

    const char command[] = "runserver";
    for (size_t i = 0; i < sizeof(command); ++i)
        background_django_arguments[i] = command[i];
    ext4_capture_background_directory();
    django_perf_begin();
    background_django_from_ssh = 1;
    background_python_kind = 1;
    background_python_stop = 0;
    background_python_state = 1;
    if (task_create(background_python_worker, 0) >= 0) return 0;

    background_django_from_ssh = 0;
    background_python_kind = 0;
    background_python_state = 0;
    django_perf_end = scheduler_ticks();
    django_perf_running = 0;
    return -11;
}

int maios_ssh_django_stop(void)
{
    if (background_python_state != 1 || !background_django_from_ssh) return -2;
    background_python_stop = 1;
    net_background_http_interrupt();
    return 0;
}

static void reap_background_python(void)
{
    if (background_python_state != 2) return;
    if (background_python_stop) print("Tarefa Python encerrada.\n");
    else if (background_python_result == 0) print("Tarefa Python em segundo plano terminou.\n");
    else print("Tarefa Python em segundo plano terminou com erro.\n");
    background_python_stop = 0;
    background_python_kind = 0;
    background_python_state = 0;
}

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

int maios_python_read_char(void);
void maios_python_write_char(char value);
void maios_python_move_cursor_back(unsigned int count);
void maios_python_erase_line_from_cursor(unsigned int count);

static void print_hex_byte(uint8_t value)
{
    static const char digits[] = "0123456789abcdef";
    put_char(digits[value >> 4]);
    put_char(digits[value & 0x0F]);
}

static void print_decimal(uint8_t value)
{
    if (value >= 100) put_char('0' + value / 100);
    if (value >= 10) put_char('0' + (value / 10) % 10);
    put_char('0' + value % 10);
}

static void print_u32(uint32_t value)
{
    char digits[10];uint8_t count=0;
    do{digits[count++]=(char)('0'+value%10);value/=10;}while(value);
    while(count)put_char(digits[--count]);
}

static void django_perf_begin(void)
{
    scheduler_critical_enter();
    for (unsigned int i = 0; i < 9; ++i) django_perf_ticks[i] = 0;
    django_perf_ticks[0] = scheduler_ticks();
    django_perf_output_next = django_perf_output_size = 0;
    django_perf_stage = 0;
    django_perf_started = django_perf_running = 1;
    scheduler_critical_leave();
}

void maios_django_perf_stage(unsigned int stage)
{
    scheduler_critical_enter();
    if (django_perf_running && stage == django_perf_stage + 1 && stage < 9) {
        django_perf_ticks[stage] = scheduler_ticks();
        django_perf_stage = stage;
    }
    scheduler_critical_leave();
}

static void django_perf_duration(uint64_t ticks)
{
    print_u32((uint32_t)(ticks / 100));
    put_char('.');
    put_char((char)('0' + (ticks % 100) / 10));
    put_char((char)('0' + ticks % 10));
    print(" s");
}

static void django_perf_report(void)
{
    static const char *const labels[] = {
        "CPython", "Carregar adaptador", "Importar Django",
        "Configuracoes do projeto", "Preparar recursos", "Inicializar aplicacao WSGI",
        "Carregar servidor WSGI", "Iniciar servidor HTTP"
    };
    uint64_t times[9], now;
    unsigned int stage;
    uint8_t started, running;
    scheduler_critical_enter();
    started = django_perf_started; running = django_perf_running;
    stage = django_perf_stage; now = running ? scheduler_ticks() : django_perf_end;
    for (unsigned int i = 0; i < 9; ++i) times[i] = django_perf_ticks[i];
    scheduler_critical_leave();
    if (!started) { print("Nenhuma inicializacao Django medida.\n"); return; }
    for (unsigned int i = 1; i <= stage; ++i) {
        print("  "); print(labels[i - 1]); print(": ");
        django_perf_duration(times[i] - times[i - 1]); put_char('\n');
    }
    if (stage < 8) {
        print(running ? "  Em andamento: " : "  Interrompido em: ");
        print(labels[stage]); print(" (");
        django_perf_duration(now - times[stage]); print(")\n");
    }
    print("  Total"); if (stage < 8) print(" ate agora"); print(": ");
    django_perf_duration((stage == 8 ? times[8] : now) - times[0]); put_char('\n');
    if (!running && stage < 8 && django_perf_output_size) {
        print("  Saida Python (trecho final):\n");
        size_t first = (django_perf_output_next + sizeof(django_perf_output) - django_perf_output_size) % sizeof(django_perf_output);
        for (size_t i = 0; i < django_perf_output_size; ++i)
            put_char(django_perf_output[(first + i) % sizeof(django_perf_output)]);
        put_char('\n');
    }
}

static void print_https_failure(void)
{
    int failure=net_https_last_error();
    if(net_client_busy()){print("Rede ocupada pelo pacman em outro terminal; aguarde.\n");return;}
    if(pacman_job_current()&&pacman_job_cancel){print("Download cancelado (Ctrl+C).\n");return;}
    if(failure==NET_HTTPS_ERROR_DNS)print("Falha DNS ao resolver o host.\n");
    else if(failure==NET_HTTPS_ERROR_TCP){
        int error=net_tcp_last_connect_error();
        print("Falha na conexao TCP porta 443");
        if(error==NET_TCP_CONNECT_ERROR_FRAME)print(" (placa recusou o envio do SYN)");
        else if(error==NET_TCP_CONNECT_ERROR_RESET)print(" (host remoto recusou a conexao)");
        else if(error==NET_TCP_CONNECT_ERROR_TIMEOUT)print(" (timeout aguardando SYN-ACK; confira a rede do QEMU)");
        put_char('.');put_char('\n');
    }
    else if(failure==NET_HTTPS_ERROR_CLOCK)print("Relogio RTC invalido para validar certificados.\n");
    else if(failure==NET_HTTPS_ERROR_RANDOM)print("RDRAND indisponivel para iniciar TLS.\n");
    else if(failure==NET_HTTPS_ERROR_TLS){
        int direction=net_https_last_io_direction();
        print("I/O TCP do TLS falhou na ");print(direction==1?"leitura":"escrita");
        if(direction==2){
            int tcp_error=net_tcp_last_send_error();
            if(tcp_error==NET_TCP_SEND_ERROR_FRAME)print(" (placa recusou o envio)");
            else if(tcp_error==NET_TCP_SEND_ERROR_RESET)print(" (servidor enviou RST)");
            else if(tcp_error==NET_TCP_SEND_ERROR_FIN)print(" (servidor encerrou a conexao)");
            else if(tcp_error==NET_TCP_SEND_ERROR_ACK_TIMEOUT)print(" (ACK nao chegou apos retransmissoes)");
            else if(tcp_error==NET_TCP_SEND_ERROR_BAD_ACK_DATA)print(" (segmento recebido invalido ou fora de ordem)");
        }else if(direction==1){
            int tcp_error=net_https_last_tcp_read_error();
            if(tcp_error==NET_TCP_READ_ERROR_TIMEOUT)print(" (tempo de espera esgotado sem dados)");
            else if(tcp_error==NET_TCP_READ_ERROR_RESET)print(" (servidor enviou RST)");
            else if(tcp_error==NET_TCP_READ_ERROR_FIN)print(" (servidor encerrou a conexao)");
            else if(tcp_error==NET_TCP_READ_ERROR_BAD_SEQUENCE)print(" (segmento recebido fora de ordem)");
            else if(tcp_error==NET_TCP_READ_ERROR_OVERSIZE)print(" (segmento maior que o buffer TCP)");
        }
        print("; erro BearSSL ");print_u32((uint32_t)net_https_last_tls_error());put_char('.');put_char('\n');
    }else if(failure==NET_HTTPS_ERROR_HTTP)print("Resposta recebida, mas HTTP estava incompleto ou malformado.\n");
    else print("Falha HTTPS sem detalhe disponivel.\n");
}

static size_t str_length(const char *text)
{
    size_t length=0;while(text[length])length++;return length;
}

static void print_ipv4(uint32_t address)
{
    print_decimal((uint8_t)(address >> 24)); put_char('.');
    print_decimal((uint8_t)(address >> 16)); put_char('.');
    print_decimal((uint8_t)(address >> 8)); put_char('.');
    print_decimal((uint8_t)address);
}

static int parse_ipv4(const char *text,uint32_t *address)
{
    uint32_t result=0;
    for(uint8_t part=0;part<4;part++){
        uint16_t value=0;uint8_t digits=0;
        while(*text>='0'&&*text<='9'){
            if(++digits>3)return 0;
            value=value*10+(uint8_t)(*text-'0');
            if(value>255)return 0;
            text++;
        }
        if(!digits)return 0;
        result=(result<<8)|value;
        if(part<3){if(*text!='.')return 0;text++;}
        else if(*text)return 0;
    }
    *address=result;return 1;
}

static int parse_port(const char *text,uint16_t *port)
{
    uint32_t value=0;uint8_t digits=0;
    while(*text>='0'&&*text<='9'){
        if(++digits>5)return 0;
        value=value*10+(uint8_t)(*text-'0');
        if(value>65535)return 0;
        text++;
    }
    if(!digits||!value||*text)return 0;
    *port=(uint16_t)value;return 1;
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

static inline uint8_t inb(uint16_t port)
{
    uint8_t value;
    __asm__ volatile ("inb %1, %0" : "=a"(value) : "Nd"(port));
    return value;
}

static inline void outb(uint16_t port, uint8_t value)
{
    __asm__ volatile ("outb %0, %1" : : "a"(value), "Nd"(port));
}

static int valid_file_name(const char *name)
{
    size_t length = 0;
    while (name[length]) {
        if (name[length] == ' ' || name[length] == '/' || name[length] == '\\' || length >= 63)
            return 0;
        ++length;
    }
    return length > 0;
}

static void clear_screen(void)
{
    for (size_t i = 0; i < VGA_WIDTH * VGA_HEIGHT; ++i)
        VGA_MEMORY[i] = (uint16_t)((color << 8) | ' ');
    cursor_x = 0;
    cursor_y = 0;
}

static void scroll_screen(void)
{
    for (size_t y = ansi_scroll_top; y < ansi_scroll_bottom; ++y)
        for (size_t x = 0; x < VGA_WIDTH; ++x)
            VGA_MEMORY[y * VGA_WIDTH + x] = VGA_MEMORY[(y + 1) * VGA_WIDTH + x];
    for (size_t x = 0; x < VGA_WIDTH; ++x)
        VGA_MEMORY[ansi_scroll_bottom * VGA_WIDTH + x] = (uint16_t)((color << 8) | ' ');
    cursor_y = ansi_scroll_bottom;
}

static void scroll_region_down(size_t top, size_t bottom, size_t count)
{
    if (top > bottom || bottom >= VGA_HEIGHT) return;
    if (count > bottom - top + 1) count = bottom - top + 1;
    for (size_t y = bottom + 1; y-- > top + count;)
        for (size_t x = 0; x < VGA_WIDTH; ++x)
            VGA_MEMORY[y * VGA_WIDTH + x] = VGA_MEMORY[(y - count) * VGA_WIDTH + x];
    for (size_t y = top; y < top + count; ++y)
        for (size_t x = 0; x < VGA_WIDTH; ++x)
            VGA_MEMORY[y * VGA_WIDTH + x] = (uint16_t)((color << 8) | ' ');
}

static void scroll_region_up(size_t top, size_t bottom, size_t count)
{
    if (top > bottom || bottom >= VGA_HEIGHT) return;
    if (count > bottom - top + 1) count = bottom - top + 1;
    for (size_t y = top; y + count <= bottom; ++y)
        for (size_t x = 0; x < VGA_WIDTH; ++x)
            VGA_MEMORY[y * VGA_WIDTH + x] = VGA_MEMORY[(y + count) * VGA_WIDTH + x];
    for (size_t y = bottom + 1 - count; y <= bottom; ++y)
        for (size_t x = 0; x < VGA_WIDTH; ++x)
            VGA_MEMORY[y * VGA_WIDTH + x] = (uint16_t)((color << 8) | ' ');
}

/* Writes diagnostics to the serial log only, never to the screen. */
void maios_debug_write(const char *text, size_t length)
{
    if (!serial_console_ready) return;
    for (size_t i = 0; i < length; ++i) {
        unsigned int spins = 1000000;
        while (!(inb(0x3FD) & 0x20) && --spins) { }
        if (spins) outb(0x3F8, (uint8_t)text[i]);
    }
}

/* The serial port is the stdio of the terminal that started QEMU. While the
 * desktop is up the console is shown in its own window, and mirroring it
 * there would let the host terminal react to the output: a BEL from Vim, for
 * example, makes it ask for attention and the window manager focuses it. */
static int console_mirror_to_serial(void)
{
    return serial_console_ready && !gui_desktop_active;
}

static void put_char(char c)
{
    if (pacman_job_current()) { pacman_job_put(c); return; }
    if (console_mirror_to_serial() && !linux_console_batch) {
        unsigned int spins = 1000000;
        while (!(inb(0x3FD) & 0x20) && --spins) { }
        if (spins) outb(0x3F8, (uint8_t)c);
    }
    if (c == '\n' || c == '\r' || c == '\b') linux_wrap_pending = 0;
    if (c == '\n') {
        cursor_x = 0;
        ++cursor_y;
    } else if (c == '\r') {
        cursor_x = 0;
    } else if (c == '\b') {
        if (cursor_x > 0) {
            --cursor_x;
            VGA_MEMORY[cursor_y * VGA_WIDTH + cursor_x] = (uint16_t)((color << 8) | ' ');
        }
    } else {
        if (linux_wrap_pending) {
            linux_wrap_pending = 0;
            cursor_x = 0;
            ++cursor_y;
            if (cursor_y == ansi_scroll_bottom + 1 || cursor_y >= VGA_HEIGHT)
                scroll_screen();
        }
        VGA_MEMORY[cursor_y * VGA_WIDTH + cursor_x] = (uint16_t)((color << 8) | (uint8_t)c);
        if (linux_console_batch && cursor_x + 1 == VGA_WIDTH) linux_wrap_pending = 1;
        else if (++cursor_x == VGA_WIDTH) {
            cursor_x = 0;
            ++cursor_y;
        }
    }
    if (cursor_y == ansi_scroll_bottom + 1 || cursor_y >= VGA_HEIGHT)
        scroll_screen();
    update_hardware_cursor();
    if (!linux_console_batch) gui_terminal_flush(0);
}

static void update_hardware_cursor(void)
{
    if (linux_console_batch) return;
    uint16_t position = (uint16_t)(cursor_y * VGA_WIDTH + cursor_x);
    outb(0x3D4, 0x0A);
    uint8_t start = inb(0x3D5);
    outb(0x3D4, 0x0A);
    outb(0x3D5, ansi_cursor_visible ? (uint8_t)(start & ~0x20u) :
                                           (uint8_t)(start | 0x20u));
    outb(0x3D4, 0x0F); outb(0x3D5, (uint8_t)position);
    outb(0x3D4, 0x0E); outb(0x3D5, (uint8_t)(position >> 8));
}

/* Small 5x7 font keeps the desktop independent of userspace graphics libraries. */
static void gui_pixel(int x,int y,uint32_t c){if(gui_fb&&x>=0&&y>=0&&(uint32_t)x<gui_width&&(uint32_t)y<gui_height)*(volatile uint32_t*)((uintptr_t)gui_fb+(uint32_t)y*gui_pitch+(uint32_t)x*4)=c;}
static void gui_fill_physical(int x,int y,int w,int h,uint32_t c){for(int j=0;j<h;j++)for(int i=0;i<w;i++)gui_pixel(x+i,y+j,c);}
static void gui_theme(void);
static int gui_logical(int physical){return gui_ui_scale?physical*100/gui_ui_scale:physical;}
static int gui_bar_physical(void);
static void gui_cursor_restore(void)
{
 if(!gui_cursor_is_drawn)return;
 for(int y=0;y<gui_cursor_saved_height;y++)for(int x=0;x<gui_cursor_saved_width;x++)
  gui_pixel(gui_cursor_saved_x+x,gui_cursor_saved_y+y,gui_cursor_saved[y*GUI_CURSOR_SAVE+x]);
 gui_cursor_is_drawn=0;
}
static void gui_cursor_save(int left,int top,int width,int height)
{
 gui_cursor_saved_x=left;gui_cursor_saved_y=top;
 gui_cursor_saved_width=width;gui_cursor_saved_height=height;
 for(int y=0;y<height;y++)for(int x=0;x<width;x++){
  int px=left+x,py=top+y;
  gui_cursor_saved[y*GUI_CURSOR_SAVE+x]=(px>=0&&py>=0&&(uint32_t)px<gui_width&&(uint32_t)py<gui_height)?
   *(volatile uint32_t*)((uintptr_t)gui_fb+(uint32_t)py*gui_pitch+(uint32_t)px*4):0;
 }
 gui_cursor_is_drawn=1;
}
static void gui_cursor_draw(void)
{
 static const char shape[20][13]={
  "#...........","##..........","#W#.........","#WW#........",
  "#WWW#.......","#WWWW#......","#WWWWW#.....","#WWWWWW#....",
  "#WWWWWWW#...","#WWWWWWWW#..","#WWWWWWWWW#.","#WWWWWWWWWW#",
  "......#W#...","......#W#...","......#W#...","......#W#...",
  "......#W#...",".....##W##..",".....#...#..","............"
 };
 if(!gui_fb)return;
 /* Over the browser view (not the taskbar) use the browser's cursor image. */
 if(gui_custom_cursor_active&&gui_mouse_y>=gui_bar_physical()){
  if(gui_custom_cursor_hidden)return;
  int left=gui_mouse_x-gui_custom_cursor_hot_x,top=gui_mouse_y-gui_custom_cursor_hot_y;
  gui_cursor_save(left,top,gui_custom_cursor_width,gui_custom_cursor_height);
  for(int y=0;y<gui_custom_cursor_height;y++)for(int x=0;x<gui_custom_cursor_width;x++){
   int px=left+x,py=top+y;
   if(px<0||py<0||(uint32_t)px>=gui_width||(uint32_t)py>=gui_height)continue;
   uint32_t source=gui_custom_cursor[y*gui_custom_cursor_width+x];
   unsigned int alpha=source>>24;
   if(!alpha)continue;
   uint32_t below=gui_cursor_saved[y*GUI_CURSOR_SAVE+x],inverse=255u-alpha;
   uint32_t rb=((below&0x00ff00ffu)*inverse>>8)&0x00ff00ffu;
   uint32_t g=((below&0x0000ff00u)*inverse>>8)&0x0000ff00u;
   gui_pixel(px,py,(source&0x00ffffffu)+rb+g); /* premultiplied alpha */
  }
  return;
 }
 int scale=gui_width>=1600?2:1,width=12*scale,height=20*scale;
 gui_cursor_save(gui_mouse_x,gui_mouse_y,width,height);
 for(int row=0;row<20;row++)for(int col=0;col<12;col++){
  char pixel=shape[row][col];
  if(pixel=='#'||pixel=='W')gui_fill_physical(gui_mouse_x+col*scale,gui_mouse_y+row*scale,scale,scale,pixel=='#'?0x00000000:0x00ffffff);
 }
}
/* The desktop theme draws straight into the framebuffer; set it up on first use. */
static void gui_theme(void){
 static uint32_t *ready;
 if(gui_fb&&ready!=gui_fb){
  theme_init(gui_fb,gui_pitch,(int)gui_width,(int)gui_height);
  /* 1x up to 768 lines, then steps of 0.25 (1080p: 1.5x, i.e. a 1280x720 layout). */
  int scale=(int)gui_height*100/720/25*25;
  if(scale<100)scale=100;
  if(scale>300)scale=300;
  gui_ui_scale=scale;
  gui_ui_width=(int)gui_width*100/scale;
  gui_ui_height=(int)gui_height*100/scale;
  theme_set_scale(scale);
  ready=gui_fb;
 }
}
static int gui_bar_physical(void){gui_theme();return GUI_BAR_HEIGHT*gui_ui_scale/100;}
/* Double buffering: a full redraw paints the wallpaper and then every window
 * on top, and doing that on the visible framebuffer makes the screen flicker
 * (most of all while a window is dragged). Such redraws go to this buffer and
 * reach the screen as one copy of the finished frame. */
enum { GUI_BACK_MAX_W = 1920, GUI_BACK_MAX_H = 1200 };
static uint32_t gui_back_buffer[GUI_BACK_MAX_W * GUI_BACK_MAX_H];
static uint32_t *gui_front_fb;
static uint32_t gui_front_pitch;
static int gui_offscreen_begin(void)
{
 gui_theme();
 if(!gui_fb||gui_front_fb||gui_width>GUI_BACK_MAX_W||gui_height>GUI_BACK_MAX_H)return 0;
 /* Callers repaint every row they show; the rest of the buffer is stale. */
 gui_front_fb=gui_fb;gui_front_pitch=gui_pitch;
 gui_fb=gui_back_buffer;gui_pitch=gui_width*4;
 theme_init(gui_fb,gui_pitch,(int)gui_width,(int)gui_height);
 return 1;
}
/* Shows physical rows [top, bottom) of the finished frame. */
static void gui_offscreen_end(int top,int bottom)
{
 if(!gui_front_fb)return;
 gui_fb=gui_front_fb;gui_pitch=gui_front_pitch;gui_front_fb=0;
 theme_init(gui_fb,gui_pitch,(int)gui_width,(int)gui_height);
 if(top<0)top=0;
 if(bottom>(int)gui_height)bottom=(int)gui_height;
 for(int y=top;y<bottom;++y){
  const uint64_t *from=(const uint64_t*)(gui_back_buffer+(uint32_t)y*gui_width);
  volatile uint64_t *to=(volatile uint64_t*)((uintptr_t)gui_fb+(uint32_t)y*gui_pitch);
  for(uint32_t x=0;x<gui_width/2;++x)to[x]=from[x];
 }
}
/* Monospace text keeps the old 6x8 cell grid, now anti-aliased DejaVu Sans Mono. */
static void gui_char(int x,int y,char ch,uint32_t c,int scale){
 gui_theme();
 theme_mono_char(x,y,(unsigned char)ch,6*scale,8*scale,c&0xffffffu);
}
static void gui_text(int x,int y,const char*s,uint32_t c,int z){while(*s){gui_char(x,y,*s++,c,z);x+=6*z;}}
/* Taskbar background: wallpaper seen through a dark translucent panel. */
static void gui_panel_background(int x,int w){
 int top=0;
 gui_theme();
 theme_wallpaper(x,top,w,GUI_BAR_HEIGHT);
 theme_fill(x,top,w,GUI_BAR_HEIGHT,0,THEME_PANEL,218);
 theme_fill(x,top+GUI_BAR_HEIGHT-1,w,1,0,0xffffff,24);
}
static void gui_panel_button(int x,int w,int icon,const char *label,uint32_t color){
 int top=0;
 theme_fill(x,top+4,w,24,8,color,256);
 int text_x=x+10;
 if(icon>=0){theme_icon(icon,x+8,top+7,18);text_x=x+32;}
 theme_text(text_x,top+7,label,14,0xffffff);
}
/* Clock format chosen on the login screen (12 or 24 hours). */
static int gui_clock_12h;
static void login_clock(char clock[40], int twelve_hours);
static void gui_clock_draw(void)
{
 /* "Seg, 07 de dez   13:11" from login_clock: date first, time after it. */
 static uint64_t last_second = (uint64_t)-1;
 static char text[40];
 uint64_t second = scheduler_ticks() / 100;
 if (second != last_second) { last_second = second; login_clock(text, gui_clock_12h); }
 char date[16] = "", time_text[16] = "--:--";
 if (text[0]) {
  size_t i = 0;
  for (; i < 14 && text[i]; ++i) date[i] = text[i];
  date[i] = 0;
  size_t t = 0;
  for (i = 17; text[i] && t < sizeof(time_text) - 1; ++i) time_text[t++] = text[i];
  time_text[t] = 0;
 }
 gui_theme();
 enum { AREA = 300 }; /* cleared every time: the date's width changes */
 int time_w = theme_text_width(time_text, 15), date_w = date[0] ? theme_text_width(date, 13) : 0;
 int box_w = time_w + 24 + (date_w ? date_w + 14 : 0);
 int left = gui_ui_width - box_w - 8, top = 0;
 gui_panel_background(gui_ui_width - AREA, AREA);
 theme_fill(left, top + 4, box_w, 24, 8, 0x2f2c35, 256);
 if (date_w) theme_text(left + 12, top + 7, date, 13, 0xb9b2c0);
 theme_text(left + box_w - 12 - time_w, top + 6, time_text, 15, 0xffffff);
}
static void gui_window_bounds(int window,int *x,int *y,int *w,int *h)
{
 *w=500;*h=340;
 if(gui_terminal_maximized(window)||(window==4&&gui_editor_maximized)){
  *x=0;*y=GUI_BAR_HEIGHT;*w=gui_ui_width;*h=gui_ui_height-GUI_BAR_HEIGHT-GUI_DOCK_RESERVE;return;
 }
 if(gui_is_terminal(window)){*w=760;*h=470;} /* about 80x23 cells */
 if(window>0&&window<GUI_WINDOWS&&gui_window_positioned[window]){
  *x=gui_window_pos_x[window];*y=gui_window_pos_y[window];
 }else{
  *x=gui_ui_width/2-*w/2;*y=(gui_ui_height+GUI_BAR_HEIGHT-GUI_DOCK_RESERVE)/2-*h/2;
  if(*y<GUI_BAR_HEIGHT+4)*y=GUI_BAR_HEIGHT+4;
 }
}
static void gui_terminal_bounds(int *x, int *y, int *w, int *h)
{
 gui_window_bounds(gui_terminal_window(),x,y,w,h);
}
/* Windows on screen, back to front; the last one has the keyboard focus.
 * Minimized and closed windows are not in the stack. */
static int gui_stack[GUI_WINDOWS], gui_stack_count;
static int gui_terminal_painting; /* gui_draw paints back to front: draw it all */
static int gui_window_shown(int window)
{
 for(int i=0;i<gui_stack_count;++i)if(gui_stack[i]==window)return 1;
 return 0;
}
static void gui_unstack(int window)
{
 int kept=0;
 for(int i=0;i<gui_stack_count;++i)if(gui_stack[i]!=window)gui_stack[kept++]=gui_stack[i];
 gui_stack_count=kept;
}
static int gui_rects_overlap(int ax,int ay,int aw,int ah,int bx,int by,int bw,int bh)
{
 return ax<bx+bw&&bx<ax+aw&&ay<by+bh&&by<ay+ah;
}
/* The terminal repaints changed cells straight to the screen, which is only
 * right when no window in front of it covers them. */
static int gui_terminal_drawable(void)
{
 if(gui_terminal_painting)return 1;
 int i=0;
 while(i<gui_stack_count&&gui_stack[i]!=gui_terminal_window())++i;
 if(i==gui_stack_count)return 0;
 int tx,ty,tw,th;gui_terminal_bounds(&tx,&ty,&tw,&th);
 for(++i;i<gui_stack_count;++i){
  int wx,wy,ww,wh;gui_window_bounds(gui_stack[i],&wx,&wy,&ww,&wh);
  if(gui_rects_overlap(tx,ty,tw,th,wx,wy,ww,wh))return 0;
 }
 return 1;
}
static const uint32_t gui_terminal_background=0x00300a24;
static const uint32_t gui_terminal_foreground=0x00f7f2f5;

/* The terminal window shows the console grid (VGA_MEMORY) cell by cell.
 * term_shown remembers what is on screen, so only changed cells are drawn. */
enum { TERM_CELL_W = 9, TERM_CELL_H = 18 }; /* logical units */
static uint32_t term_shown[TERM_MAX_COLS * TERM_MAX_ROWS];
static int term_view_x = -1, term_view_y, term_view_cols, term_view_cell;
static int term_defer_flush;
static uint8_t gui_terminal_started;
static const uint32_t term_palette[16] = {
 0x4a4452, 0xe5574b, 0x6fbf4a, 0xe8b93a, 0x5a8fe0, 0xb16fd6, 0x3fb8c4, 0xd3d0d8,
 0x8a8494, 0xff7b6e, 0x9ae070, 0xffd866, 0x84b4ff, 0xd59bf5, 0x6fe0ea, 0xf7f2f5
};
static int gui_scaled(int logical){return logical*gui_ui_scale/100;}
/* Text area of the terminal window in physical pixels, and the cell size. */
static void gui_terminal_area_of(int window,int *x,int *y,int *w,int *h,int *cw,int *ch){
 int wx,wy,ww,wh; gui_window_bounds(window,&wx,&wy,&ww,&wh);
 gui_theme();
 *x=gui_scaled(wx+16);*y=gui_scaled(wy+40);
 *w=gui_scaled(wx+ww-16)-*x;*h=gui_scaled(wy+wh-12)-*y;
 *cw=gui_scaled(TERM_CELL_W);*ch=gui_scaled(TERM_CELL_H);
 if(*cw<6)*cw=6;
 if(*ch<12)*ch=12;
}
static void gui_terminal_area(int *x,int *y,int *w,int *h,int *cw,int *ch){
 gui_terminal_area_of(gui_terminal_window(),x,y,w,h,cw,ch);
}
/* Resizes the grid to fit the window, keeping the lines around the cursor. */
static void term_resize(size_t cols,size_t rows){
 static uint16_t previous[TERM_MAX_COLS*TERM_MAX_ROWS];
 if(term_cells!=term_shadow||linux_alt_screen_active)return;
 if(cols<20)cols=20;
 if(rows<5)rows=5;
 if(cols>TERM_MAX_COLS)cols=TERM_MAX_COLS;
 if(rows>TERM_MAX_ROWS)rows=TERM_MAX_ROWS;
 if(cols==term_cols&&rows==term_rows)return;
 size_t old_cols=term_cols,old_rows=term_rows;
 for(size_t i=0;i<old_cols*old_rows;++i)previous[i]=term_shadow[i];
 size_t skip=cursor_y+1>rows?cursor_y+1-rows:0;
 term_cols=cols;term_rows=rows;
 for(size_t i=0;i<cols*rows;++i)term_shadow[i]=(uint16_t)((VGA_COLOR<<8)|' ');
 for(size_t y=0;y<rows&&y+skip<old_rows;++y)
  for(size_t x=0;x<cols&&x<old_cols;++x)term_shadow[y*cols+x]=previous[(y+skip)*old_cols+x];
 cursor_y-=skip;
 if(cursor_x>=cols)cursor_x=cols-1;
 ansi_scroll_top=0;ansi_scroll_bottom=rows-1;
 term_view_x=-1;
}
static void gui_terminal_sync_size(void){
 if(linux_process_active)return;
 int x,y,w,h,cw,ch; gui_terminal_area(&x,&y,&w,&h,&cw,&ch);
 term_resize((size_t)(w/cw),(size_t)(h/ch));
}
static void term_fill(int x,int y,int w,int h,uint32_t c){
 if(x<0){w+=x;x=0;}
 if(y<0){h+=y;y=0;}
 if(x+w>(int)gui_width)w=(int)gui_width-x;
 if(y+h>(int)gui_height)h=(int)gui_height-y;
 for(int j=0;j<h;++j){
  volatile uint32_t *row=(volatile uint32_t*)((uintptr_t)gui_fb+(uint32_t)(y+j)*gui_pitch)+x;
  for(int i=0;i<w;++i)row[i]=c;
 }
}
static void term_draw_cell(int px,int py,int cw,int ch,uint32_t value){
 uint8_t attribute=(uint8_t)(value>>8),glyph=(uint8_t)value;
 uint8_t fg=attribute&15,bg=attribute>>4;
 uint32_t background=bg?term_palette[bg]:gui_terminal_background;
 uint32_t foreground=fg?term_palette[fg]:bg?gui_terminal_background:term_palette[0];
 if(fg==15)foreground=gui_terminal_foreground;
 if(value&0x10000u){uint32_t swap=background;background=foreground;foreground=swap;}
 term_fill(px,py,cw,ch,background);
 if(glyph>' ')theme_mono_char_px(px,py,glyph,cw,ch,foreground);
}
/* Draws the cells that changed since the last call (all of them when forced). */
static void gui_terminal_flush(int force){
 if(!gui_fb||!gui_desktop_active||!gui_terminal_drawable()||gui_netsurf_active||term_defer_flush)return;
 if(term_cells!=term_shadow)return;
 int x,y,w,h,cw,ch; gui_terminal_area(&x,&y,&w,&h,&cw,&ch);
 if(x!=term_view_x||y!=term_view_y||(int)term_cols!=term_view_cols||cw!=term_view_cell){
  force=1;term_view_x=x;term_view_y=y;term_view_cols=(int)term_cols;term_view_cell=cw;
 }
 size_t cursor=ansi_cursor_visible&&cursor_x<term_cols&&cursor_y<term_rows?cursor_y*term_cols+cursor_x:(size_t)-1;
 int pointer_hidden=0;
 for(size_t row=0;row<term_rows;++row){
  int py=y+(int)row*ch;
  if(py+ch>y+h)break;
  for(size_t col=0;col<term_cols;++col){
   int px=x+(int)col*cw;
   if(px+cw>x+w)break;
   size_t i=row*term_cols+col;
   uint32_t value=term_shadow[i]|(i==cursor?0x10000u:0u);
   if(!force&&term_shown[i]==value)continue;
   /* gui_draw draws the pointer itself once the whole frame is painted. */
   if(!pointer_hidden&&!gui_terminal_painting){gui_cursor_restore();pointer_hidden=1;}
   term_draw_cell(px,py,cw,ch,value);
   term_shown[i]=value;
  }
 }
 if(pointer_hidden)gui_cursor_draw();
}
static void gui_console_char(char c){put_char(c);}
static void gui_terminal_prompt(void){
 gui_terminal_started=1;
 print("MAIOS:/# ");
}
/* Guarda o comando digitado (sem repetir o último) e volta ao fim do histórico. */
static void gui_history_add(void){
 if(gui_command_length&&(!gui_history_count||!streq(gui_command,gui_history[(gui_history_count-1)%GUI_HISTORY]))){
  char *slot=gui_history[gui_history_count%GUI_HISTORY];
  for(size_t i=0;i<=gui_command_length;++i)slot[i]=gui_command[i];
  ++gui_history_count;
 }
 gui_history_position=gui_history_count;
}
/* Troca a linha digitada pelo comando anterior (-1) ou seguinte (+1). */
static void gui_history_move(int direction){
 size_t oldest=gui_history_count>GUI_HISTORY?gui_history_count-GUI_HISTORY:0;
 if(direction<0){if(gui_history_position<=oldest)return;--gui_history_position;}
 else{if(gui_history_position>=gui_history_count)return;++gui_history_position;}
 while(gui_command_length){--gui_command_length;put_char('\b');}
 if(gui_history_position==gui_history_count)return;
 const char *entry=gui_history[gui_history_position%GUI_HISTORY];
 while(entry[gui_command_length]&&gui_command_length<sizeof(gui_command)-1){
  gui_command[gui_command_length]=entry[gui_command_length];put_char(entry[gui_command_length]);++gui_command_length;
 }
}
/* First time the window opens: empty screen and a prompt. */
static void gui_terminal_begin(void){
 if(gui_terminal_started)return;
 ansi_reset_attributes();clear_screen();gui_terminal_sync_size();
 gui_terminal_prompt();
}
static void gui_terminal_close(void){
 gui_terminal_started=0;clear_screen();gui_command_length=0;
 if(gui_terminal_current>=0)gui_terminals[gui_terminal_current].open=0;
}
/* Moves the live console state into the current terminal's slot. */
static void gui_terminal_save(void){
 if(gui_terminal_current<0||term_cells!=term_shadow)return;
 gui_terminal_t *t=&gui_terminals[gui_terminal_current];
 t->cols=term_cols;t->rows=term_rows;
 for(size_t i=0;i<term_cols*term_rows;++i)t->cells[i]=term_shadow[i];
 t->cursor_x=cursor_x;t->cursor_y=cursor_y;t->saved_x=saved_cursor_x;t->saved_y=saved_cursor_y;
 t->scroll_top=ansi_scroll_top;t->scroll_bottom=ansi_scroll_bottom;
 t->color=color;t->sgr_fg=sgr_fg;t->sgr_bg=sgr_bg;t->sgr_bold=sgr_bold;t->sgr_reverse=sgr_reverse;
 t->cursor_visible=ansi_cursor_visible;t->started=gui_terminal_started;
 t->command_length=gui_command_length;
 for(size_t i=0;i<gui_command_length;++i)t->command[i]=gui_command[i];
 t->cwd[0]=0;
 if(disk_ready){scheduler_critical_enter();if(!ext4_pwd(t->cwd,sizeof(t->cwd)))t->cwd[0]=0;scheduler_critical_leave();}
}
/* Makes another terminal the live one. */
static void gui_terminal_switch(int slot){
 if(slot<0||slot==gui_terminal_current||term_cells!=term_shadow||linux_alt_screen_active)return;
 gui_terminal_save();
 gui_terminal_t *t=&gui_terminals[slot];
 gui_terminal_current=slot;
 term_view_x=-1;
 if(!t->started){
  /* A new terminal: gui_terminal_begin clears it; it keeps the directory. */
  gui_terminal_started=0;gui_command_length=0;
  return;
 }
 term_cols=t->cols;term_rows=t->rows;
 for(size_t i=0;i<term_cols*term_rows;++i)term_shadow[i]=t->cells[i];
 cursor_x=t->cursor_x;cursor_y=t->cursor_y;saved_cursor_x=t->saved_x;saved_cursor_y=t->saved_y;
 ansi_scroll_top=t->scroll_top;ansi_scroll_bottom=t->scroll_bottom;
 color=t->color;sgr_fg=t->sgr_fg;sgr_bg=t->sgr_bg;sgr_bold=t->sgr_bold;sgr_reverse=t->sgr_reverse;
 ansi_cursor_visible=t->cursor_visible;gui_terminal_started=1;
 gui_command_length=t->command_length;
 for(size_t i=0;i<gui_command_length;++i)gui_command[i]=t->command[i];
 if(disk_ready&&t->cwd[0]){scheduler_critical_enter();(void)ext4_chdir(t->cwd);scheduler_critical_leave();}
}
/* Paints a terminal that is not the live one from its saved cells. */
static void gui_terminal_paint_saved(int window){
 int slot=gui_terminal_slot(window);
 if(slot<0)return;
 gui_terminal_t *t=&gui_terminals[slot];
 if(!t->started)return;
 int x,y,w,h,cw,ch; gui_terminal_area_of(window,&x,&y,&w,&h,&cw,&ch);
 for(size_t row=0;row<t->rows;++row){
  int py=y+(int)row*ch;
  if(py+ch>y+h)break;
  for(size_t col=0;col<t->cols;++col){
   int px=x+(int)col*cw;
   if(px+cw>x+w)break;
   term_draw_cell(px,py,cw,ch,t->cells[row*t->cols+col]);
  }
 }
}

static int gui_ps2_write_ready(void){
 for(unsigned int i=0;i<1000000;++i)if(!(inb(0x64)&2))return 1;
 return 0;
}
static int gui_ps2_read(uint8_t *value,int auxiliary){
 for(unsigned int i=0;i<1000000;++i){uint8_t status=inb(0x64);if((status&1)&&!!(status&0x20)==auxiliary){*value=inb(0x60);return 1;}}
 return 0;
}
static int gui_mouse_command(uint8_t command){
 uint8_t response;
 for(int attempt=0;attempt<3;++attempt){
  if(!gui_ps2_write_ready())return 0;
  outb(0x64,0xd4);
  if(!gui_ps2_write_ready())return 0;
  outb(0x60,command);
  if(!gui_ps2_read(&response,1))return 0;
  if(response==0xfa)return 1;
  if(response!=0xfe)return 0;
 }
 return 0;
}
#define GUI_FILES_CAPACITY 128
#define GUI_FILES_ROWS 8
static ext4_entry_t gui_files_entries[GUI_FILES_CAPACITY];
static char gui_files_path[512]="/";
static int gui_files_count,gui_files_total,gui_files_selected,gui_files_scroll,gui_files_error;
static void gui_files_refresh(const char *destination){
 char previous[512];
 if(!disk_ready){gui_files_error=1;return;}
 scheduler_critical_enter();
 if(!ext4_pwd(previous,sizeof(previous))){gui_files_error=1;scheduler_critical_leave();return;}
 if(!ext4_chdir(gui_files_path)||!ext4_chdir(destination))gui_files_error=1;
 else if(!ext4_pwd(gui_files_path,sizeof(gui_files_path)))gui_files_error=1;
 else {
  int count=ext4_list(gui_files_entries,GUI_FILES_CAPACITY);
  gui_files_error=count<0;
  gui_files_total=count<0?0:count;
  gui_files_count=gui_files_total>GUI_FILES_CAPACITY?GUI_FILES_CAPACITY:gui_files_total;
  for(int i=1;i<gui_files_count;++i){ext4_entry_t item=gui_files_entries[i];int j=i;
   while(j>0&&item.directory&&!gui_files_entries[j-1].directory){gui_files_entries[j]=gui_files_entries[j-1];--j;}
   gui_files_entries[j]=item;
  }
  gui_files_selected=0;gui_files_scroll=0;
 }
 (void)ext4_chdir(previous);
 scheduler_critical_leave();
}
static void gui_files_select(int delta){
 if(gui_files_count==0)return;
 gui_files_selected+=delta;
 if(gui_files_selected<0)gui_files_selected=0;
 if(gui_files_selected>=gui_files_count)gui_files_selected=gui_files_count-1;
 if(gui_files_selected<gui_files_scroll)gui_files_scroll=gui_files_selected;
 if(gui_files_selected>=gui_files_scroll+GUI_FILES_ROWS)gui_files_scroll=gui_files_selected-GUI_FILES_ROWS+1;
}
static void gui_files_open_selected(void){
 if(gui_files_count>0&&gui_files_entries[gui_files_selected].directory){
  char name[64];for(int i=0;i<64;++i)name[i]=gui_files_entries[gui_files_selected].name[i];
  gui_files_refresh(name);
 }
}
#define GUI_EDITOR_CAPACITY 8192
static char gui_editor_text[GUI_EDITOR_CAPACITY],gui_editor_name[64],gui_editor_path[512];
static size_t gui_editor_length,gui_editor_cursor,gui_editor_scroll;
static int gui_editor_dirty,gui_editor_new,gui_editor_ask_close,gui_editor_existing;
static void gui_editor_bounds(int *x,int *y,int *w,int *h){gui_window_bounds(4,x,y,w,h);}
static int gui_editor_columns(void){int x,y,w,h;gui_editor_bounds(&x,&y,&w,&h);return (w-36)/12;}
static const char *gui_editor_status;
static int gui_editor_enter_directory(char previous[512]){
 return ext4_pwd(previous,512)&&ext4_chdir(gui_editor_path);
}
static int gui_editor_open(int create,const char *path,const char *name){
 char previous[512];uint32_t size=0;uint8_t block[1024];int ok=1;
 for(int i=0;i<512;++i){gui_editor_path[i]=path[i];if(!path[i])break;}
 gui_editor_length=gui_editor_cursor=gui_editor_scroll=0;gui_editor_dirty=gui_editor_ask_close=0;gui_editor_new=create;gui_editor_existing=!create;
 gui_editor_status=create?"DIGITE O NOME E PRESSIONE ENTER":"CTRL S SALVA   ESC VOLTA";
 if(create){gui_editor_name[0]=0;return 1;}
 for(int i=0;i<64;++i){gui_editor_name[i]=name[i];if(!name[i])break;}
 scheduler_critical_enter();
 if(!gui_editor_enter_directory(previous)){scheduler_critical_leave();return 0;}
 if(ext4_entry_type(gui_editor_name)!=1||!ext4_read_start(gui_editor_name,&size))ok=0;
 else {
  if(size>GUI_EDITOR_CAPACITY)ok=0;
  for(uint32_t offset=0;ok&&offset<size;offset+=1024){
   if(!ext4_read_block(offset/1024,block)){ok=0;break;}
   uint32_t n=size-offset;if(n>1024)n=1024;
   for(uint32_t i=0;i<n;++i){uint8_t c=block[i];if(c==0||(c<32&&c!='\n'&&c!='\r'&&c!='\t')){ok=0;break;}gui_editor_text[offset+i]=(char)c;}
  }
  ext4_read_end();
 }
 (void)ext4_chdir(previous);scheduler_critical_leave();
 if(ok)gui_editor_length=size;
 return ok;
}
static void gui_editor_save(void){
 char previous[512];int ok=0;
 if(gui_editor_new){gui_editor_status="INFORME O NOME DO ARQUIVO";return;}
 scheduler_critical_enter();
 if(gui_editor_enter_directory(previous)){
  int type=ext4_entry_type(gui_editor_name);
  if((gui_editor_existing&&type==1)||(!gui_editor_existing&&type==0))
   ok=ext4_write(gui_editor_name,(const uint8_t*)gui_editor_text,gui_editor_length);
  (void)ext4_chdir(previous);
 }
 scheduler_critical_leave();
 if(ok){gui_editor_existing=1;gui_editor_dirty=0;gui_editor_ask_close=0;gui_editor_status="ARQUIVO SALVO";}
 else gui_editor_status="ERRO AO SALVAR";
}
static int gui_editor_close(void){
 if(gui_editor_dirty&&!gui_editor_ask_close){gui_editor_ask_close=1;gui_editor_status="NAO SALVO: ESC NOVAMENTE DESCARTA";return 0;}
 gui_editor_ask_close=0;gui_minimized[4]=0;gui_editor_maximized=0;if(gui_editor_return_window==2)gui_files_refresh(".");return 1;
}
static void gui_editor_draw(int x,int y,int w,int h){
 int columns=(w-36)/12,rows=(h-96)/18;
 int label=theme_text(x+15,y+38,gui_editor_new?"Novo arquivo:":"Arquivo:",13,THEME_TEXT_MUTED);
 theme_text(x+21+label,y+38,gui_editor_name,13,THEME_TEXT);
 theme_fill(x+1,y+h-26,w-2,1,0,0xe0dce4,256);
 theme_text(x+15,y+h-22,gui_editor_status,12,THEME_TEXT_MUTED);
 if(gui_editor_new)return;
 int row=0,col=0,cursor_row=0,cursor_col=0;
 for(size_t i=0;i<=gui_editor_length;++i){
  if(i==gui_editor_cursor){cursor_row=row;cursor_col=col;}
  if(i==gui_editor_length)break;
  unsigned char c=(unsigned char)gui_editor_text[i];
  if(c=='\n'){++row;col=0;}else if(c!='\r'){if(++col>=columns){++row;col=0;}}
 }
 if(cursor_row<(int)gui_editor_scroll)gui_editor_scroll=(size_t)cursor_row;
 if(cursor_row>=(int)gui_editor_scroll+rows)gui_editor_scroll=(size_t)(cursor_row-rows+1);
 row=col=0;
 for(size_t i=0;i<gui_editor_length;++i){unsigned char c=(unsigned char)gui_editor_text[i];
  if(c=='\n'){++row;col=0;continue;}if(c=='\r')continue;
  if(row>=(int)gui_editor_scroll&&row<(int)gui_editor_scroll+rows)gui_char(x+18+col*12,y+67+(row-(int)gui_editor_scroll)*18,(c>=32&&c<127)?(char)c:'?',0x00263d66,2);
  if(++col>=columns){++row;col=0;}
 }
 theme_fill(x+18+cursor_col*12,y+66+(cursor_row-(int)gui_editor_scroll)*18,2,17,1,THEME_ACCENT,256);
}
static void gui_editor_key(char key){
 if(gui_editor_new){size_t n=0;while(gui_editor_name[n])++n;
  if(key=='\b'&&n)gui_editor_name[n-1]=0;
  else if(key=='\n'&&n&&!streq(gui_editor_name,".")&&!streq(gui_editor_name,"..")){
   char previous[512];int exists=1;scheduler_critical_enter();
   if(gui_editor_enter_directory(previous)){exists=ext4_entry_type(gui_editor_name);(void)ext4_chdir(previous);}scheduler_critical_leave();
   if(exists)gui_editor_status="NOME JA EXISTE OU DISCO INDISPONIVEL";
   else {gui_editor_new=0;gui_editor_dirty=1;gui_editor_status="CTRL S SALVA   ESC VOLTA";}
  }else if((uint8_t)key>=32&&(uint8_t)key<127&&key!='/'&&n<63){gui_editor_name[n]=key;gui_editor_name[n+1]=0;}
  return;
 }
 gui_editor_ask_close=0;
 if(key==19){gui_editor_save();return;}
 if((uint8_t)key==0x82){if(gui_editor_cursor)--gui_editor_cursor;return;}
 if((uint8_t)key==0x83){if(gui_editor_cursor<gui_editor_length)++gui_editor_cursor;return;}
 if((uint8_t)key==0x80||(uint8_t)key==0x81){
  int columns=gui_editor_columns();
  int row=0,col=0,target_row,target_col;size_t best=gui_editor_cursor;int best_distance=1000;
  for(size_t i=0;i<gui_editor_cursor;++i){unsigned char c=(unsigned char)gui_editor_text[i];if(c=='\n'){++row;col=0;}else if(c!='\r'&&++col>=columns){++row;col=0;}}
  target_row=row+((uint8_t)key==0x80?-1:1);target_col=col;row=col=0;
  if(target_row<0)return;
  for(size_t i=0;i<=gui_editor_length;++i){
   if(row==target_row){int distance=col-target_col;if(distance<0)distance=-distance;if(distance<best_distance){best=i;best_distance=distance;}}
   if(i==gui_editor_length||row>target_row)break;
   unsigned char c=(unsigned char)gui_editor_text[i];if(c=='\n'){++row;col=0;}else if(c!='\r'&&++col>=columns){++row;col=0;}
  }
  gui_editor_cursor=best;return;
 }
 if(key=='\b'){if(!gui_editor_cursor)return;--gui_editor_cursor;for(size_t i=gui_editor_cursor;i+1<gui_editor_length;++i)gui_editor_text[i]=gui_editor_text[i+1];--gui_editor_length;}
 else if((uint8_t)key==0x86){if(gui_editor_cursor==gui_editor_length)return;for(size_t i=gui_editor_cursor;i+1<gui_editor_length;++i)gui_editor_text[i]=gui_editor_text[i+1];--gui_editor_length;}
 else if(key=='\n'||((uint8_t)key>=32&&(uint8_t)key<127)){
  if(gui_editor_length==GUI_EDITOR_CAPACITY){gui_editor_status="LIMITE DE 8192 BYTES";return;}
  for(size_t i=gui_editor_length;i>gui_editor_cursor;--i)gui_editor_text[i]=gui_editor_text[i-1];
  gui_editor_text[gui_editor_cursor++]=key;++gui_editor_length;
 }else return;
 gui_editor_dirty=1;gui_editor_status="ALTERADO   CTRL S SALVA";
}
static void gui_files_draw(int x,int y){
 /* Sidebar (hit boxes: Inicio y+62..93, Voltar y+93..123, x+4..129). */
 theme_fill(x+1,y+33,128,295,0,THEME_WINDOW_ALT,256);
 theme_fill(x+1,y+316,128,23,11,THEME_WINDOW_ALT,256);
 theme_fill(x+129,y+33,1,306,0,0xdcd8e0,256);
 theme_text(x+16,y+40,"Locais",12,THEME_TEXT_MUTED);
 theme_fill(x+8,y+63,116,28,8,0xe3dfe7,256);
 theme_icon(THEME_ICON_HOME,x+14,y+67,20);
 theme_text(x+40,y+68,"In\355cio",14,THEME_TEXT);
 theme_icon(THEME_ICON_BACK,x+14,y+97,20);
 theme_text(x+40,y+98,"Voltar",14,THEME_TEXT);
 const char *hints[]={"Setas navegam","Enter abre","Backspace volta","F4 novo texto"};
 for(int i=0;i<4;++i)theme_text(x+16,y+150+i*20,hints[i],12,THEME_TEXT_MUTED);
 /* Location bar. */
 theme_fill(x+138,y+38,350,26,8,0xffffff,256);
 theme_outline(x+138,y+38,350,26,8,0xd5d1da,256);
 theme_icon(THEME_ICON_FOLDER,x+144,y+41,20);
 char path[44];int n=0;while(gui_files_path[n]&&n<43){path[n]=gui_files_path[n];++n;}path[n]=0;
 theme_text(x+170,y+42,path,14,THEME_TEXT);
 if(gui_files_error){theme_text(x+145,y+84,"Disco ou pasta indispon\355vel",14,THEME_DANGER);return;}
 if(!gui_files_count)theme_text(x+145,y+84,"Pasta vazia",14,THEME_TEXT_MUTED);
 for(int row=0;row<GUI_FILES_ROWS;++row){int index=gui_files_scroll+row;if(index>=gui_files_count)break;
  int ry=y+70+row*27;
  if(index==gui_files_selected)theme_fill(x+135,ry,352,25,7,THEME_SELECTION,256);
  theme_icon(gui_files_entries[index].directory?THEME_ICON_FOLDER:THEME_ICON_FILE,x+143,ry+2,21);
  char name[44];int j=0;while(gui_files_entries[index].name[j]&&j<43){name[j]=gui_files_entries[index].name[j];++j;}name[j]=0;
  theme_text(x+172,ry+3,name,14,THEME_TEXT);
 }
 if(gui_files_total>GUI_FILES_CAPACITY)theme_text(x+140,y+304,"Lista limitada a 128 itens",12,THEME_DANGER);
}
/* VMware backdoor: QEMU's default PC machine provides it (vmport). */
static void gui_vmware_backdoor(uint32_t command, uint32_t argument, uint32_t out[4]){
 uint32_t a=0x564d5868u,b=argument,c=command,d=0x5658u;
 __asm__ volatile("inl %%dx, %%eax" : "+a"(a), "+b"(b), "+c"(c), "+d"(d) : : "memory");
 out[0]=a;out[1]=b;out[2]=c;out[3]=d;
}
enum {
 VMMOUSE_GETVERSION=10, VMMOUSE_DATA=39, VMMOUSE_STATUS=40, VMMOUSE_COMMAND=41,
 VMMOUSE_READ_ID=0x45414552u, VMMOUSE_REQUEST_ABSOLUTE=0x53424152u,
 VMMOUSE_VERSION_ID=0x3442554au, VMMOUSE_ERROR=0xffff0000u
};
/* Absolute coordinates follow the host cursor: no drift, no pointer grab. */
static int gui_vmmouse_init(void){
 uint32_t r[4];
 gui_vmware_backdoor(VMMOUSE_GETVERSION,~0u,r);
 if(r[1]!=0x564d5868u)return 0;
 gui_vmware_backdoor(VMMOUSE_COMMAND,VMMOUSE_READ_ID,r);
 unsigned int tries=0;
 do gui_vmware_backdoor(VMMOUSE_STATUS,0,r);
 while(r[0]!=VMMOUSE_ERROR&&!(r[0]&0xffffu)&&++tries<100000);
 if(r[0]==VMMOUSE_ERROR||!(r[0]&0xffffu))return 0;
 gui_vmware_backdoor(VMMOUSE_DATA,1,r);
 if(r[0]!=VMMOUSE_VERSION_ID)return 0;
 gui_vmware_backdoor(VMMOUSE_COMMAND,VMMOUSE_REQUEST_ABSOLUTE,r);
 return 1;
}
static void gui_mouse_init(void){
 uint8_t cfg;
 gui_mouse_available=0;gui_mouse_packet_pos=0;gui_mouse_buttons=0;gui_mouse_packet_size=3;
 if(!gui_ps2_write_ready())return;
 outb(0x64,0xad); /* Pause keyboard bytes while reading the controller config. */
 if(!gui_ps2_write_ready())goto enable_keyboard;
 for(unsigned int i=0;i<32&&(inb(0x64)&1);++i)(void)inb(0x60);
 outb(0x64,0xa8);
 if(!gui_ps2_write_ready())goto enable_keyboard;
 outb(0x64,0x20);
 if(!gui_ps2_read(&cfg,0))goto enable_keyboard;
 cfg=(uint8_t)((cfg|2)&~0x20);
 if(!gui_ps2_write_ready())goto enable_keyboard;
 outb(0x64,0x60);
 if(!gui_ps2_write_ready())goto enable_keyboard;
 outb(0x60,cfg);
 gui_mouse_available=gui_mouse_command(0xf6);
 if(gui_mouse_available){
  /* IntelliMouse knock (sample rates 200, 100, 80) turns on 4-byte wheel packets. */
  uint8_t id=0;
  if(gui_mouse_command(0xf3)&&gui_mouse_command(200)&&gui_mouse_command(0xf3)&&
     gui_mouse_command(100)&&gui_mouse_command(0xf3)&&gui_mouse_command(80)&&
     gui_mouse_command(0xf2)&&gui_ps2_read(&id,1)&&id==3)gui_mouse_packet_size=4;
  (void)(gui_mouse_command(0xf3)&&gui_mouse_command(100));
  gui_mouse_available=gui_mouse_command(0xf4);
 }
enable_keyboard:
 if(gui_ps2_write_ready())outb(0x64,0xae);
 /* PS/2 keeps delivering (empty) packets; vmmouse supplies position and buttons. */
 if(!gui_vmmouse)gui_vmmouse=gui_vmmouse_init();
 if(gui_vmmouse)gui_mouse_available=1;
}
enum { NETSURF_WIDTH = 640, NETSURF_HEIGHT = 400 };
static int gui_netsurf_active;
static int gui_firefox_task_owner = -1;
static int gui_firefox_pending;
/* Firefox startup stages, for the progress screen. */
static volatile int gui_firefox_compositor_seen, gui_firefox_presented;
static int gui_netsurf_maximized;
static int gui_netsurf_x, gui_netsurf_y;
static uint32_t gui_browser_frame_width = NETSURF_WIDTH;
static uint32_t gui_browser_frame_height = NETSURF_HEIGHT;
static uint32_t gui_netsurf_framebuffer[MAIOS_FIREFOX_WIDTH * MAIOS_FIREFOX_HEIGHT];
struct gui_netsurf_mouse_event { uint32_t type, value, pressed; int32_t x, y; };
enum { GUI_NETSURF_MOUSE_QUEUE_SIZE = 128 };
static struct gui_netsurf_mouse_event gui_netsurf_mouse_events[GUI_NETSURF_MOUSE_QUEUE_SIZE];
static unsigned int gui_netsurf_mouse_head, gui_netsurf_mouse_count;
static void gui_netsurf_draw_bar(void);

static void gui_netsurf_view_size(int *width, int *height)
{
    int available_height = (int)gui_height - gui_bar_physical();
    if (available_height < 1) available_height = 1;
    *width = gui_netsurf_maximized ? (int)gui_width : (int)gui_browser_frame_width;
    *height = gui_netsurf_maximized ? available_height : (int)gui_browser_frame_height;
    if (*width > (int)gui_width) *width = gui_width;
    if (*height > available_height) *height = available_height;
}

static void gui_netsurf_redraw_frame(void)
{
    int width, height;
    gui_netsurf_view_size(&width, &height);
    for (int y = 0; y < height; ++y) {
        unsigned int source_y = (unsigned int)y * gui_browser_frame_height / (unsigned int)height;
        for (int x = 0; x < width; ++x) {
            unsigned int source_x = (unsigned int)x * gui_browser_frame_width / (unsigned int)width;
            gui_pixel(x, y + gui_bar_physical(), gui_netsurf_framebuffer[source_y * gui_browser_frame_width + source_x]);
        }
    }
}

static void gui_netsurf_set_maximized(int maximized)
{
    maximized = !!maximized;
    if (gui_netsurf_maximized == maximized) return;
    gui_cursor_restore();
    gui_netsurf_maximized = maximized;
    gui_netsurf_x = gui_netsurf_y = -1;
    gui_netsurf_redraw_frame();
    gui_netsurf_draw_bar();
    gui_cursor_draw();
}

static void gui_netsurf_mouse_push(uint32_t type, int x, int y,
                                   uint32_t value, uint32_t pressed)
{
 if(type==MAIOS_DISPLAY_POINTER&&gui_netsurf_mouse_count){
  unsigned int last=(gui_netsurf_mouse_head+gui_netsurf_mouse_count-1)%GUI_NETSURF_MOUSE_QUEUE_SIZE;
  if(gui_netsurf_mouse_events[last].type==MAIOS_DISPLAY_POINTER){
   gui_netsurf_mouse_events[last]=(struct gui_netsurf_mouse_event){type,value,pressed,x,y};
   return;
  }
 }
 if(gui_netsurf_mouse_count==GUI_NETSURF_MOUSE_QUEUE_SIZE)return;
 unsigned int slot=(gui_netsurf_mouse_head+gui_netsurf_mouse_count)%GUI_NETSURF_MOUSE_QUEUE_SIZE;
 gui_netsurf_mouse_events[slot]=(struct gui_netsurf_mouse_event){type,value,pressed,x,y};
 ++gui_netsurf_mouse_count;
}

/* Applies a new pointer state (already stored in gui_mouse_x/y/buttons) and
 * forwards it to the browser view when one is active. */
static void gui_mouse_apply(int old_buttons,int old_x,int old_y,int wheel,
                            int *clicked,int *cursor_moved){
 if(gui_mouse_x<0)gui_mouse_x=0;
 if(gui_mouse_y<0)gui_mouse_y=0;
 if(gui_mouse_x>=(int)gui_width)gui_mouse_x=gui_width-1;
 if(gui_mouse_y>=(int)gui_height)gui_mouse_y=gui_height-1;
 if(old_x!=gui_mouse_x||old_y!=gui_mouse_y)*cursor_moved=1;
 if((gui_mouse_buttons&1)&&!(old_buttons&1))*clicked=1;
 if(!gui_netsurf_active)return;
 int view_width,view_height;
 gui_netsurf_view_size(&view_width,&view_height);
 int view_y=gui_mouse_y-gui_bar_physical();
 int in_view=gui_mouse_x<view_width&&view_y>=0&&view_y<view_height;
 /* Taskbar buttons are laid out in logical units. */
 int bar_x=gui_logical(gui_mouse_x),on_bar=gui_logical(gui_mouse_y)<GUI_BAR_HEIGHT;
 int on_close_button=on_bar&&bar_x>=8&&bar_x<130;
 int on_max_button=on_bar&&bar_x>=gui_ui_width-230&&bar_x<gui_ui_width-88;
 int x=in_view?gui_mouse_x*(int)gui_browser_frame_width/view_width:-1;
 int y=in_view?view_y*(int)gui_browser_frame_height/view_height:-1;
 if(in_view&&(x!=gui_netsurf_x||y!=gui_netsurf_y)){
  gui_netsurf_mouse_push(MAIOS_DISPLAY_POINTER,x,y,0,0);
  gui_netsurf_x=x;gui_netsurf_y=y;
 }
 uint8_t changed=(uint8_t)(old_buttons^gui_mouse_buttons);
 if(on_close_button&&(changed&1u)&&(gui_mouse_buttons&1u)){
  gui_netsurf_mouse_push(MAIOS_DISPLAY_QUIT,x,y,0,0);
 }else if(on_max_button&&(changed&1u)&&(gui_mouse_buttons&1u)){
  gui_netsurf_set_maximized(!gui_netsurf_maximized);
 }else if(in_view){
  for(int bit=0;bit<3;++bit)if(changed&(1u<<bit))
   gui_netsurf_mouse_push(MAIOS_DISPLAY_BUTTON,x,y,bit==0?1:bit==1?2:4,
                          (gui_mouse_buttons&(1u<<bit))!=0);
  if(wheel)gui_netsurf_mouse_push(MAIOS_DISPLAY_AXIS,x,y,(uint32_t)wheel,0);
 }
}

static void gui_vmmouse_poll(int *clicked,int *cursor_moved){
 for(unsigned int packets=0;packets<64;++packets){
  uint32_t r[4];
  gui_vmware_backdoor(VMMOUSE_STATUS,0,r);
  if(r[0]==VMMOUSE_ERROR){gui_vmmouse=0;return;} /* host reset the device */
  if((r[0]&0xffffu)<4)return;
  gui_vmware_backdoor(VMMOUSE_DATA,4,r);
  int old=gui_mouse_buttons,old_x=gui_mouse_x,old_y=gui_mouse_y;
  gui_mouse_x=(int)((uint64_t)(r[1]&0xffffu)*gui_width/65536u);
  gui_mouse_y=(int)((uint64_t)(r[2]&0xffffu)*gui_height/65536u);
  gui_mouse_buttons=((r[0]&0x20u)?1:0)|((r[0]&0x10u)?2:0)|((r[0]&0x08u)?4:0);
  gui_mouse_apply(old,old_x,old_y,(int)(int8_t)(uint8_t)r[3],clicked,cursor_moved);
 }
}

static int gui_mouse_poll(void){
 int clicked=0,cursor_moved=0;
 while(inb(0x64)&1){
  uint8_t status=inb(0x64);if(!(status&0x20))break;
  uint8_t v=inb(0x60);
  if(!gui_mouse_packet_pos&&!(v&8))continue;
  gui_mouse_packet[gui_mouse_packet_pos++]=v;
  if(gui_mouse_packet_pos<gui_mouse_packet_size)continue;
  gui_mouse_packet_pos=0;
  if(gui_vmmouse)continue; /* QEMU's placeholder packets: the backdoor has the data */
  uint8_t flags=gui_mouse_packet[0];
  int old=gui_mouse_buttons,old_x=gui_mouse_x,old_y=gui_mouse_y;gui_mouse_buttons=flags&7;
  if(!(flags&0xc0)){
   int dx=(int)gui_mouse_packet[1]-(flags&0x10?256:0);
   int dy=(int)gui_mouse_packet[2]-(flags&0x20?256:0);
   int gain=(int)((gui_width+1023u)/1024u);
   if(gain<1)gain=1;
   if(gain>3)gain=3;
   /* Mild acceleration: fast swipes cross the screen, slow moves stay precise. */
   int speed=(dx<0?-dx:dx)+(dy<0?-dy:dy);
   if(speed>12)gain*=2;
   gui_mouse_x+=dx*gain;gui_mouse_y-=dy*gain;
  }
  int wheel=gui_mouse_packet_size==4?(int)(int8_t)gui_mouse_packet[3]:0;
  gui_mouse_apply(old,old_x,old_y,wheel,&clicked,&cursor_moved);
 }
 if(gui_vmmouse)gui_vmmouse_poll(&clicked,&cursor_moved);
 if(cursor_moved&&gui_netsurf_active){gui_cursor_restore();gui_cursor_draw();}
 return clicked;
}

/* Long kernel commands (pacman, curl, git) run inside the desktop loop, so
 * nothing else would draw until they return. Their loops call this: at most
 * once per tick it moves the pointer and refreshes the clock, so the system
 * does not look frozen. Clicks are dropped while the command runs. */
void maios_busy_pump(void)
{
    static uint64_t last_tick, last_second;
    if (pacman_job_current()) { kernel_lock_yield_if_contended(); return; }
    if (!gui_desktop_active || !gui_fb || gui_netsurf_active || task_current_id() != 0) return;
    uint64_t now = scheduler_ticks();
    if (now == last_tick) return;
    last_tick = now;
    if (gui_mouse_available) {
        int old_x = gui_mouse_x, old_y = gui_mouse_y;
        (void)gui_mouse_poll();
        if (gui_mouse_x != old_x || gui_mouse_y != old_y) { gui_cursor_restore(); gui_cursor_draw(); }
    }
    if (now / 100u != last_second) {
        last_second = now / 100u;
        gui_cursor_restore(); gui_clock_draw(); gui_cursor_draw();
    }
}

void maios_gui_poll_mouse(void)
{
 if(gui_netsurf_active&&task_current_id()==0&&gui_mouse_available)
  (void)gui_mouse_poll();
}

static void gui_netsurf_draw_bar(void)
{
    gui_panel_background(0, gui_ui_width);
    if (gui_netsurf_active) gui_panel_button(8, 122, THEME_ICON_POWER, "Fechar", THEME_DANGER);
    else gui_panel_button(8, 122, THEME_ICON_GRID, "Iniciar", THEME_ACCENT);
    int control_x = gui_ui_width - 230;
    if (control_x < 140) control_x = 140;
    gui_panel_button(control_x, 142, -1, gui_netsurf_maximized ? "Restaurar" : "Maximizar", 0x4a4552);
    gui_clock_draw();
}

static void gui_netsurf_render_region(int x0, int y0, int x1, int y1)
{
    int width, height;
    gui_netsurf_view_size(&width, &height);
    int draw_x0 = x0 * width / gui_browser_frame_width;
    int draw_y0 = y0 * height / gui_browser_frame_height;
    int draw_x1 = (x1 * width + gui_browser_frame_width - 1) / gui_browser_frame_width;
    int draw_y1 = (y1 * height + gui_browser_frame_height - 1) / gui_browser_frame_height;
    if (draw_x1 > width) draw_x1 = width;
    if (draw_y1 > height) draw_y1 = height;
    for (int y = draw_y0; y < draw_y1; ++y) {
        unsigned int source_y = (unsigned int)y * gui_browser_frame_height / (unsigned int)height;
        for (int x = draw_x0; x < draw_x1; ++x) {
            unsigned int source_x = (unsigned int)x * gui_browser_frame_width / (unsigned int)width;
            gui_pixel(x, y + gui_bar_physical(), gui_netsurf_framebuffer[source_y * gui_browser_frame_width + source_x]);
        }
    }
}

int64_t maios_display_syscall(uint64_t number, uint64_t argument, uint64_t timeout)
{
    unsigned int task_id = task_current_id();
    if (!gui_netsurf_active ||
        (task_id != 0 && task_id != (unsigned int)gui_firefox_task_owner &&
         !task_is_linux_user())) return -38;
    if (number == MAIOS_SYS_RESOLVE_IPV4) {
        char host[254];
        if (!timeout || timeout >= sizeof(host) ||
            !memory_copy_from_user(host, argument, timeout)) return -14;
        host[timeout] = 0;
        uint32_t address;
        if (!network_stack_ready ||
            (!parse_ipv4(host, &address) && !net_dns_resolve(host, &address))) return -2;
        return address;
    }
    if (number == MAIOS_SYS_DISPLAY_CURSOR) {
        struct maios_display_cursor cursor;
        if (!memory_copy_from_user(&cursor, argument, sizeof(cursor))) return -14;
        if (cursor.width > MAIOS_CURSOR_MAX || cursor.height > MAIOS_CURSOR_MAX ||
            (cursor.width && !cursor.height)) return -22;
        if (cursor.width && !memory_copy_from_user(gui_custom_cursor, cursor.pixels,
                (size_t)cursor.width * cursor.height * sizeof(uint32_t))) return -14;
        gui_cursor_restore();
        gui_custom_cursor_active = 1;
        gui_custom_cursor_hidden = cursor.width == 0;
        gui_custom_cursor_width = (int)cursor.width;
        gui_custom_cursor_height = (int)cursor.height;
        gui_custom_cursor_hot_x = cursor.hotspot_x;
        gui_custom_cursor_hot_y = cursor.hotspot_y;
        gui_cursor_draw();
        return 0;
    }
    if (gui_firefox_pending) gui_firefox_compositor_seen = 1;
    if (number == MAIOS_SYS_DISPLAY_PRESENT) {
        if (gui_firefox_pending && !gui_firefox_presented) {
            scheduler_critical_enter();
            gui_firefox_presented = 1; /* the splash stops; the frame replaces it */
            scheduler_critical_leave();
        }
        struct maios_display_update update;
        if (!memory_copy_from_user(&update, argument, sizeof(update))) return -14;
        if (update.x >= gui_browser_frame_width || update.y >= gui_browser_frame_height ||
            update.width > gui_browser_frame_width - update.x ||
            update.height > gui_browser_frame_height - update.y ||
            update.stride != gui_browser_frame_width * sizeof(uint32_t) ||
            update.pixels >= MAIOS_USER_LIMIT - (uint64_t)update.stride * gui_browser_frame_height)
            return -22;

        uint32_t line[MAIOS_FIREFOX_WIDTH];
        gui_cursor_restore();
        int result = 0;
        for (uint32_t row = update.y; row < update.y + update.height; ++row) {
            uint64_t start = update.pixels + (uint64_t)row * update.stride + 4u * update.x;
            if (!memory_copy_from_user(line, start, update.width * sizeof(*line))) {
                result = -14;
                break;
            }
            uint32_t *target = &gui_netsurf_framebuffer[row * gui_browser_frame_width + update.x];
            for (uint32_t col = 0; col < update.width; ++col)
                target[col] = line[col];
        }
        if (!result)
            gui_netsurf_render_region(update.x, update.y,
                                      update.x + update.width,
                                      update.y + update.height);
        gui_clock_draw();
        gui_cursor_draw();
        return result;
    }

    struct maios_display_event event = {0};
    uint64_t deadline = scheduler_ticks() + (timeout ? 1u : 0u);
    do {
        gui_mouse_poll();
        if (gui_netsurf_mouse_count) {
            struct gui_netsurf_mouse_event pending =
                gui_netsurf_mouse_events[gui_netsurf_mouse_head];
            gui_netsurf_mouse_head = (gui_netsurf_mouse_head + 1) % GUI_NETSURF_MOUSE_QUEUE_SIZE;
            --gui_netsurf_mouse_count;
            event.type = pending.type;
            event.value = pending.value;
            event.pressed = pending.pressed;
            event.x = pending.x;
            event.y = pending.y;
        } else {
            unsigned char key = (unsigned char)read_key_mode(0);
            if (key) {
                if (key == 0x8f) {
                    gui_netsurf_set_maximized(!gui_netsurf_maximized);
                    if (!timeout) return 0;
                    continue;
                }
                event.type = key == 0x8e ? MAIOS_DISPLAY_QUIT : MAIOS_DISPLAY_KEY;
                event.value = key;
            }
        }
        if (event.type)
            return memory_copy_to_user(argument, &event, sizeof(event)) ? 1 : -14;
        if (timeout && scheduler_ticks() < deadline)
            kernel_lock_wait_interrupt();
    } while (scheduler_ticks() < deadline);
    return 0;
}

/* Left edge of the minimize button, from the window's right edge: windows
 * that cannot be maximized put it where the maximize button would be. */
static int gui_minimize_offset(int window){return gui_is_terminal(window)||window==4?86:58;}
static void gui_window(int x,int y,int w,int h,const char *title,int window,int focused)
{
 int terminal=gui_is_terminal(window),full=x==0&&w==gui_ui_width;
 int radius=full?0:12;
 uint32_t body=terminal?gui_terminal_background:THEME_WINDOW;
 uint32_t header_top=terminal?0x3b3842:0xf4f2f6,header_bottom=terminal?0x2f2c35:0xe7e4eb;
 uint32_t title_color=terminal?0xf2f0f4:THEME_TEXT;
 if(!focused)title_color=terminal?0x8f8996:THEME_TEXT_MUTED;
 gui_theme();
 if(!full)theme_shadow(x,y,w,h,radius,16,120);
 theme_fill(x,y,w,h,radius,body,256);
 /* Header: the title bar hit area is y..y+28; content starts at y+32. */
 theme_gradient(x,y,w,33,radius,header_top,header_bottom,256);
 theme_fill(x,y+20,w,13,0,header_bottom,256);
 theme_fill(x,y+32,w,1,0,terminal?0x1d1b21:0xd5d1da,256);
 theme_text(x+(w-theme_text_width(title,15))/2,y+7,title,15,title_color);
 /* Buttons keep their hit boxes: close x+w-30, maximize x+w-58, minimize x+w-86. */
 theme_disk(x+w-17,y+15,10,THEME_ACCENT,256);
 theme_icon(THEME_ICON_CLOSE,x+w-27,y+5,20);
 {
  uint32_t button=terminal?0x4a4652:0xd9d5de,glyph=terminal?0xf2f0f4:0x4a4650;
  int minimize=x+w-gui_minimize_offset(window);
  if(terminal||window==4){
   theme_disk(x+w-44,y+15,10,button,256);
   theme_outline(x+w-49,y+10,10,10,2,glyph,256);
  }
  theme_disk(minimize+14,y+15,10,button,256);
  theme_fill(minimize+9,y+16,10,2,1,glyph,256);
 }
 /* Content: square top under the header, rounded bottom like the frame. */
 theme_fill(x+1,y+33,w-2,h-34-radius,0,body,256);
 if(radius)theme_fill(x+1,y+h-2*radius,w-2,2*radius-1,radius-1,body,256);
}
#define GUI_BROWSER_COLUMNS 80
#define GUI_BROWSER_ROWS 23
enum {
 GUI_BROWSER_SLASH_X = 454,
 GUI_BROWSER_SLASH_Y = 40,
 GUI_BROWSER_SLASH_WIDTH = 36,
 GUI_BROWSER_SLASH_HEIGHT = 20,
 GUI_BROWSER_ADDRESS_COLUMNS = 73
};
static char gui_browser_url[256];
static char gui_browser_response[16385];
static char gui_browser_text[16385];
static size_t gui_browser_length, gui_browser_scroll;
static const char *gui_browser_status = "Digite um endereco HTTP e pressione Enter.";
static char gui_browser_http_status[9] = "HTTP 000";

static void gui_browser_fetch(void)
{
 const char *url=gui_browser_url;
 char host[256], authority[256], request[640];
 uint32_t address;
 uint16_t port=80;
 size_t n=0;
 gui_browser_scroll=0;
 gui_browser_text[0]=0;
 gui_browser_status="Endereco HTTP invalido.";
 if(starts_with(url,"https://")){
  gui_browser_status="Este navegador aceita apenas HTTP.";
  return;
 }
 if(starts_with(url,"http://"))url+=7;
 while(url[n]&&url[n]!='/'&&url[n]!='?'&&url[n]!='#'){
  char c=url[n];
  if(!((c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9')||
       c=='.'||c=='-'||c==':'))return;
  authority[n]=host[n]=c;
  ++n;
 }
 if(!n||host[0]==':')return;
 authority[n]=host[n]=0;
 for(size_t i=0;i<n;++i){
  if(host[i]!=':')continue;
  host[i]=0;
  if(!parse_port(host+i+1,&port))return;
  break;
 }
 const char *path=url+n;
 size_t length=0;
 const char *part="GET ";
 while(*part)request[length++]=*part++;
 if(*path!='/')request[length++]='/';
 while(*path&&*path!='#'){
  if((unsigned char)*path<=32||(unsigned char)*path>=127)return;
  request[length++]=*path++;
 }
 part=" HTTP/1.0\r\nHost: ";
 while(*part)request[length++]=*part++;
 part=authority;
 while(*part)request[length++]=*part++;
 part="\r\nConnection: close\r\nAccept: text/html, text/plain\r\n\r\n";
 while(*part)request[length++]=*part++;

 gui_browser_status="Rede indisponivel.";
 if(!network_stack_ready)return;
 gui_browser_status="A rede esta ocupada.";
 if(net_tcp_server_busy())return;
 net_clear_interrupt();
 gui_browser_status="Falha ao resolver o endereco.";
 if(!parse_ipv4(host,&address)&&!net_dns_resolve(host,&address))return;
 gui_browser_status="Falha na conexao HTTP.";
 if(!net_tcp_connect(address,port))return;

 size_t used=0;
 int complete=0;
 if(net_tcp_send((const uint8_t *)request,(uint16_t)length)){
  while(used<sizeof(gui_browser_response)-1){
   uint16_t received=0;
   int result=net_tcp_receive((uint8_t *)gui_browser_response+used,
                             sizeof(gui_browser_response)-1-used,&received);
   if(result!=1){
    complete=net_tcp_last_read_error()==NET_TCP_READ_ERROR_FIN;
    break;
   }
   used+=received;
  }
 }
 (void)net_tcp_close();
 net_clear_interrupt();
 if(!used)return;

 char *response=gui_browser_response;
 response[used]=0;
 gui_browser_status="Resposta HTTP invalida.";
 if(used<12||!starts_with(response,"HTTP/1.")||response[8]!=' ')return;
 for(int i=0;i<3;++i){
  if(response[9+i]<'0'||response[9+i]>'9')return;
  gui_browser_http_status[5+i]=response[9+i];
 }
 char *body=response;
 while(*body&&!starts_with(body,"\r\n\r\n"))++body;
 if(!*body)return;
 *body=0;
 body+=4;
 int html=0, unsupported=0;
 for(char *line=response;*line;){
  char *end=line;
  while(*end&&*end!='\r')++end;
  char *value=line;
  while(value<end&&*value!=':'){
   if(*value>='A'&&*value<='Z')*value+='a'-'A';
   ++value;
  }
  if(value<end){
   ++value;
   while(value<end&&(*value==' '||*value=='\t'))++value;
   if(starts_with(line,"content-type:")){
    html=starts_with(value,"text/html");
    if(!html&&!starts_with(value,"text/plain"))unsupported=1;
   }
   if(starts_with(line,"transfer-encoding:")||
      (starts_with(line,"content-encoding:")&&!starts_with(value,"identity")))
    unsupported=1;
  }
  if(!*end)break;
  if(end[1]!='\n')return;
  line=end+2;
 }
 if(unsupported){
  gui_browser_status="Formato HTTP nao suportado.";
  return;
 }

 size_t out=0;
 const char *hidden=0;
 while(*body){
  if(html&&*body=='<'){
   if(starts_with(body,"<!--")){
    body+=4;
    while(*body&&!starts_with(body,"-->"))++body;
    if(*body)body+=3;
    continue;
   }
   if(hidden){
    if(starts_with(body,hidden))hidden=0;
   }else if(starts_with(body,"<script"))hidden="</script";
   else if(starts_with(body,"<style"))hidden="</style";
   else if(starts_with(body,"<head>"))hidden="</head";
   else if(out&&gui_browser_text[out-1]!='\n'&&
           (starts_with(body,"</p>")||starts_with(body,"</div>")||
            starts_with(body,"</li>")||starts_with(body,"</h")||
            starts_with(body,"<br")))gui_browser_text[out++]='\n';
   while(*body&&*body!='>')++body;
   if(*body)++body;
   continue;
  }
  unsigned char c=*body++;
  if(hidden||c=='\r')continue;
  if(html&&(c==' '||c=='\t'||c=='\n')){
   if(out&&gui_browser_text[out-1]!=' '&&gui_browser_text[out-1]!='\n')
    gui_browser_text[out++]=' ';
  }else if(c=='\n'||c=='\t'||(c>=32&&c<127)){
   gui_browser_text[out++]=c=='\t'?' ':c;
  }else if(c>=192)gui_browser_text[out++]='?';
 }
 gui_browser_text[out]=0;
 gui_browser_status=complete?gui_browser_http_status:
                    used==sizeof(gui_browser_response)-1?"Limite de 16 KiB atingido.":
                    "Resposta HTTP incompleta.";
}

static void gui_browser_draw(int x,int y)
{
 size_t offset=gui_browser_length>GUI_BROWSER_ADDRESS_COLUMNS?
               gui_browser_length-GUI_BROWSER_ADDRESS_COLUMNS:0;
 theme_fill(x+8,y+38,442,24,8,0xf1eef3,256);
 theme_outline(x+8,y+38,442,24,8,0xd5d1da,256);
 theme_fill(x+GUI_BROWSER_SLASH_X,y+GUI_BROWSER_SLASH_Y,
            GUI_BROWSER_SLASH_WIDTH,GUI_BROWSER_SLASH_HEIGHT,7,THEME_ACCENT,256);
 gui_char(x+GUI_BROWSER_SLASH_X+13,y+GUI_BROWSER_SLASH_Y+3,'/',0x00ffffff,2);
 gui_text(x+10,y+45,gui_browser_url+offset,0x002e242d,1);
 gui_text(x+10,y+66,gui_browser_status,0x002e242d,1);
 theme_text(x+10,y+318,"Enter abre   \342\206\225 rolam   Esc fecha",12,THEME_TEXT_MUTED);
 size_t row=0, col=0;
 for(const char *p=gui_browser_text;*p;++p){
  if(*p!='\n'){
   if(col==GUI_BROWSER_COLUMNS){++row;col=0;}
   if(row>=gui_browser_scroll+GUI_BROWSER_ROWS)break;
   if(row>=gui_browser_scroll)
    gui_char(x+10+(int)col*6,y+84+(int)(row-gui_browser_scroll)*10,*p,0x002e242d,1);
   ++col;
  }else{++row;col=0;}
 }
}

static void gui_browser_key(char key)
{
 if(key=='\b'&&gui_browser_length)gui_browser_url[--gui_browser_length]=0;
 else if((uint8_t)key==0x80&&gui_browser_scroll)--gui_browser_scroll;
 else if((uint8_t)key==0x81){
  size_t row=0,col=0;
  for(const char *p=gui_browser_text;*p;++p){
   if(*p=='\n'){++row;col=0;}
   else if(++col>GUI_BROWSER_COLUMNS){++row;col=1;}
  }
  if(gui_browser_scroll+GUI_BROWSER_ROWS<=row)++gui_browser_scroll;
 }else if((uint8_t)key>=32&&(uint8_t)key<127&&
          gui_browser_length<sizeof(gui_browser_url)-1){
  gui_browser_url[gui_browser_length++]=key;
  gui_browser_url[gui_browser_length]=0;
 }
}

static const char gui_netsurf_binary[] = "/apps/netsurf/bin/nsfb";
static int gui_netsurf_available;
static const char gui_firefox_compositor[] = "/apps/firefox/bin/maios-wayland";
static int gui_firefox_available;

static void gui_netsurf_launch(void)
{
    if (background_ssh_running) {
        print("Use ssh-stop antes de abrir o NetSurf.\n");
        return;
    }
    char invocation[] = "/apps/netsurf/bin/nsfb -f maios -w 640 -h 400 file:///apps/netsurf/share/netsurf/google-search.html";
    gui_cursor_restore();
    gui_fill_physical(0,0,(int)gui_width,(int)gui_height,0x00241c23);
    gui_browser_frame_width = NETSURF_WIDTH;
    gui_browser_frame_height = NETSURF_HEIGHT;
    gui_netsurf_maximized = 0;
    for (size_t i = 0; i < sizeof(gui_netsurf_framebuffer) / sizeof(gui_netsurf_framebuffer[0]); ++i)
        gui_netsurf_framebuffer[i] = 0;
    gui_netsurf_active = 1;
    gui_netsurf_draw_bar();
    gui_netsurf_x = gui_netsurf_y = -1;
    gui_netsurf_mouse_head = gui_netsurf_mouse_count = 0;
    run_linux_file(invocation, "Executavel do NetSurf nao encontrado.\n");
    gui_netsurf_active = 0;
    gui_custom_cursor_active = 0;
    gui_cursor_restore();
}

/* Progress screen shown in the browser area until Firefox presents its first
 * frame. Startup takes from tens of seconds to minutes; the stages are real
 * (compositor running, first frame) and the bar eases toward 95 %. */
static uint64_t gui_firefox_started_at, gui_firefox_splash_next;
static int gui_firefox_splash_layout = -1;

static uint32_t gui_lerp_color(uint32_t a, uint32_t b, int position, int length)
{
 if (length <= 0) return a;
 if (position < 0) position = 0;
 if (position > length) position = length;
 uint32_t out = 0;
 for (int shift = 0; shift <= 16; shift += 8) {
  int ca = (int)(a >> shift & 255u), cb = (int)(b >> shift & 255u);
  out |= (uint32_t)(ca + (cb - ca) * position / length) << shift;
 }
 return out;
}

static void gui_firefox_splash_area(int *x, int *y, int *w, int *h)
{
 int view_width, view_height;
 gui_netsurf_view_size(&view_width, &view_height);
 *x = 0; *y = GUI_BAR_HEIGHT;
 *w = gui_logical(view_width); *h = gui_logical(view_height);
}

static void gui_firefox_splash(void)
{
 if (!gui_netsurf_active || !gui_firefox_pending || gui_firefox_presented) return;
 uint64_t now = scheduler_ticks();
 if (now < gui_firefox_splash_next) return;
 gui_firefox_splash_next = now + 10; /* 10 fps is plenty and leaves the CPU to Firefox */
 scheduler_critical_enter(); /* never interleave with the first PRESENT */
 if (gui_firefox_presented) { scheduler_critical_leave(); return; }
 gui_theme();
 gui_cursor_restore();
 int x, y, w, h;
 gui_firefox_splash_area(&x, &y, &w, &h);
 int cx = x + w / 2, cy = y + h / 2;
 if (gui_firefox_splash_layout != gui_netsurf_maximized) {
  gui_firefox_splash_layout = gui_netsurf_maximized;
  theme_gradient(x, y, w, h, 0, 0x26222c, 0x17151b, 256);
  theme_disk(cx, cy - 96, 64, 0xffffff, 18);
  theme_icon(THEME_ICON_FIREFOX, cx - 48, cy - 144, 96);
  const char *title = "Abrindo o Firefox";
  theme_text(cx - theme_text_width(title, 24) / 2, cy - 20, title, 24, 0xffffff);
  const char *hint = "A primeira abertura prepara o perfil e pode levar alguns minutos.";
  theme_text(cx - theme_text_width(hint, 13) / 2, cy + 104, hint, 13, 0x8d8694);
 }
 /* Stage text and elapsed time. */
 unsigned int seconds = (unsigned int)((now - gui_firefox_started_at) / 100u);
 char status[64];
 const char *stage = gui_firefox_compositor_seen ? "Carregando o Firefox" : "Iniciando o servidor gr\341fico";
 size_t n = 0;
 while (stage[n] && n < 40) { status[n] = stage[n]; ++n; }
 status[n++] = ' '; status[n++] = '\267'; status[n++] = ' ';
 char digits[8]; int d = 0; unsigned int v = seconds;
 do { digits[d++] = (char)('0' + v % 10); v /= 10; } while (v);
 while (d) status[n++] = digits[--d];
 status[n++] = ' '; status[n++] = 's'; status[n] = 0;
 /* Repaint the text band with the background gradient at that height. */
 uint32_t band_top = gui_lerp_color(0x26222c, 0x17151b, cy + 20 - y, h);
 uint32_t band_bottom = gui_lerp_color(0x26222c, 0x17151b, cy + 46 - y, h);
 theme_gradient(cx - 220, cy + 20, 440, 26, 0, band_top, band_bottom, 256);
 theme_text(cx - theme_text_width(status, 14) / 2, cy + 22, status, 14, 0xc9c2cf);
 /* Progress: eases toward 95 % (about 60 % after 60 s), split by stage. */
 int permille = (int)(950u - 950u * 60u / (60u + seconds));
 if (!gui_firefox_compositor_seen && permille > 150) permille = 150;
 int track_w = 320, fill_w = track_w * permille / 1000;
 theme_fill(cx - track_w / 2, cy + 60, track_w, 8, 4, 0x3a3640, 256);
 if (fill_w > 8) theme_gradient(cx - track_w / 2, cy + 60, fill_w, 8, 4, 0xff8a3d, THEME_ACCENT, 256);
 /* A highlight sweeping along the filled part shows it is alive. */
 if (fill_w > 40) {
  int left = cx - track_w / 2, glow = left + (int)(now * 3u % (uint64_t)(fill_w - 40));
  theme_fill(glow, cy + 60, 40, 8, 4, 0xffffff, 70);
 }
 gui_cursor_draw();
 scheduler_critical_leave();
}

static void gui_firefox_launch(void)
{
    if (background_ssh_running) {
        print("Use ssh-stop antes de abrir o Firefox.\n");
        return;
    }
    gui_cursor_restore();
    gui_fill_physical(0,0,(int)gui_width,(int)gui_height,0x00241c23);
    gui_browser_frame_width = MAIOS_FIREFOX_WIDTH;
    gui_browser_frame_height = MAIOS_FIREFOX_HEIGHT;
    gui_netsurf_maximized = 0;
    for (size_t i = 0; i < sizeof(gui_netsurf_framebuffer) / sizeof(gui_netsurf_framebuffer[0]); ++i)
        gui_netsurf_framebuffer[i] = 0;
    gui_netsurf_active = 1;
    gui_firefox_pending = 1;
    gui_firefox_compositor_seen = gui_firefox_presented = 0;
    gui_firefox_started_at = scheduler_ticks();
    gui_firefox_splash_next = 0;
    gui_firefox_splash_layout = -1;
    gui_netsurf_draw_bar();
    gui_firefox_splash();
    gui_netsurf_x = gui_netsurf_y = -1;
    gui_netsurf_mouse_head = gui_netsurf_mouse_count = 0;
    extern void gui_firefox_worker(void *argument);
    if (task_create(gui_firefox_worker, 0) < 0) {
        gui_firefox_pending = 0;
        gui_netsurf_active = 0;
    gui_custom_cursor_active = 0;
        print("Nao foi possivel criar a tarefa do Firefox.\n");
        gui_cursor_restore();
    }
}

void gui_firefox_worker(void *argument)
{
    (void)argument;
    gui_firefox_task_owner = (int)task_current_id();
    char invocation[] = "/apps/firefox/bin/maios-wayland /apps/firefox/firefox-bin";
    run_linux_file(invocation, "Compositor Wayland ou Firefox nao instalado.\n");
    gui_firefox_task_owner = -1;
    gui_firefox_pending = 0;
    gui_netsurf_active = 0;
    gui_custom_cursor_active = 0;
    gui_netsurf_draw_bar();
    gui_cursor_restore();
}

enum { GUI_MENU_BASE_COUNT = 5, GUI_MENU_FIRST_ROW = 37 };
static const char *const gui_menu_labels[] = {
 "Terminal", "Arquivos", "Sobre o maiOS", "Navegador HTTP", "Fechar janela", "NetSurf", "Firefox"
};
static const int gui_menu_windows[] = {1, 2, 3, 5, 0, 6};
static int gui_menu_count(void){return GUI_MENU_BASE_COUNT+gui_netsurf_available+gui_firefox_available;}
static int gui_menu_height(void){return 240+35*(gui_netsurf_available+gui_firefox_available);}
static int gui_menu_window(int row)
{
 if(row<GUI_MENU_BASE_COUNT)return gui_menu_windows[row];
 row-=GUI_MENU_BASE_COUNT;
 if(gui_netsurf_available){if(!row)return 6;--row;}
 if(gui_firefox_available&&!row)return 7;
 return 0;
}
static const char *gui_menu_label(int row)
{
 if(row<GUI_MENU_BASE_COUNT)return gui_menu_labels[row];
 row-=GUI_MENU_BASE_COUNT;
 if(gui_netsurf_available){if(!row)return "NetSurf";--row;}
 if(gui_firefox_available&&!row)return "Firefox";
 return "";
}
static void gui_menu_open(void){
 uint32_t inode;
 gui_menu_selection=0;
 gui_netsurf_available=disk_ready&&ext4_inode_number(gui_netsurf_binary,&inode);
 gui_firefox_available=disk_ready&&ext4_inode_number(gui_firefox_compositor,&inode);
}

static int gui_menu_icon(int window){
 if(gui_is_terminal(window))return THEME_ICON_TERMINAL;
 switch(window){
 case 1:return THEME_ICON_TERMINAL; case 2:return THEME_ICON_FOLDER; case 3:return THEME_ICON_INFO;
 case 5:return THEME_ICON_GLOBE; case 6:return THEME_ICON_NETSURF; case 7:return THEME_ICON_FIREFOX;
 default:return THEME_ICON_CLOSE;
 }
}
static void gui_about_draw(int x,int y,int w){
 theme_icon(THEME_ICON_INFO,x+w/2-32,y+52,64);
 theme_text(x+w/2-theme_text_width("maiOS",34)/2,y+124,"maiOS",34,THEME_TEXT);
 const char *subtitle="Sistema operacional experimental";
 theme_text(x+w/2-theme_text_width(subtitle,16)/2,y+174,subtitle,16,THEME_TEXT_MUTED);
 const char *lines[]={"Kernel x86_64 com ext4, rede e ABI Linux",
  "Firefox, NetSurf, Python e Vim","Vers\343o 0.1"};
 for(int i=0;i<3;++i)
  theme_text(x+w/2-theme_text_width(lines[i],14)/2,y+218+i*24,lines[i],14,i==2?THEME_TEXT_MUTED:THEME_TEXT);
}

typedef struct { int target, icon, separator; const char *label; } gui_dock_item_t;
typedef struct {
 int count, hovered, panel_x, panel_y, panel_w;
 int left[GUI_DOCK_MAX_ITEMS], size[GUI_DOCK_MAX_ITEMS];
 gui_dock_item_t items[GUI_DOCK_MAX_ITEMS];
} gui_dock_layout_t;

static int gui_dock_running(int target, int window)
{
 (void)window;
 if (target == 1) {
  for (int i = 0; i < GUI_TERMINALS; ++i) if (gui_terminals[i].open) return 1;
  return 0;
 }
 switch (target) {
 case 2: case 3: case 4: case 5: return gui_window_shown(target) || gui_minimized[target];
 default: return 0;
 }
}

static void gui_dock_add(gui_dock_layout_t *dock, int target, int icon, const char *label, int separator)
{
 if (dock->count == GUI_DOCK_MAX_ITEMS) return;
 dock->items[dock->count++] = (gui_dock_item_t){target, icon, separator, label};
}

/* Icons grow near the pointer (quadratic falloff) and the panel widens with them. */
static void gui_dock_layout(gui_dock_layout_t *dock, int window, int mouse_x, int mouse_y)
{
 dock->count = 0;
 dock->hovered = -1;
 gui_dock_add(dock, 1, THEME_ICON_TERMINAL, "Terminal", 0);
 gui_dock_add(dock, 2, THEME_ICON_FOLDER, "Arquivos", 0);
 gui_dock_add(dock, 5, THEME_ICON_GLOBE, "Navegador HTTP", 0);
 if (gui_netsurf_available) gui_dock_add(dock, 6, THEME_ICON_NETSURF, "NetSurf", 0);
 if (gui_firefox_available) gui_dock_add(dock, 7, THEME_ICON_FIREFOX, "Firefox", 0);
 int trailing = 1;
 (void)window;
 if (gui_window_shown(4) || gui_minimized[4]) { gui_dock_add(dock, 4, THEME_ICON_EDITOR, "Editor de texto", 1); trailing = 0; }
 gui_dock_add(dock, 3, THEME_ICON_INFO, "Sobre o maiOS", trailing);

 int separators = 0;
 for (int i = 0; i < dock->count; ++i) separators += dock->items[i].separator;
 int base_total = dock->count * GUI_DOCK_BASE + (dock->count - 1) * GUI_DOCK_GAP +
                  separators * GUI_DOCK_SEPARATOR;
 dock->panel_y = gui_ui_height - GUI_DOCK_MARGIN - GUI_DOCK_PANEL;
 int hovering = mouse_y >= dock->panel_y - GUI_DOCK_GROW - 8 && mouse_y < gui_ui_height &&
                mouse_x >= gui_ui_width / 2 - base_total / 2 - GUI_DOCK_RANGE / 2 &&
                mouse_x < gui_ui_width / 2 + base_total / 2 + GUI_DOCK_RANGE / 2;
 int cursor = gui_ui_width / 2 - base_total / 2, total = 0;
 for (int i = 0; i < dock->count; ++i) {
  if (dock->items[i].separator) cursor += GUI_DOCK_SEPARATOR;
  int center = cursor + GUI_DOCK_BASE / 2, distance = mouse_x > center ? mouse_x - center : center - mouse_x;
  int grow = hovering && distance < GUI_DOCK_RANGE ?
             GUI_DOCK_GROW * (GUI_DOCK_RANGE - distance) * (GUI_DOCK_RANGE - distance) /
             (GUI_DOCK_RANGE * GUI_DOCK_RANGE) : 0;
  dock->size[i] = GUI_DOCK_BASE + grow;
  total += dock->size[i];
  cursor += GUI_DOCK_BASE + GUI_DOCK_GAP;
 }
 total += (dock->count - 1) * GUI_DOCK_GAP + separators * GUI_DOCK_SEPARATOR;
 int left = gui_ui_width / 2 - total / 2;
 dock->panel_x = left - GUI_DOCK_PAD;
 dock->panel_w = total + 2 * GUI_DOCK_PAD;
 int bottom = dock->panel_y + GUI_DOCK_PANEL - 9;
 for (int i = 0; i < dock->count; ++i) {
  if (dock->items[i].separator) left += GUI_DOCK_SEPARATOR;
  dock->left[i] = left;
  if (hovering && mouse_x >= left - GUI_DOCK_GAP / 2 && mouse_x < left + dock->size[i] + GUI_DOCK_GAP / 2 &&
      mouse_y >= bottom - dock->size[i] && mouse_y < gui_ui_height)
   dock->hovered = i;
  left += dock->size[i] + GUI_DOCK_GAP;
 }
}

/* Top of the area the dock may paint (magnified icons and the name label). */
static int gui_dock_band_top(void)
{
 return gui_ui_height - GUI_DOCK_MARGIN - GUI_DOCK_PANEL - GUI_DOCK_GROW - 44;
}

static void gui_dock_draw(int window)
{
 gui_dock_layout_t dock;
 gui_dock_layout(&dock, window, gui_logical(gui_mouse_x), gui_logical(gui_mouse_y));
 theme_shadow(dock.panel_x, dock.panel_y, dock.panel_w, GUI_DOCK_PANEL, 20, 18, 120);
 theme_fill(dock.panel_x, dock.panel_y, dock.panel_w, GUI_DOCK_PANEL, 20, 0x2a2730, 200);
 theme_outline(dock.panel_x, dock.panel_y, dock.panel_w, GUI_DOCK_PANEL, 20, 0xffffff, 40);
 int bottom = dock.panel_y + GUI_DOCK_PANEL - 9;
 for (int i = 0; i < dock.count; ++i) {
  if (dock.items[i].separator)
   theme_fill(dock.left[i] - GUI_DOCK_SEPARATOR / 2 - GUI_DOCK_GAP / 2, dock.panel_y + 14, 1,
              GUI_DOCK_PANEL - 28, 0, 0xffffff, 60);
  theme_icon(dock.items[i].icon, dock.left[i], bottom - dock.size[i], dock.size[i]);
  if (gui_dock_running(dock.items[i].target, window))
   theme_disk(dock.left[i] + dock.size[i] / 2, dock.panel_y + GUI_DOCK_PANEL - 4, 2, 0xffffff, 230);
 }
 if (dock.hovered >= 0) {
  int i = dock.hovered, text_w = theme_text_width(dock.items[i].label, 13);
  int box_x = dock.left[i] + dock.size[i] / 2 - text_w / 2 - 10;
  int box_y = bottom - dock.size[i] - 36;
  theme_fill(box_x, box_y, text_w + 20, 26, 8, 0x2a2730, 235);
  theme_text(box_x + 10, box_y + 4, dock.items[i].label, 13, 0xffffff);
 }
}

/* Redraws only the dock band, unless a window reaches into it. */
static void gui_draw(int menu,int window);
static void gui_dock_refresh(int menu, int window)
{
 int band_top = gui_dock_band_top();
 for (int i = 0; i < gui_stack_count; ++i) {
  int wx, wy, ww, wh;
  gui_window_bounds(gui_stack[i], &wx, &wy, &ww, &wh);
  if (wy + wh > band_top) { gui_cursor_restore(); gui_draw(menu, window); return; }
 }
 gui_cursor_restore();
 int offscreen = gui_offscreen_begin();
 theme_wallpaper(0, band_top, gui_ui_width, gui_ui_height - band_top);
 gui_dock_draw(window);
 if (offscreen) gui_offscreen_end(gui_scaled(band_top), (int)gui_height);
 gui_cursor_draw();
}

static int gui_dock_hit(int window, int x, int y)
{
 gui_dock_layout_t dock;
 gui_dock_layout(&dock, window, x, y);
 return dock.hovered >= 0 ? dock.items[dock.hovered].target : -1;
}

/* Hover key: changes whenever the magnification would look different. */
static int gui_dock_hover_key(int window)
{
 int x = gui_logical(gui_mouse_x), y = gui_logical(gui_mouse_y);
 if (y < gui_dock_band_top()) return -1;
 gui_dock_layout_t dock;
 gui_dock_layout(&dock, window, x, y);
 if (x < dock.panel_x - GUI_DOCK_RANGE || x > dock.panel_x + dock.panel_w + GUI_DOCK_RANGE) return -1;
 return (x / 3) * 64 + dock.hovered + 1;
}

/* Brings a window to the front and gives it the keyboard. */
static void gui_focus(int *window,int target){
 if(target<1||target>=GUI_WINDOWS||target==6||target==7)return;
 gui_unstack(target);
 gui_stack[gui_stack_count++]=target;
 *window=target;
 gui_terminal_active=gui_is_terminal(target);
 gui_minimized[target]=0;
 if(gui_terminal_active){gui_terminal_switch(gui_terminal_slot(target));gui_terminal_begin();}
}
/* Takes a window off the screen (closed or minimized); the one behind it
 * gets the focus. */
static void gui_hide(int *window,int target){
 gui_unstack(target);
 *window=gui_stack_count?gui_stack[gui_stack_count-1]:0;
 gui_terminal_active=gui_is_terminal(*window);
 if(gui_terminal_active)gui_terminal_switch(gui_terminal_slot(*window));
}
/* Moves a window from the screen to the taskbar. */
static void gui_minimize(int *window,int target){
 if(target<1||target>=GUI_WINDOWS)return;
 gui_minimized[target]=++gui_minimize_serial;
 gui_hide(window,target);
}
/* The most recently minimized window, or 0. */
static int gui_last_minimized(void){
 int best=0;
 for(int i=1;i<GUI_WINDOWS;++i)if(gui_minimized[i]&&(!best||gui_minimized[i]>gui_minimized[best]))best=i;
 return best;
}
static const char *gui_window_title(int window){
 static const char *const terminals[GUI_TERMINALS]={"Terminal","Terminal 2","Terminal 3","Terminal 4","Terminal 5"};
 if(gui_is_terminal(window))return terminals[gui_terminal_slot(window)];
 switch(window){ case 2:return "Arquivos"; case 4:return "Editor de texto";
 case 5:return "Navegador HTTP"; default:return "Sobre o maiOS";
 }
}
/* Minimized windows sit in the taskbar, right of "Iniciar", oldest first.
 * Draws them when draw is set; returns the one at (x,y), or 0. */
static int gui_taskbar_minimized(int draw,int x,int y){
 enum { FIRST_X = 140, GAP = 6, CLOCK_AREA = 308 };
 int left=FIRST_X,previous=0;
 gui_theme();
 for(;;){
  int next=0;
  for(int i=1;i<GUI_WINDOWS;++i)
   if(gui_minimized[i]>previous&&(!next||gui_minimized[i]<gui_minimized[next]))next=i;
  if(!next)return 0;
  previous=gui_minimized[next];
  const char *label=gui_window_title(next);
  int w=32+theme_text_width(label,14)+12;
  if(left+w>gui_ui_width-CLOCK_AREA)return 0;
  int icon=next==4?THEME_ICON_EDITOR:gui_menu_icon(next);
  if(draw){
   gui_panel_button(left,w,icon,label,0x3a3641);
   theme_outline(left,4,w,24,8,0xffffff,40);
  }
  else if(x>=left&&x<left+w&&y>=4&&y<28)return next;
  left+=w+GAP;
 }
}
/* Closes the focused window. The editor may refuse once to warn about
 * unsaved changes. */
static void gui_close_focused(int *window,size_t *command_length){
 int target=*window;
 if(!target)return;
 if(target==4){
  if(!gui_editor_close())return;
  gui_hide(window,4);
  if(gui_window_shown(gui_editor_return_window))gui_focus(window,gui_editor_return_window);
  return;
 }
 if(gui_is_terminal(target)){
  if(pacman_job_owns(gui_terminal_slot(target)))pacman_job_detach();
  gui_terminal_switch(gui_terminal_slot(target));
  *command_length=0;gui_terminal_close();gui_terminals[gui_terminal_slot(target)].maximized=0;
 }
 gui_minimized[target]=0;
 gui_hide(window,target);
}
/* Topmost window under a point, or 0. */
static int gui_window_at(int x,int y){
 for(int i=gui_stack_count-1;i>=0;--i){
  int wx,wy,ww,wh;gui_window_bounds(gui_stack[i],&wx,&wy,&ww,&wh);
  if(x>=wx&&x<wx+ww&&y>=wy&&y<wy+wh)return gui_stack[i];
 }
 return 0;
}
/* Opens the selected file (or a new one) in the editor, which edits one file
 * at a time: if it is already open, it just comes to the front. */
static void gui_files_edit(int *window,int create){
 if(gui_minimized[4]||gui_window_shown(4)){gui_focus(window,4);return;}
 if(create?gui_editor_open(1,gui_files_path,0):
    gui_editor_open(0,gui_files_path,gui_files_entries[gui_files_selected].name)){
  gui_editor_return_window=2;gui_focus(window,4);
 }
}
/* Opens another terminal window, a little below and right of the last one.
 * With every terminal already open, brings the newest one to the front. */
static void gui_terminal_new(int *window){
 int slot=-1,open=0;
 for(int i=0;i<GUI_TERMINALS;++i){if(gui_terminals[i].open)++open;else if(slot<0)slot=i;}
 if(slot<0){
  for(int i=gui_stack_count-1;i>=0;--i)if(gui_is_terminal(gui_stack[i])){gui_focus(window,gui_stack[i]);return;}
  int best=0;
  for(int i=1;i<GUI_WINDOWS;++i)if(gui_is_terminal(i)&&gui_minimized[i]&&(!best||gui_minimized[i]>gui_minimized[best]))best=i;
  if(best)gui_focus(window,best);
  return;
 }
 int id=gui_terminal_ids[slot];
 gui_terminal_t *t=&gui_terminals[slot];
 t->open=1;t->started=0;t->maximized=0;t->command_length=0;t->cwd[0]=0;
 if(slot==gui_terminal_current){gui_terminal_started=0;gui_command_length=0;}
 gui_minimized[id]=0;
 gui_window_positioned[id]=0;
 int x,y,w,h;gui_window_bounds(id,&x,&y,&w,&h);
 x+=open*30;y+=open*30;
 if(x+w>gui_ui_width)x=gui_ui_width-w;
 if(y+h>gui_ui_height-GUI_DOCK_RESERVE)y=GUI_BAR_HEIGHT+4;
 gui_window_pos_x[id]=x;gui_window_pos_y[id]=y;gui_window_positioned[id]=1;
 gui_focus(window,id);
}
/* The dock's terminal icon: a new terminal when one already has the focus
 * or none is open, otherwise the frontmost (or last minimized) terminal. */
static void gui_terminal_dock(int *window){
 if(!gui_is_terminal(*window)){
  for(int i=gui_stack_count-1;i>=0;--i)if(gui_is_terminal(gui_stack[i])){gui_focus(window,gui_stack[i]);return;}
  int best=0;
  for(int i=1;i<GUI_WINDOWS;++i)if(gui_is_terminal(i)&&gui_minimized[i]&&(!best||gui_minimized[i]>gui_minimized[best]))best=i;
  if(best){gui_focus(window,best);return;}
 }
 gui_terminal_new(window);
}
/* Opens what the menu or the dock asked for. */
static void gui_open_target(int *window,int target){
 if(target==1){gui_terminal_dock(window);return;}
 if(target==6){gui_netsurf_launch();return;}
 if(target==7){gui_firefox_launch();return;}
 if(target==2&&!gui_window_shown(2))gui_files_refresh(".");
 gui_focus(window,target);
}
static void gui_draw_scene(int menu,int window);
static void gui_draw(int menu,int window){
 int offscreen=gui_offscreen_begin();
 gui_draw_scene(menu,window);
 if(offscreen)gui_offscreen_end(0,(int)gui_height);
}
static void gui_draw_scene(int menu,int window){
 gui_theme();
 theme_wallpaper(0,GUI_BAR_HEIGHT,gui_ui_width,gui_ui_height-GUI_BAR_HEIGHT);
 for(int i=0;i<gui_stack_count;++i){
  int shown=gui_stack[i];
  int wx,wy,ww,wh;gui_window_bounds(shown,&wx,&wy,&ww,&wh);
  gui_window(wx,wy,ww,wh,gui_window_title(shown),shown,shown==window);
  if(gui_is_terminal(shown)){
   theme_text(wx+14,wy+8,"F2 maximiza  F3 minimiza  F4 novo",12,0x9d95a3);
   if(gui_terminal_slot(shown)==gui_terminal_current){
    gui_terminal_sync_size();
    gui_terminal_painting=1;
    gui_terminal_flush(1);
    gui_terminal_painting=0;
   }else gui_terminal_paint_saved(shown);
  }
  else if(shown==2)gui_files_draw(wx,wy);
  else if(shown==4)gui_editor_draw(wx,wy,ww,wh);
  else if(shown==5)gui_browser_draw(wx,wy);
  else gui_about_draw(wx,wy,ww);
 }
 gui_panel_background(0,gui_ui_width);
 gui_panel_button(8,122,THEME_ICON_GRID,"Iniciar",menu?THEME_ACCENT_DARK:THEME_ACCENT);
 gui_taskbar_minimized(1,0,0);
 gui_clock_draw();
 gui_dock_draw(window);
 if(menu){
  int height=gui_menu_height(),top=GUI_BAR_HEIGHT+4; /* drops down from the bar */
  theme_shadow(8,top,220,height,14,16,150);
  theme_fill(8,top,220,height,14,0x2a2730,248);
  theme_outline(8,top,220,height,14,0xffffff,30);
  theme_text(22,top+8,"Aplicativos",13,0xa49dab);
  theme_fill(14,top+GUI_MENU_FIRST_ROW+gui_menu_selection*35,208,31,9,THEME_ACCENT,256);
  for(int i=0;i<gui_menu_count();++i){
   int row_top=top+GUI_MENU_FIRST_ROW+i*35;
   theme_icon(gui_menu_icon(gui_menu_window(i)),22,row_top+4,22);
   theme_text(54,row_top+6,gui_menu_label(i),15,0xffffff);
  }
 }
 gui_cursor_draw();
}
/* Desktop side: copies the job's output into its terminal and, once the job
 * ended, gives that terminal its prompt back. */
static void pacman_job_drain(void){
 if(!pacman_job_task)return;
 if(pacman_job_slot<0){
  pacman_job_tail=pacman_job_head;
  if(pacman_job_finished){pacman_job_task=0;net_client_reserve(0);}
  return;
 }
 if(pacman_job_slot!=gui_terminal_current||term_cells!=term_shadow)return;
 uint32_t head=__atomic_load_n(&pacman_job_head,__ATOMIC_ACQUIRE);
 if(head!=pacman_job_tail){
  ++term_defer_flush;
  while(pacman_job_tail!=head){put_char(pacman_job_output[pacman_job_tail%PACMAN_JOB_OUTPUT]);++pacman_job_tail;}
  --term_defer_flush;
  gui_terminal_flush(0);
 }
 if(pacman_job_finished&&pacman_job_tail==__atomic_load_n(&pacman_job_head,__ATOMIC_ACQUIRE)){
  pacman_job_task=0;pacman_job_slot=-1;net_client_reserve(0);
  gui_console_char('\n');gui_terminal_prompt();
 }
}
static void win_desktop(void){
 if(gui_desktop_active)return;
 if(!gui_fb||gui_width<640||gui_height<480){print("Framebuffer grafico indisponivel; inicie pelo alvo run-grub.\n");return;}
 gui_desktop_active=1;
 gui_mouse_x=(int)gui_width/2;gui_mouse_y=(int)gui_height/2;gui_mouse_init();gui_theme();int menu=0,window=0,browser_was_open=0;gui_menu_open();gui_draw(menu,window);
 int dock_key=-1;uint64_t dock_next=0;
 int old_x=gui_mouse_x,old_y=gui_mouse_y;
 while(local_session_active){
  int click=gui_mouse_poll();
  /* Once Firefox or NetSurf owns the display, the desktop must not repaint
   * over its framebuffer or consume clicks intended for the Wayland client. */
  if(gui_netsurf_active){gui_firefox_splash();browser_was_open=1;kernel_lock_wait_interrupt();continue;}
  if(browser_was_open){browser_was_open=0;gui_cursor_restore();gui_draw(menu,window);}
  if(gui_dragging_window&&!(gui_mouse_buttons&1))gui_dragging_window=0;
  if(gui_dragging_window&&(gui_mouse_buttons&1)){
   int dx=gui_logical(gui_mouse_x)-gui_drag_last_x,dy=gui_logical(gui_mouse_y)-gui_drag_last_y;
   int wx,wy,ww,wh;gui_window_bounds(gui_dragging_window,&wx,&wy,&ww,&wh);
   if(dx||dy){
    wx+=dx;wy+=dy;
    if(wx<0)wx=0;if(wy<GUI_BAR_HEIGHT)wy=GUI_BAR_HEIGHT;
    if(wx+ww>gui_ui_width)wx=gui_ui_width-ww;
    if(wy+28>gui_ui_height)wy=gui_ui_height-28;
    gui_window_pos_x[gui_dragging_window]=wx;gui_window_pos_y[gui_dragging_window]=wy;
    gui_window_positioned[gui_dragging_window]=1;
    gui_drag_last_x=gui_logical(gui_mouse_x);gui_drag_last_y=gui_logical(gui_mouse_y);
    gui_cursor_restore();gui_draw(menu,window);old_x=gui_mouse_x;old_y=gui_mouse_y;
   }
  }
  if(click){
   int x=gui_logical(gui_mouse_x),y=gui_logical(gui_mouse_y),wx=gui_ui_width/2-250,wy=gui_ui_height/2-170,ww=500,wh=340;
   int menu_row=y-(GUI_BAR_HEIGHT+4+GUI_MENU_FIRST_ROW);
   int in_menu=menu&&x>=8&&x<228&&menu_row>=0&&menu_row<gui_menu_count()*35;
   int dock_target=in_menu||menu?-1:gui_dock_hit(window,x,y);
   int bar_target=in_menu||y>=GUI_BAR_HEIGHT?0:gui_taskbar_minimized(0,x,y);
   /* A click on a window behind the focused one brings it to the front and
      also acts on what was clicked, such as its close button. */
   if(!in_menu&&dock_target<0&&!bar_target){
    int hit=gui_window_at(x,y);
    if(hit&&hit!=window)gui_focus(&window,hit);
   }
   if(window)gui_window_bounds(window,&wx,&wy,&ww,&wh);
   if(in_menu){
    gui_menu_selection=menu_row/35;
    int target=gui_menu_window(gui_menu_selection);
    menu=0;
    if(target==1)gui_terminal_new(&window);
    else if(target)gui_open_target(&window,target);
    else gui_close_focused(&window,&gui_command_length); /* "Fechar janela" */
   }
   else if(bar_target){menu=0;gui_focus(&window,bar_target);}
   else if(dock_target>=0){
    if(dock_target!=window||dock_target==1)gui_open_target(&window,dock_target);
   }
   else if(window&&x>=wx+ww-30&&x<wx+ww&&y>=wy&&y<wy+28){gui_close_focused(&window,&gui_command_length);menu=0;}
   else if(window&&x>=wx+ww-gui_minimize_offset(window)&&x<wx+ww-gui_minimize_offset(window)+28&&y>=wy&&y<wy+28){menu=0;gui_minimize(&window,window);}
   else if(window==4&&x>=wx+ww-58&&x<wx+ww-30&&y>=wy&&y<wy+28){gui_editor_maximized=!gui_editor_maximized;}
   else if(window==5&&!menu&&
           x>=wx+GUI_BROWSER_SLASH_X&&x<wx+GUI_BROWSER_SLASH_X+GUI_BROWSER_SLASH_WIDTH&&
           y>=wy+GUI_BROWSER_SLASH_Y&&y<wy+GUI_BROWSER_SLASH_Y+GUI_BROWSER_SLASH_HEIGHT){
    gui_browser_key('/');
   }
   else if(window==2&&x>=wx+4&&x<wx+129&&y>=wy+62&&y<wy+93){gui_files_refresh("/");}
   else if(window==2&&x>=wx+4&&x<wx+129&&y>=wy+93&&y<wy+123){gui_files_refresh("..");}
   else if(window==2&&x>=wx+135&&x<wx+487&&y>=wy+70&&y<wy+70+GUI_FILES_ROWS*27){int index=gui_files_scroll+(y-wy-70)/27;if(index<gui_files_count){if(index==gui_files_selected){if(gui_files_entries[index].directory)gui_files_open_selected();else gui_files_edit(&window,0);}else gui_files_selected=index;}}
   else if(gui_is_terminal(window)&&x>=wx+ww-58&&x<wx+ww-30&&y>=wy&&y<wy+28){gui_terminals[gui_terminal_slot(window)].maximized^=1;}
   else if(window&&y>=wy&&y<wy+28&&x>=wx+8&&x<wx+ww-gui_minimize_offset(window)&&
           !(gui_terminal_maximized(window)||(window==4&&gui_editor_maximized))){
    gui_dragging_window=window;gui_drag_last_x=x;gui_drag_last_y=y;
   }
   else if(y<GUI_BAR_HEIGHT&&x<140){menu=!menu;if(menu)gui_menu_open();}
   gui_cursor_restore();gui_draw(menu,window);old_x=gui_mouse_x;old_y=gui_mouse_y;
  }
  if(old_x!=gui_mouse_x||old_y!=gui_mouse_y){
   gui_cursor_restore();old_x=gui_mouse_x;old_y=gui_mouse_y;gui_cursor_draw();
   /* Dock magnification follows the pointer, at most every other tick. */
   int key=gui_dock_hover_key(window);
   if(key!=dock_key&&scheduler_ticks()>=dock_next){
    dock_key=key;dock_next=scheduler_ticks()+2;
    if(!gui_dragging_window)gui_dock_refresh(menu,window);
   }
  }else if(dock_key!=gui_dock_hover_key(window)&&scheduler_ticks()>=dock_next){
   dock_key=gui_dock_hover_key(window);dock_next=scheduler_ticks()+2;
   if(!gui_dragging_window)gui_dock_refresh(menu,window);
  }
  if ((scheduler_ticks() % 100) == 0) { gui_cursor_restore(); gui_clock_draw(); gui_cursor_draw(); }
  if(!gui_netsurf_active&&(keyboard_unread_waiting()||((inb(0x64)&1)&&!(inb(0x64)&0x20)))){
   char key=read_key();
   if(!key)continue;
   if((uint8_t)key==0x8b && window==4){gui_editor_maximized=!gui_editor_maximized;gui_cursor_restore();gui_draw(menu,window);}
   else if((uint8_t)key==0x8c && (window||gui_last_minimized())){
    /* F3 minimizes the focused window; with none, restores the last one. */
    if(window)gui_minimize(&window,window);else gui_focus(&window,gui_last_minimized());
    menu=0;gui_cursor_restore();gui_draw(menu,window);
   }
   else if((uint8_t)key==0x8b && gui_terminal_active){gui_terminals[gui_terminal_slot(window)].maximized^=1;gui_cursor_restore();gui_draw(menu,window);}
   else if((uint8_t)key==0x8d && gui_terminal_active){gui_terminal_new(&window);gui_cursor_restore();gui_draw(menu,window);}
   else if((uint8_t)key==0x1b && !window && gui_last_minimized()){gui_focus(&window,gui_last_minimized());gui_cursor_restore();gui_draw(menu,window);}
   else if((uint8_t)key==0x1b){if(window){gui_close_focused(&window,&gui_command_length);gui_cursor_restore();gui_draw(menu,window);}else break;}
   else if(menu&&((uint8_t)key==0x80||(uint8_t)key==0x81)){
    gui_menu_selection=(gui_menu_selection+((uint8_t)key==0x80?gui_menu_count()-1:1))%gui_menu_count();
    gui_cursor_restore();gui_draw(menu,window);
   }
   else if(menu&&key=='\n'){
    int target=gui_menu_window(gui_menu_selection);
    menu=0;
    if(target==1)gui_terminal_new(&window);
    else if(target)gui_open_target(&window,target);
    else gui_close_focused(&window,&gui_command_length);
    gui_cursor_restore();gui_draw(menu,window);
   }
   else if(window==5&&!menu){
    if(key=='\n'){
     gui_browser_status="Carregando...";
     gui_cursor_restore();gui_draw(menu,window);
     gui_browser_fetch();
    }else gui_browser_key(key);
   }
   else if(window==4&&!menu){gui_editor_key(key);gui_cursor_restore();gui_draw(menu,window);}
   else if(window==2&&!menu){
    if((uint8_t)key==0x80)gui_files_select(-1);
    else if((uint8_t)key==0x81)gui_files_select(1);
    else if(key=='\n'){if(gui_files_count&&gui_files_entries[gui_files_selected].directory)gui_files_open_selected();else if(gui_files_count)gui_files_edit(&window,0);}
    else if((uint8_t)key==0x8d)gui_files_edit(&window,1);
    else if(key=='\b')gui_files_refresh("..");
    gui_cursor_restore();gui_draw(menu,window);
   }
   else if(gui_terminal_active&&pacman_job_owns(gui_terminal_current)){
    if(key==3&&!pacman_job_cancel){pacman_job_cancel=1;print("^C (cancelando o pacman...)\n");}
   }
   else if(gui_terminal_active){
    if(key=='\n'){
     put_char('\n');gui_command[gui_command_length]=0;
     gui_history_add();
     if(streq(gui_command,"edit")||starts_with(gui_command,"edit ")){
      const char *arg=gui_command+4;while(*arg==' ')++arg;
      char resolved[512],previous[512],name[64];int ok=0;
      if(!*arg)print("Uso: edit ARQUIVO\n");
      else if(gui_minimized[4]||gui_window_shown(4))print("Restaure ou feche o editor aberto.\n");
      else if(!disk_ready)print("Disco indisponivel.\n");
      else if(!ext4_resolve_path(arg,resolved,sizeof(resolved),1))print("Caminho invalido.\n");
      else {
       size_t len=0,slash=0;while(resolved[len]){if(resolved[len]=='/')slash=len;++len;}
       size_t n=len-slash-1;
       if(!n||n>=sizeof(name))print("Nome de arquivo invalido.\n");
       else {for(size_t i=0;i<n;++i)name[i]=resolved[slash+1+i];name[n]=0;if(slash==0)resolved[1]=0;else resolved[slash]=0;
        scheduler_critical_enter();
        if(ext4_pwd(previous,sizeof(previous))&&ext4_chdir(resolved)){
         int type=ext4_entry_type(name);(void)ext4_chdir(previous);
         if(type==1)ok=gui_editor_open(0,resolved,name);
         else if(type==0){ok=gui_editor_open(1,resolved,0);if(ok){for(size_t i=0;i<=n;++i)gui_editor_name[i]=name[i];gui_editor_new=0;gui_editor_dirty=1;gui_editor_status="CTRL S SALVA   ESC VOLTA";}}
        }
        scheduler_critical_leave();
        if(!ok)print("Nao foi possivel abrir o arquivo no editor.\n");
       }
      }
      gui_console_char('\n');gui_terminal_prompt();
      if(ok){gui_editor_return_window=window;gui_focus(&window,4);gui_cursor_restore();gui_draw(menu,window);}
     }else {execute_command(gui_command);if(local_session_active&&!pacman_job_owns(gui_terminal_current)){gui_console_char('\n');gui_terminal_prompt();}}
     gui_command_length=0;
    }
    else if(key=='\t'){
     size_t first=0;while(first<gui_command_length&&gui_command[first]!=' ')++first;
     gui_command_length=first<gui_command_length?autocomplete_argument(gui_command,gui_command_length):autocomplete_command(gui_command,gui_command_length);
    }
    else if(key=='\b'&&gui_command_length){--gui_command_length;put_char('\b');}
    else if((uint8_t)key==0x80||(uint8_t)key==0x81)gui_history_move((uint8_t)key==0x80?-1:1);
    else if((uint8_t)key>=0x20&&(uint8_t)key<0x7f&&gui_command_length<sizeof(gui_command)-1){gui_command[gui_command_length++]=key;put_char(key);}
   }else if(key=='\n'&&!menu){
    menu=1;gui_menu_open();
   }
   if(!gui_terminal_active&&!gui_netsurf_active){gui_cursor_restore();gui_draw(menu,window);}
  }
  if(serial_console_ready&&(inb(0x3FD)&1)){if(inb(0x3F8)==27)break;}
  pacman_job_drain();
  kernel_lock_wait_interrupt();
 }
 pacman_job_detach();
 gui_terminal_active=0;for(int i=0;i<GUI_WINDOWS;++i)gui_minimized[i]=0;gui_stack_count=0;
 gui_terminal_started=0;gui_command_length=0;gui_terminal_current=-1;
 for(int i=0;i<GUI_TERMINALS;++i){
  gui_terminals[i].open=gui_terminals[i].started=gui_terminals[i].maximized=0;
  terminal_auth_clear(gui_terminals[i].command,sizeof(gui_terminals[i].command));
  gui_terminals[i].command_length=0;
 }
 if(!local_session_active){
  terminal_auth_clear(gui_command,sizeof(gui_command));
  terminal_auth_clear(gui_history,sizeof(gui_history));gui_history_count=gui_history_position=0;
  terminal_auth_clear(gui_editor_text,sizeof(gui_editor_text));
  terminal_auth_clear(gui_browser_url,sizeof(gui_browser_url));
  terminal_auth_clear(gui_browser_response,sizeof(gui_browser_response));
  terminal_auth_clear(gui_browser_text,sizeof(gui_browser_text));
  gui_browser_length=gui_browser_scroll=0;
  gui_browser_status="Digite um endereco HTTP e pressione Enter.";
  gui_editor_length=0;gui_editor_dirty=0;gui_editor_ask_close=0;gui_minimized[4]=0;
 }
 gui_desktop_active=0;clear_screen();print("Desktop encerrado.\n");
}

static void ansi_clear_line(size_t from, size_t to)
{
    if (to >= VGA_WIDTH) to = VGA_WIDTH - 1;
    for (size_t x = from; x <= to; ++x)
        VGA_MEMORY[cursor_y * VGA_WIDTH + x] = (uint16_t)((color << 8) | ' ');
}

static void ansi_update_color(void)
{
    static const uint8_t ansi_to_vga[8] = {0, 4, 2, 6, 1, 5, 3, 7};
    uint8_t fg = sgr_fg, bg = sgr_bg;
    if (sgr_bold && fg < 8) fg |= 8;
    if (sgr_reverse) { uint8_t swap = fg; fg = bg; bg = swap; }
    if (!gui_fb) { /* VGA text attributes order the colors differently */
        fg = (uint8_t)((fg & 8) | ansi_to_vga[fg & 7]);
        bg = (uint8_t)((bg & 8) | ansi_to_vga[bg & 7]);
    }
    color = (uint8_t)(((bg & 15) << 4) | (fg & 15));
}

static uint8_t ansi_color_from_256(unsigned int value)
{
    if (value < 16) return (uint8_t)value;
    if (value >= 232) return value < 238 ? 0 : value < 250 ? 8 : 15;
    value -= 16;
    unsigned int r = value / 36, g = value / 6 % 6, b = value % 6;
    uint8_t index = (uint8_t)((r >= 3 ? 1 : 0) | (g >= 3 ? 2 : 0) | (b >= 3 ? 4 : 0));
    return (uint8_t)(index | ((r >= 4 || g >= 4 || b >= 4) ? 8 : 0));
}

static void ansi_reset_attributes(void)
{
    sgr_fg = 15; sgr_bg = 0; sgr_bold = 0; sgr_reverse = 0;
    color = VGA_COLOR;
}

static void ansi_apply_sgr(void)
{
    size_t count = (size_t)ansi_param_index + 1;
    for (size_t i = 0; i < count; ++i) {
        unsigned int p = ansi_params[i];
        if (p == 0) { sgr_fg = 15; sgr_bg = 0; sgr_bold = 0; sgr_reverse = 0; }
        else if (p == 1) sgr_bold = 1;
        else if (p == 22) sgr_bold = 0;
        else if (p == 7) sgr_reverse = 1;
        else if (p == 27) sgr_reverse = 0;
        else if (p >= 30 && p <= 37) sgr_fg = (uint8_t)(p - 30);
        else if (p == 39) sgr_fg = 15;
        else if (p >= 40 && p <= 47) sgr_bg = (uint8_t)(p - 40);
        else if (p == 49) sgr_bg = 0;
        else if (p >= 90 && p <= 97) sgr_fg = (uint8_t)(p - 90 + 8);
        else if (p >= 100 && p <= 107) sgr_bg = (uint8_t)(p - 100 + 8);
        else if ((p == 38 || p == 48) && i + 2 < count && ansi_params[i + 1] == 5) {
            uint8_t value = ansi_color_from_256(ansi_params[i + 2]);
            if (p == 38) sgr_fg = value; else sgr_bg = value;
            i += 2;
        }
    }
    ansi_update_color();
}

/* Answers a program queries with (cursor position, status) wait here and
 * are read before the keyboard, as a terminal would send them back. */
static char console_reply[24];
static size_t console_reply_offset, console_reply_length;

static void console_reply_number(unsigned int value)
{
    char digits[10];
    size_t count = 0;
    do { digits[count++] = (char)('0' + value % 10u); value /= 10u; } while (value && count < sizeof(digits));
    while (count && console_reply_length < sizeof(console_reply)) console_reply[console_reply_length++] = digits[--count];
}

/* CSI n: "ESC[6n" asks where the cursor is (reline in irb depends on it),
 * "ESC[5n" whether the terminal is fine. */
static void console_device_status(unsigned int request)
{
    if (!linux_process_active || maios_background_ssh_context()) return;
    if (console_reply_offset >= console_reply_length) console_reply_offset = console_reply_length = 0;
    if (console_reply_length + 12 > sizeof(console_reply)) return;
    console_reply[console_reply_length++] = 0x1b;
    console_reply[console_reply_length++] = '[';
    if (request == 5) {
        console_reply[console_reply_length++] = '0';
        console_reply[console_reply_length++] = 'n';
        return;
    }
    console_reply_number((unsigned int)cursor_y + 1u);
    console_reply[console_reply_length++] = ';';
    console_reply_number((unsigned int)cursor_x + 1u);
    console_reply[console_reply_length++] = 'R';
}

static void ansi_finish_csi(char final)
{
    unsigned int first = ansi_params[0] ? ansi_params[0] : 1;
    switch (final) {
    case 'A': cursor_y = first > cursor_y ? 0 : cursor_y - first; break;
    case 'B': cursor_y += first; if (cursor_y >= VGA_HEIGHT) cursor_y = VGA_HEIGHT - 1; break;
    case 'C': cursor_x += first; if (cursor_x >= VGA_WIDTH) cursor_x = VGA_WIDTH - 1; break;
    case 'D': cursor_x = first > cursor_x ? 0 : cursor_x - first; break;
    case 'H': case 'f':
        cursor_y = ansi_params[0] ? ansi_params[0] - 1 : 0;
        cursor_x = ansi_params[1] ? ansi_params[1] - 1 : 0;
        if (cursor_y >= VGA_HEIGHT) cursor_y = VGA_HEIGHT - 1;
        if (cursor_x >= VGA_WIDTH) cursor_x = VGA_WIDTH - 1;
        break;
    case 'G': case '`':
        cursor_x = first > VGA_WIDTH ? VGA_WIDTH - 1 : first - 1;
        break;
    case 'd':
        cursor_y = first > VGA_HEIGHT ? VGA_HEIGHT - 1 : first - 1;
        break;
    case 'a': cursor_x += first; if (cursor_x >= VGA_WIDTH) cursor_x = VGA_WIDTH - 1; break;
    case 'e': cursor_y += first; if (cursor_y >= VGA_HEIGHT) cursor_y = VGA_HEIGHT - 1; break;
    case 'E':
        cursor_x = 0; cursor_y += first;
        if (cursor_y >= VGA_HEIGHT) cursor_y = VGA_HEIGHT - 1;
        break;
    case 'F':
        cursor_x = 0; cursor_y = first > cursor_y ? 0 : cursor_y - first;
        break;
    case '@': {
        size_t count = first;
        if (count > VGA_WIDTH - cursor_x) count = VGA_WIDTH - cursor_x;
        for (size_t x = VGA_WIDTH; x-- > cursor_x + count;)
            VGA_MEMORY[cursor_y * VGA_WIDTH + x] = VGA_MEMORY[cursor_y * VGA_WIDTH + x - count];
        for (size_t x = cursor_x; x < cursor_x + count; ++x)
            VGA_MEMORY[cursor_y * VGA_WIDTH + x] = (uint16_t)((color << 8) | ' ');
        break;
    }
    case 'P': {
        size_t count = first;
        if (count > VGA_WIDTH - cursor_x) count = VGA_WIDTH - cursor_x;
        for (size_t x = cursor_x; x + count < VGA_WIDTH; ++x)
            VGA_MEMORY[cursor_y * VGA_WIDTH + x] = VGA_MEMORY[cursor_y * VGA_WIDTH + x + count];
        for (size_t x = VGA_WIDTH - count; x < VGA_WIDTH; ++x)
            VGA_MEMORY[cursor_y * VGA_WIDTH + x] = (uint16_t)((color << 8) | ' ');
        break;
    }
    case 'X': {
        size_t end = cursor_x + first;
        if (end > VGA_WIDTH) end = VGA_WIDTH;
        ansi_clear_line(cursor_x, end - 1);
        break;
    }
    case 'J':
        if (ansi_params[0] == 2 || ansi_params[0] == 3) {
            for (size_t i = 0; i < VGA_WIDTH * VGA_HEIGHT; ++i)
                VGA_MEMORY[i] = (uint16_t)((color << 8) | ' ');
        }
        else if (ansi_params[0] == 0) {
            ansi_clear_line(cursor_x, VGA_WIDTH - 1);
            for (size_t y = cursor_y + 1; y < VGA_HEIGHT; ++y)
                for (size_t x = 0; x < VGA_WIDTH; ++x)
                    VGA_MEMORY[y * VGA_WIDTH + x] = (uint16_t)((color << 8) | ' ');
        } else if (ansi_params[0] == 1) {
            for (size_t y = 0; y < cursor_y; ++y)
                for (size_t x = 0; x < VGA_WIDTH; ++x)
                    VGA_MEMORY[y * VGA_WIDTH + x] = (uint16_t)((color << 8) | ' ');
            ansi_clear_line(0, cursor_x);
        }
        break;
    case 'K':
        if (ansi_params[0] == 0) ansi_clear_line(cursor_x, VGA_WIDTH - 1);
        else if (ansi_params[0] == 1) ansi_clear_line(0, cursor_x);
        else if (ansi_params[0] == 2) ansi_clear_line(0, VGA_WIDTH - 1);
        break;
    case 'r':
        ansi_scroll_top = ansi_params[0] ? ansi_params[0] - 1 : 0;
        ansi_scroll_bottom = ansi_params[1] ? (size_t)ansi_params[1] - 1 : VGA_HEIGHT - 1;
        if (ansi_scroll_top >= VGA_HEIGHT || ansi_scroll_bottom >= VGA_HEIGHT ||
            ansi_scroll_top >= ansi_scroll_bottom) {
            ansi_scroll_top = 0;
            ansi_scroll_bottom = VGA_HEIGHT - 1;
        }
        cursor_x = 0; cursor_y = ansi_scroll_top;
        break;
    case 'S': scroll_region_up(ansi_scroll_top, ansi_scroll_bottom, first); break;
    case 'T': scroll_region_down(ansi_scroll_top, ansi_scroll_bottom, first); break;
    case 'L': scroll_region_down(cursor_y, ansi_scroll_bottom, first); break;
    case 'M': scroll_region_up(cursor_y, ansi_scroll_bottom, first); break;
    case 's': saved_cursor_x = (uint16_t)cursor_x; saved_cursor_y = (uint16_t)cursor_y; break;
    case 'u': cursor_x = saved_cursor_x; cursor_y = saved_cursor_y; break;
    case 'h': case 'l':
        if (ansi_private && ansi_params[0] == 1)
            linux_application_cursor_keys = final == 'h';
        if (ansi_private && ansi_params[0] == 25) ansi_cursor_visible = final == 'h';
        if (ansi_private && (ansi_params[0] == 47 || ansi_params[0] == 1047 ||
                             ansi_params[0] == 1049)) {
            if (final == 'h' && !linux_alt_screen_active) {
                for (size_t i = 0; i < VGA_WIDTH * VGA_HEIGHT; ++i)
                    linux_primary_screen[i] = VGA_MEMORY[i];
                linux_primary_cursor_x = cursor_x;
                linux_primary_cursor_y = cursor_y;
                linux_primary_cursor_visible = ansi_cursor_visible;
                linux_primary_scroll_top = ansi_scroll_top;
                linux_primary_scroll_bottom = ansi_scroll_bottom;
                linux_alt_screen_active = 1;
                ansi_scroll_top = 0;
                ansi_scroll_bottom = VGA_HEIGHT - 1;
                clear_screen();
            } else if (final == 'l' && linux_alt_screen_active) {
                for (size_t i = 0; i < VGA_WIDTH * VGA_HEIGHT; ++i)
                    VGA_MEMORY[i] = linux_primary_screen[i];
                cursor_x = linux_primary_cursor_x;
                cursor_y = linux_primary_cursor_y;
                ansi_cursor_visible = linux_primary_cursor_visible;
                ansi_scroll_top = linux_primary_scroll_top;
                ansi_scroll_bottom = linux_primary_scroll_bottom;
                linux_alt_screen_active = 0;
            }
        }
        break;
    case 'm': ansi_apply_sgr(); break;
    case 'n':
        if (!ansi_private && (ansi_params[0] == 5 || ansi_params[0] == 6)) console_device_status(ansi_params[0]);
        break;
    default: break;
    }
    update_hardware_cursor();
}

/* Closest glyph in the Latin-1 terminal font for a Unicode code point. */
static char linux_console_glyph(uint32_t code)
{
    if (code >= 0xA0 && code <= 0xFF) return (char)code;
    if (code == 0x2018 || code == 0x2019 || code == 0x201A) return '\'';
    if (code == 0x201C || code == 0x201D || code == 0x201E) return '"';
    if (code >= 0x2010 && code <= 0x2015) return '-';
    if (code == 0x2022 || code == 0x00B7 || code == 0x2219) return '*';
    if (code == 0x2026) return '.';
    if (code == 0x2192 || code == 0x25B6 || code == 0x276F) return '>';
    if (code == 0x2190 || code == 0x25C0) return '<';
    if (code >= 0x2500 && code <= 0x257F) { /* box drawing */
        static const char lines[] = "--||--||--||++++++++++++++++++++++++++++++++++++++++++++++++++++";
        if (code < 0x2500 + sizeof(lines) - 1) return lines[code - 0x2500];
        if (code >= 0x2550 && code <= 0x2551) return code == 0x2550 ? '=' : '|';
        return '+';
    }
    if (code >= 0x2580 && code <= 0x259F) return '#'; /* blocks */
    return '?';
}

/* Linux programs write UTF-8; decode it before it reaches the cell grid. */
static uint32_t linux_utf8_value;
static uint8_t linux_utf8_need;

static void linux_console_put_utf8(unsigned char c)
{
    if (c >= 0x80 && c < 0xC0 && linux_utf8_need) {
        linux_utf8_value = (linux_utf8_value << 6) | (c & 0x3Fu);
        if (--linux_utf8_need == 0) put_char(linux_console_glyph(linux_utf8_value));
        return;
    }
    if (linux_utf8_need) { linux_utf8_need = 0; put_char('?'); }
    if (c < 0x20 || c == 0x7f) {
        /* C0 controls move the cursor or do nothing; they never take a cell.
         * ncurses sends SI/SO (character sets) after every attribute change. */
        if (c == '\n' || c == '\r' || c == '\b') put_char((char)c);
        else if (c == 0x0b || c == 0x0c) put_char('\n');
        else if (c == '\t') {
            linux_wrap_pending = 0;
            cursor_x = (cursor_x + 8u) & ~(size_t)7;
            if (cursor_x >= VGA_WIDTH) cursor_x = VGA_WIDTH - 1;
            update_hardware_cursor();
        }
        return;
    }
    if (c < 0x80) put_char((char)c);
    else if (c >= 0xC2 && c < 0xE0) { linux_utf8_value = c & 0x1Fu; linux_utf8_need = 1; }
    else if (c >= 0xE0 && c < 0xF0) { linux_utf8_value = c & 0x0Fu; linux_utf8_need = 2; }
    else if (c >= 0xF0 && c < 0xF5) { linux_utf8_value = c & 0x07u; linux_utf8_need = 3; }
    else put_char('?');
}

static void linux_console_emit(char c)
{
    if (ansi_state == 3) { /* consume a character-set designation after ESC ( / ) */
        ansi_state = 0;
        return;
    }
    if (ansi_state == 4) { /* consume OSC/DCS/APC/PM strings until BEL or ST */
        if (c == 0x07) { ansi_state = 0; ansi_string_escape = 0; }
        else if (ansi_string_escape && c == '\\') {
            ansi_state = 0; ansi_string_escape = 0;
        } else ansi_string_escape = c == 0x1b;
        return;
    }
    if (ansi_state == 1) {
        ansi_state = 0;
        if (c == '[') {
            ansi_state = 2;
            ansi_private = 0; ansi_param_count = 1; ansi_param_index = 0;
            for (size_t i = 0; i < 4; ++i) ansi_params[i] = 0;
        } else if (c == '(' || c == ')' || c == '*' || c == '+' || c == '#') {
            ansi_state = 3;
        } else if (c == ']' || c == 'P' || c == '^' || c == '_') {
            ansi_state = 4;
            ansi_string_escape = 0;
        } else if (c == '7') {
            saved_cursor_x = (uint16_t)cursor_x;
            saved_cursor_y = (uint16_t)cursor_y;
        } else if (c == '8') {
            cursor_x = saved_cursor_x < VGA_WIDTH ? saved_cursor_x : VGA_WIDTH - 1;
            cursor_y = saved_cursor_y < VGA_HEIGHT ? saved_cursor_y : VGA_HEIGHT - 1;
            update_hardware_cursor();
        } else if (c == 'D') {
            if (cursor_y == ansi_scroll_bottom) scroll_region_up(ansi_scroll_top, ansi_scroll_bottom, 1);
            else if (cursor_y + 1 < VGA_HEIGHT) ++cursor_y;
            update_hardware_cursor();
        } else if (c == 'M') {
            if (cursor_y == ansi_scroll_top) scroll_region_down(ansi_scroll_top, ansi_scroll_bottom, 1);
            else if (cursor_y) --cursor_y;
            update_hardware_cursor();
        } else if (c == 'E') {
            cursor_x = 0;
            if (cursor_y == ansi_scroll_bottom) scroll_region_up(ansi_scroll_top, ansi_scroll_bottom, 1);
            else if (cursor_y + 1 < VGA_HEIGHT) ++cursor_y;
            update_hardware_cursor();
        }
        return;
    }
    if (ansi_state == 2) {
        if (c == '?' && ansi_param_index == 0 && ansi_params[0] == 0) {
            ansi_private = 1; return;
        }
        if (c >= '0' && c <= '9') {
            unsigned value = ansi_params[ansi_param_index] * 10u + (unsigned)(c - '0');
            ansi_params[ansi_param_index] = value > 9999 ? 9999 : (uint16_t)value;
            return;
        }
        if (c == ';' || c == ':') {
            if (ansi_param_index < 3) ++ansi_param_index;
            return;
        }
        if ((unsigned char)c >= 0x20 && (unsigned char)c <= 0x2f) return;
        ansi_finish_csi(c);
        ansi_state = 0;
        return;
    }
    if (c == 0x1b) { ansi_state = 1; linux_wrap_pending = 0; }
    else linux_console_put_utf8((unsigned char)c);
}

int maios_python_read_char(void)
{
    if (background_python_state == 1) return 4;
    return read_key();
}

void maios_python_write_char(char value)
{
    if (background_python_state == 1) {
        if (background_python_kind == 1 && django_perf_running) {
            django_perf_output[django_perf_output_next] = value;
            django_perf_output_next = (django_perf_output_next + 1) % sizeof(django_perf_output);
            if (django_perf_output_size < sizeof(django_perf_output)) ++django_perf_output_size;
        }
        return;
    }
    put_char(value);
}

void maios_python_move_cursor_back(unsigned int count)
{
    while(count--){
        if(cursor_x)cursor_x--;
        else if(cursor_y){cursor_y--;cursor_x=VGA_WIDTH-1;}
    }
}

void maios_python_erase_line_from_cursor(unsigned int count)
{
    size_t x=cursor_x,y=cursor_y;
    while(count--&&y<VGA_HEIGHT){
        VGA_MEMORY[y*VGA_WIDTH+x]=(uint16_t)((color<<8)|' ');
        if(++x==VGA_WIDTH){x=0;y++;}
    }
}

static void print(const char *text)
{
    if (pacman_job_current()) {
        while (*text) pacman_job_put(*text++);
        return;
    }
    ++term_defer_flush;
    while (*text)
        put_char(*text++);
    --term_defer_flush;
    gui_terminal_flush(0);
}

static int streq(const char *left, const char *right)
{
    while (*left && *left == *right) {
        ++left;
        ++right;
    }
    return *left == *right;
}

static int starts_with(const char *text, const char *prefix)
{
    while (*prefix && *text == *prefix) {
        ++text;
        ++prefix;
    }
    return *prefix == '\0';
}

/* Completa apenas o primeiro token, que identifica o comando do terminal. */
static size_t autocomplete_command(char *input, size_t length)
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

static size_t autocomplete_argument(char *input, size_t length)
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

static int create_directory(const char *name)
{
    if (!valid_file_name(name)) return 0;
    ext4_entry_t entries[32];
    int count = ext4_list(entries, 32);
    for (int i = 0; i < count && i < 32; ++i)
        if (entries[i].directory && streq(entries[i].name, name)) return -1;
    return ext4_mkdir(name) ? 1 : -3;
}

static void list_files(void)
{
    ext4_entry_t entries[32];
    int count = ext4_list(entries, 32);
    if (count < 0) { print("Erro ao ler diretorio ext4.\n"); return; }
    if (count == 0) print("Diretorio vazio.\n");
    for (int i = 0; i < count && i < 32; ++i) {
        print(entries[i].name);
        if (entries[i].directory) put_char('/');
        put_char('\n');
    }
}

static void show_file(const char *name)
{
    uint32_t size;
    uint8_t data[1024];
    if (!ext4_read_start(name, &size)) { print("Arquivo nao encontrado ou nao suportado.\n"); return; }
    for (uint32_t block = 0; block < (size + 1023) / 1024; ++block) {
        if (!ext4_read_block(block, data)) { print("Erro ao ler bloco do arquivo.\n"); break; }
        uint32_t count = size - block * 1024;
        if (count > 1024) count = 1024;
        for (uint32_t i = 0; i < count; ++i) put_char((char)data[i]);
    }
    ext4_read_end();
    put_char('\n');
}

/* Set by vi: the program gets its own screen, and the shell screen comes
 * back when it exits (maios_linux_console_reset leaves the alternate screen). */
static uint8_t run_linux_full_screen, linux_full_screen_pending, run_linux_quiet;

static void run_linux_file(char *command_arguments, const char *missing_message)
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
    enum { MAX_ELF_SIZE = 64u * 1024u * 1024u };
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
    const char *name = arguments[0];
    uint32_t size = 0;
    uint64_t checkpoint = memory_checkpoint();
    if (!ext4_read_start(name, &size)) {
        print(missing_message);
        return;
    }
    if (!size || size > MAX_ELF_SIZE) {
        ext4_read_end();
        print("ELF vazio ou maior que o limite de 64 MiB.\n");
        return;
    }
    uint64_t pages = (size + 4095u) / 4096u;
    uint64_t first_page = 0;
    for (uint64_t i = 0; i < pages; ++i) {
        uint64_t page = memory_alloc_page();
        if (!page || (i && page != first_page + i * 4096u)) {
            ext4_read_end();
            memory_reset_user(checkpoint);
            print("Memoria insuficiente para carregar o executavel.\n");
            return;
        }
        if (!i) first_page = page;
    }

    uint8_t block[1024];
    uint32_t offset = 0;
    int read_ok = 1;
    for (uint32_t i = 0; offset < size; ++i) {
        if (!ext4_read_block(i, block)) { read_ok = 0; break; }
        uint32_t count = size - offset;
        if (count > sizeof(block)) count = sizeof(block);
        uint8_t *destination = (uint8_t *)(uintptr_t)(first_page + offset);
        for (uint32_t j = 0; j < count; ++j) destination[j] = block[j];
        offset += count;
    }
    ext4_read_end();
    if (!read_ok) {
        memory_reset_user(checkpoint);
        print("Erro ao ler executavel do ext4.\n");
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

static int run_from_path(const char *command)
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

/* Antes de parar a máquina. Fica com o fs lock: nenhuma outra tarefa escreve
 * depois do sync. Se a máquina não parar, quem chamou o solta. */
static int sync_and_hold_disk(void)
{
    fs_lock_enter();
    int ok = linux_fs_sync();
    if (!ok) print("Aviso: falha ao gravar no disco; dados recentes podem ter se perdido.\n");
    return ok;
}

static void reboot(void)
{
    (void)sync_and_hold_disk();
    __asm__ volatile ("cli");
    while (inb(0x64) & 0x02) { }
    outb(0x64, 0xFE);
    for (;;) __asm__ volatile ("hlt");
}

static char *next_argument(char **cursor)
{
    while(**cursor==' ')++*cursor;
    if(!**cursor)return 0;
    char *argument=*cursor;
    while(**cursor&&**cursor!=' ')++*cursor;
    if(**cursor){**cursor='\0';++*cursor;}
    return argument;
}

static int parse_https_target(char *target,char *separate_path,char host[256],const char **path)
{
    if(!target||!*target)return 0;
    if(starts_with(target,"https://"))target+=8;
    char *embedded_path=target;
    while(*embedded_path&&*embedded_path!='/')embedded_path++;
    uint16_t length=(uint16_t)(embedded_path-target);
    if(!length||length>253)return 0;
    for(uint16_t i=0;i<length;i++)host[i]=target[i];
    host[length]='\0';
    *path=separate_path&&*separate_path?separate_path:(*embedded_path?embedded_path:"/");
    return 1;
}

typedef struct {uint32_t total;uint16_t shown;} https_display_t;
static int https_display_sink(const uint8_t *data,uint16_t length,void *context)
{
    https_display_t *display=context;
    for(uint16_t i=0;i<length;i++){
        uint8_t ch=data[i];
        if(display->shown<2048){
            if(ch=='\r'){}
            else if(ch=='\n'){put_char('\n');display->shown++;}
            else if(ch=='\t'){put_char(' ');display->shown++;}
            else if(ch>=0x20&&ch<0x7F){put_char((char)ch);display->shown++;}
        }
    }
    display->total+=length;
    return 1;
}

typedef struct {
    uint8_t block[1024];
    uint16_t used;
    uint32_t block_index;
    uint32_t total;
    uint8_t failed;
} https_file_writer_t;

static int https_file_sink(const uint8_t *data,uint16_t length,void *context)
{
    https_file_writer_t *writer=context;
    if(writer->total>0x7FFFFFFFu-length){writer->failed=1;return 0;}
    for(uint16_t i=0;i<length;i++){
        writer->block[writer->used++]=data[i];
        if(writer->used==sizeof(writer->block)){
            if(!ext4_write_block(writer->block_index,writer->block,sizeof(writer->block))){writer->failed=1;return 0;}
            writer->block_index++;writer->used=0;
        }
    }
    writer->total+=length;return 1;
}

static uint32_t https_file_finish(https_file_writer_t *writer)
{
    uint32_t size=writer->block_index*1024u;
    if(writer->used&&!writer->failed){
        if(ext4_write_block(writer->block_index,writer->block,writer->used))size+=writer->used;
        else writer->failed=1;
    }
    if(!writer->failed)size=writer->total;
    (void)ext4_write_finish(size);
    return size;
}

typedef struct {
    uint8_t prefix[4];
    uint8_t prefix_length;
    uint16_t packet_left;
    char line[512];
    uint16_t line_length;
    char requested[128];
    char oid[65];
    char default_ref[128];
    uint8_t oid_length;
    uint8_t found;
    uint8_t malformed;
    uint8_t saw_flush;
    uint8_t side_band_64k;
    uint8_t list_refs;
} git_refs_state_t;

static int git_hex_value(uint8_t c)
{
    if(c>='0'&&c<='9')return c-'0';
    if(c>='a'&&c<='f')return c-'a'+10;
    if(c>='A'&&c<='F')return c-'A'+10;
    return -1;
}

static int git_parse_packet_length(const uint8_t prefix[4])
{
    int value=0;
    for(uint8_t i=0;i<4;i++){int digit=git_hex_value(prefix[i]);if(digit<0)return -1;value=(value<<4)|digit;}
    return value;
}

static void git_print_oid(const char *oid,uint8_t length)
{
    for(uint8_t i=0;i<length;i++)put_char(oid[i]);
}

static int git_oid_valid(const char *text,uint8_t length)
{
    if(length!=40&&length!=64)return 0;
    for(uint8_t i=0;i<length;i++)if(git_hex_value((uint8_t)text[i])<0)return 0;
    return 1;
}

static int git_has_capability(const char *text,uint16_t length,const char *capability)
{
    uint16_t cap_length=0;while(capability[cap_length])cap_length++;
    for(uint16_t i=0;i+cap_length<=length;i++){
        if(i&&text[i-1]!=' ')continue;
        uint16_t j=0;while(j<cap_length&&text[i+j]==capability[j])j++;
        if(j==cap_length&&(i+j==length||text[i+j]==' '))return 1;
    }
    return 0;
}

static int git_ref_matches(const char *requested,const char *name)
{
    if(!requested[0])return 0;
    uint16_t i=0;while(requested[i]&&name[i]&&requested[i]==name[i])i++;
    if(!requested[i]&&!name[i])return 1;
    if(!requested[i]&&(!name[i]||(name[0]=='r'&&name[1]=='e'&&name[2]=='f'&&name[3]=='s'&&name[4]=='/'))){
        const char *short_name=name;
        if(starts_with(short_name,"refs/heads/"))short_name+=11;
        else if(starts_with(short_name,"refs/tags/"))short_name+=10;
        i=0;while(requested[i]&&short_name[i]&&requested[i]==short_name[i])i++;
        if(!requested[i]&&!short_name[i])return 1;
    }
    return 0;
}

static void git_process_ref_line(git_refs_state_t *state)
{
    state->line[state->line_length]=0;
    char *line=state->line;
    while(*line=='\n'||*line=='\r')line++;
    if(starts_with(line,"# service=")||!line[0]){state->line_length=0;return;}
    uint8_t oid_length=0;while(line[oid_length]&&line[oid_length]!=' '&&oid_length<65)oid_length++;
    if(!line[oid_length]||line[oid_length]!=' '||!git_oid_valid(line,oid_length)){state->line_length=0;return;}
    char *name=line+oid_length+1;uint16_t name_length=0;
    while(name[name_length]&&name[name_length]!='\n'&&name[name_length]!='\r'&&name[name_length]!='\0')name_length++;
    uint16_t caps_offset=(uint16_t)(oid_length+1+name_length);
    if(caps_offset<state->line_length&&line[caps_offset]=='\0'&&
       caps_offset+1<state->line_length){
        const char *caps=line+caps_offset+1;uint16_t caps_length=(uint16_t)(state->line_length-caps_offset-1);
        if(git_has_capability(caps,caps_length,"side-band-64k"))state->side_band_64k=1;
        static const char symref[]="symref=HEAD:";
        for(uint16_t i=0;i+sizeof(symref)-1<=caps_length;i++){
            if(i&&caps[i-1]!=' ')continue;
            uint8_t match=1;for(uint8_t j=0;j<sizeof(symref)-1;j++)if(caps[i+j]!=symref[j])match=0;
            if(!match)continue;
            uint16_t begin=(uint16_t)(i+sizeof(symref)-1),end=begin;
            while(end<caps_length&&caps[end]!=' '&&caps[end]!='\0')end++;
            if(end>begin&&end-begin<sizeof(state->default_ref)){
                uint16_t n=0;while(begin+n<end){state->default_ref[n]=caps[begin+n];n++;}state->default_ref[n]=0;
            }
            break;
        }
    }
    name[name_length]=0;
    if(!name_length||starts_with(name,"^{}")){state->line_length=0;return;}
    if(!state->default_ref[0]&&starts_with(name,"refs/heads/")){
        uint16_t n=0;while(name[n]&&n+1<sizeof(state->default_ref)){state->default_ref[n]=name[n];n++;}
        state->default_ref[n]=0;
    }
    if(state->list_refs){git_print_oid(line,oid_length);put_char(' ');print(name);put_char('\n');}
    if(!state->found&&git_ref_matches(state->requested,name)){
        for(uint8_t i=0;i<oid_length;i++)state->oid[i]=line[i];
        state->oid[oid_length]=0;state->oid_length=oid_length;state->found=1;
    }
    state->line_length=0;
}

static int git_refs_sink(const uint8_t *data,uint16_t length,void *context)
{
    git_refs_state_t *state=context;
    for(uint16_t i=0;i<length;i++){
        if(state->packet_left){
            uint8_t c=data[i];state->packet_left--;
            if(c=='\n')git_process_ref_line(state);
            else if((uint32_t)state->line_length+1u<sizeof(state->line))state->line[state->line_length++]=(char)c;
            else state->malformed=1;
            if(state->packet_left==0&&state->line_length)git_process_ref_line(state);
            continue;
        }
        state->prefix[state->prefix_length++]=data[i];
        if(state->prefix_length==4){
            int packet_length=git_parse_packet_length(state->prefix);state->prefix_length=0;
            if(packet_length<0){state->malformed=1;return 0;}
            if(packet_length==0){state->saw_flush=1;state->line_length=0;continue;}
            if(packet_length==1||packet_length==2)continue;
            if(packet_length<4){state->malformed=1;return 0;}
            state->packet_left=(uint16_t)(packet_length-4);state->line_length=0;
        }
    }
    return !state->malformed;
}

static int git_endpoint(char *buffer,uint16_t capacity,const char *repository,const char *suffix)
{
    uint16_t used=0;
    if(!repository||repository[0]!='/')return 0;
    while(*repository){if(used+1>=capacity)return 0;buffer[used++]=*repository++;}
    while(used>1&&buffer[used-1]=='/')used--;
    while(*suffix){if(used+1>=capacity)return 0;buffer[used++]=*suffix++;}
    buffer[used]=0;return 1;
}

static int git_discover_refs(const char *host,const char *repository,const char *requested,
                             uint8_t list_refs,char oid[65],uint8_t *oid_length,uint8_t *side_band_64k,
                             char *default_ref,uint16_t default_ref_capacity)
{
    char endpoint[512];git_refs_state_t state={0};
    if(!git_endpoint(endpoint,sizeof(endpoint),repository,"/info/refs?service=git-upload-pack"))return 0;
    state.list_refs=list_refs;
    if(requested){uint16_t i=0;while(requested[i]&&i<sizeof(state.requested)-1){state.requested[i]=requested[i];i++;}if(requested[i])return 0;state.requested[i]=0;}
    uint32_t response_length=0;uint16_t status=0;
    int ok=net_https_request(host,endpoint,"GET","Accept: application/x-git-upload-pack-advertisement\r\n",
                             0,0,git_refs_sink,&state,&response_length,&status);
    if(!ok){
        print_https_failure();return 0;
    }
    if(status!=200){print("Servidor respondeu HTTP ");print_u32(status);print(" ao consultar info/refs.\n");return 0;}
    if(state.malformed){print("Resposta Git info/refs contem pkt-line invalido.\n");return 0;}
    if(!state.saw_flush){print("Resposta Git info/refs terminou sem o pacote flush.\n");return 0;}
    if(state.found){for(uint8_t i=0;i<=state.oid_length;i++)oid[i]=state.oid[i];*oid_length=state.oid_length;}
    if(side_band_64k)*side_band_64k=state.side_band_64k;
    if(default_ref&&default_ref_capacity){uint16_t i=0;while(state.default_ref[i]&&i+1<default_ref_capacity){default_ref[i]=state.default_ref[i];i++;}default_ref[i]=0;}
    if(requested&&!state.found){print("A referencia pedida nao foi anunciada pelo servidor.\n");return 0;}
    return !requested||state.found;
}

typedef struct {
    uint8_t prefix[4];
    uint8_t prefix_length;
    uint16_t packet_left;
    uint16_t packet_position;
    uint8_t channel;
    uint8_t malformed;
    uint8_t saw_flush;
    uint8_t pack_magic[4];
    uint8_t pack_magic_length;
    uint8_t output[512];
    uint16_t output_length;
    https_file_writer_t *writer;
} git_pack_state_t;

static int git_pack_flush_output(git_pack_state_t *state)
{
    if(!state->output_length)return 1;
    if(!https_file_sink(state->output,state->output_length,state->writer))return 0;
    state->output_length=0;return 1;
}

static int git_pack_data(git_pack_state_t *state,uint8_t value)
{
    if(state->pack_magic_length<4)state->pack_magic[state->pack_magic_length++]=value;
    state->output[state->output_length++]=value;
    if(state->output_length==sizeof(state->output))return git_pack_flush_output(state);
    return 1;
}

static int git_pack_sink(const uint8_t *data,uint16_t length,void *context)
{
    git_pack_state_t *state=context;
    for(uint16_t i=0;i<length;i++){
        uint8_t value=data[i];
        if(state->packet_left){
            if(state->packet_position==0)state->channel=value;
            else if(state->channel==1){if(!git_pack_data(state,value))return 0;}
            else if(state->channel==3){state->malformed=1;return 0;}
            state->packet_position++;state->packet_left--;
            if(state->packet_left==0)state->packet_position=0;
            continue;
        }
        state->prefix[state->prefix_length++]=value;
        if(state->prefix_length==4){
            int packet_length=git_parse_packet_length(state->prefix);state->prefix_length=0;
            if(packet_length<0){state->malformed=1;return 0;}
            if(packet_length==0){state->saw_flush=1;continue;}
            if(packet_length==1||packet_length==2)continue;
            if(packet_length<4){state->malformed=1;return 0;}
            state->packet_left=(uint16_t)(packet_length-4);state->packet_position=0;
        }
    }
    return !state->malformed;
}

static void git_put_hex4(uint8_t *output,uint16_t value)
{
    static const char digits[]="0123456789abcdef";
    output[0]=digits[(value>>12)&15];output[1]=digits[(value>>8)&15];
    output[2]=digits[(value>>4)&15];output[3]=digits[value&15];
}

static int git_fetch_pack(const char *host,const char *repository,const char *requested,const char *filename)
{
    char oid[65],endpoint[512];uint8_t oid_length=0;uint8_t request[160];uint16_t line_length;
    uint32_t response_length=0;uint16_t status=0;
    uint8_t side_band_64k=0;
    if(!git_discover_refs(host,repository,requested,0,oid,&oid_length,&side_band_64k,0,0)||!side_band_64k)return 0;
    if(oid_length!=40)return 0;
    if(!git_endpoint(endpoint,sizeof(endpoint),repository,"/git-upload-pack"))return 0;
    static const char command_prefix[]="want ",command_suffix[]=" side-band-64k\n";
    line_length=(uint16_t)(sizeof(command_prefix)-1+oid_length+sizeof(command_suffix)-1);
    git_put_hex4(request,(uint16_t)(line_length+4));
    uint16_t p=4;
    for(uint8_t i=0;i<sizeof(command_prefix)-1;i++)request[p++]=command_prefix[i];
    for(uint8_t i=0;i<oid_length;i++)request[p++]=(uint8_t)oid[i];
    for(uint8_t i=0;i<sizeof(command_suffix)-1;i++)request[p++]=command_suffix[i];
    request[p++]='0';request[p++]='0';request[p++]='0';request[p++]='0';
    request[p++]='0';request[p++]='0';request[p++]='0';request[p++]='9';
    request[p++]='d';request[p++]='o';request[p++]='n';request[p++]='e';request[p++]='\n';
    if(!ext4_write_begin(filename))return 0;
    https_file_writer_t writer={0};git_pack_state_t pack={0};pack.writer=&writer;
    int ok=net_https_request(host,endpoint,"POST",
        "Content-Type: application/x-git-upload-pack-request\r\nAccept: application/x-git-upload-pack-result\r\n",
        request,p,git_pack_sink,&pack,&response_length,&status);
    if(!git_pack_flush_output(&pack))pack.malformed=1;
    uint32_t saved=https_file_finish(&writer);
    int received=ok&&status==200&&!pack.malformed&&!writer.failed&&pack.saw_flush&&
           !pack.packet_left&&!pack.prefix_length&&pack.pack_magic_length==4&&
           pack.pack_magic[0]=='P'&&pack.pack_magic[1]=='A'&&pack.pack_magic[2]=='C'&&pack.pack_magic[3]=='K'&&saved>0;
    if(!received)return 0;
    oid[40]=0;
    return git_install_pack(filename,oid,requested);
}

static int git_clone_repo(const char *host,const char *repository,const char *directory)
{
    char oid[65],default_ref[128];uint8_t oid_length=0;
    if(!git_discover_refs(host,repository,0,0,oid,&oid_length,0,default_ref,sizeof(default_ref))){
        print("Nao foi possivel consultar as refs remotas. Verifique host, caminho e HTTPS.\n");return 0;
    }
    if(!default_ref[0]){
        static const char fallback[]="refs/heads/main";
        uint8_t i=0;while(fallback[i]){default_ref[i]=fallback[i];i++;}default_ref[i]=0;
    }
    print("Branch selecionada: ");print(default_ref);put_char('\n');
    int created=create_directory(directory);
    if(created!=1){
        if(created!=-1||!ext4_chdir(directory)){
            print("Nao foi possivel criar o diretorio de destino.\n");return 0;
        }
        ext4_entry_t entries[32];int count=ext4_list(entries,32);uint8_t resumable=(count==0);
        for(int i=0;i<count&&i<32;i++)if(streq(entries[i].name,".git-pack"))resumable=1;
        if(!resumable){(void)ext4_chdir("..");print("O diretorio de destino ja existe e nao parece um clone incompleto.\n");return 0;}
    }else if(!ext4_chdir(directory))return 0;
    int ok=git_fetch_pack(host,repository,default_ref,".git-pack");
    if(!ok&&streq(default_ref,"refs/heads/main"))
        ok=git_fetch_pack(host,repository,"refs/heads/master",".git-pack");
    (void)ext4_chdir("..");
    if(!ok)print("Falha ao baixar ou instalar o pack dessa branch. Consulte `git refs` para conferir as refs anunciadas.\n");
    return ok;
}

static void show_help(void)
{
    static const char *const lines[]={
        "Comandos disponiveis:",
        "  Tab completa comandos e arquivos nos argumentos",
        "  help       mostra esta ajuda",
        "  clear      limpa a tela",
        "  win        abre o desktop grafico (GRUB + framebuffer)",
        "  echo TEXTO escreve uma mensagem",
        "  about      informacoes do sistema",
        "  date       mostra a data e a hora do relogio RTC",
        "  time       mostra a data e a hora do relogio RTC",
        "  ls         lista arquivos e diretorios",
        "  cd CAMINHO muda de diretorio (use .. para voltar)",
        "  pwd        mostra o caminho atual",
        "  ifconfig   mostra a configuracao IPv4",
        "  ping [IPv4] testa ICMP (sem endereco, usa o gateway)",
        "  dhcp       solicita configuracao IPv4 automaticamente",
        "  dns NOME   consulta um registro IPv4 (A)",
        "  tcp IP PORT conecta e encerra uma conexao TCP",
        "  https HOST [CAMINHO] busca uma pagina HTTPS",
        "  curl URL busca uma URL HTTPS e mostra o corpo",
        "  curl -o ARQUIVO URL salva o corpo HTTPS no ext4",
        "  https-post HOST CAMINHO CORPO envia POST HTTPS",
        "  https-save HOST CAMINHO ARQUIVO baixa corpo para ext4",
        "  git refs HOST REPO lista referencias remotas",
        "  git fetch HOST REPO REF ARQUIVO recebe o pack e faz checkout",
        "  git clone URL [DIRETORIO] clona um repositorio",
        "  pacman -Q[q] [NOME] lista pacotes instalados",
        "  pacman -Qi NOME consulta um pacote instalado",
        "  pacman -Ql NOME lista os arquivos de um pacote",
        "  pacman -Qo CAMINHO mostra o pacote dono do arquivo",
        "  pacman -Qu lista atualizacoes disponiveis",
        "  pacman -S NOME... instala pacotes e dependencias do Arch",
        "  pacman -Ss TERMO busca nos repositorios core/extra",
        "  pacman -Si NOME mostra informacoes do repositorio",
        "  pacman -Syu atualiza todos os pacotes do Arch",
        "  pacman -Sc | -Scc limpa o cache de pacotes",
        "  pacman -U ARQUIVO... instala pacotes locais em sequencia",
        "  pacman -R[dd] NOME... remove pacotes (dd ignora dependencias)",
        "  sqlite3 [ARQUIVO] abre o terminal SQL interativo",
        "  mkdir NOME cria um diretorio no disco",
        "  delete NOME apaga um diretorio e todo seu conteudo",
        "  rm NOME    apaga um arquivo",
        "  mv ATUAL NOVO renomeia um arquivo",
        "  rmdir NOME apaga um diretorio vazio",
        "  touch NOME cria um arquivo vazio sem sobrescrever existentes",
        "  python     inicia o REPL CPython",
        "  python ARQUIVO.py executa um script do ext4",
        "  python ARQUIVO.py & inicia o script em segundo plano",
        "  django-admin startproject NOME cria um projeto Django",
        "  django-admin startapp NOME cria uma aplicacao Django",
        "  django-admin runserver [&] inicia o servidor Django",
        "  django-perf mostra o tempo de inicializacao Django",
        "  python-stop encerra um servidor Python em segundo plano",
        "  vi [ARQUIVO] abre /usr/bin/vim",
        "  parallel   executa duas tarefas concorrentes",
        "  tasks      mostra tarefas do kernel em execucao",
        "  write NOME TEXTO grava uma linha; sem TEXTO inicia escrita longa",
        "  cat NOME   mostra um arquivo do disco",
        "  run NOME [ARGS...] executa um ELF64 Linux do ext4",
        "  ssh-server [PORTA] [&] inicia Dropbear; acesso somente por chave",
        "  ssh-stop encerra o servidor SSH em segundo plano",
        "  halt       para a CPU",
        "  logout     encerra a sessao local",
        "  reboot     reinicia a maquina"
    };
    const size_t count=sizeof(lines)/sizeof(lines[0]);
    uint8_t page_lines=0;
    for(size_t i=0;i<count;i++){
        print(lines[i]);put_char('\n');page_lines++;
        if(page_lines==18&&i+1<count){
            print("-- Mais -- (tecla para continuar, q para sair)\n");
            char key=read_key();
            if(key=='q'||key=='Q')break;
            clear_screen();page_lines=0;
        }
    }
}

static uint8_t rtc_read_register(uint8_t reg)
{
    outb(0x70, reg);
    return inb(0x71);
}

static void print_two_digits(uint8_t value)
{
    put_char((char)('0' + value / 10));
    put_char((char)('0' + value % 10));
}

typedef struct {
    unsigned int year;
    uint8_t month, day, hour, minute, second;
} local_date_time_t;

static int read_local_date_time(local_date_time_t *time)
{
    uint8_t second, minute, hour, day, month, year, century, status;
    unsigned int attempt;
    for (attempt = 0; attempt < 100000; ++attempt) {
        if (rtc_read_register(0x0A) & 0x80) continue;
        second = rtc_read_register(0x00);
        minute = rtc_read_register(0x02);
        hour = rtc_read_register(0x04);
        day = rtc_read_register(0x07);
        month = rtc_read_register(0x08);
        year = rtc_read_register(0x09);
        century = rtc_read_register(0x32);
        status = rtc_read_register(0x0B);
        if (!(rtc_read_register(0x0A) & 0x80) && second == rtc_read_register(0x00)) break;
    }
    if (attempt == 100000) return -1;
    uint8_t pm = (hour & 0x80) != 0;
    hour &= 0x7f;
    if (!(status & 0x04)) {
        second = (uint8_t)((second & 0x0f) + (second >> 4) * 10);
        minute = (uint8_t)((minute & 0x0f) + (minute >> 4) * 10);
        hour = (uint8_t)((hour & 0x0f) + (hour >> 4) * 10);
        day = (uint8_t)((day & 0x0f) + (day >> 4) * 10);
        month = (uint8_t)((month & 0x0f) + (month >> 4) * 10);
        year = (uint8_t)((year & 0x0f) + (year >> 4) * 10);
        century = (uint8_t)((century & 0x0f) + (century >> 4) * 10);
    }
    if (!(status & 0x02)) {
        hour %= 12;
        if (pm) hour += 12;
    }
    unsigned int full_year = century >= 19 && century <= 99
        ? (unsigned int)century * 100u + year
        : (year >= 70 ? 1900u + year : 2000u + year);
    if (month < 1 || month > 12 || day < 1 || day > 31 || hour > 23 ||
        minute > 59 || second > 60) return -2;
    int local_hour = (int)hour + LOCAL_UTC_OFFSET_HOURS;
    if (local_hour < 0) {
        local_hour += 24;
        if (--day == 0) {
            if (--month == 0) { month = 12; --full_year; }
            static const uint8_t days_in_month[] = {31,28,31,30,31,30,31,31,30,31,30,31};
            day = days_in_month[month - 1];
            if (month == 2 && (full_year % 4 == 0) &&
                (full_year % 100 != 0 || full_year % 400 == 0)) ++day;
        }
    } else if (local_hour >= 24) {
        local_hour -= 24;
        static const uint8_t days_in_month[] = {31,28,31,30,31,30,31,31,30,31,30,31};
        unsigned int limit = days_in_month[month - 1];
        if (month == 2 && (full_year % 4 == 0) &&
            (full_year % 100 != 0 || full_year % 400 == 0)) ++limit;
        if (++day > limit) { day = 1; if (++month > 12) { month = 1; ++full_year; } }
    }
    *time = (local_date_time_t){full_year, month, day, (uint8_t)local_hour, minute, second};
    return 0;
}

static int64_t realtime_offset_seconds;

static void initialize_realtime(void)
{
    local_date_time_t time;
    if (read_local_date_time(&time) || time.year < 1970) return;
    static const uint16_t days_before_month[] = {0,31,59,90,120,151,181,212,243,273,304,334};
    int64_t days = days_before_month[time.month - 1] + time.day - 1;
    for (unsigned int year = 1970; year < time.year; ++year)
        days += 365 + (year % 4 == 0 && (year % 100 != 0 || year % 400 == 0));
    if (time.month > 2 && time.year % 4 == 0 &&
        (time.year % 100 != 0 || time.year % 400 == 0)) ++days;
    realtime_offset_seconds = days * 86400 +
        ((int)time.hour - LOCAL_UTC_OFFSET_HOURS) * 3600 +
        time.minute * 60 + time.second - (int64_t)(scheduler_ticks() / 100u);
}

int64_t maios_realtime_offset(void)
{
    return realtime_offset_seconds;
}

static void show_date_time(void)
{
    local_date_time_t time;
    int error = read_local_date_time(&time);
    if (error) {
        print(error == -1 ? "Relogio RTC indisponivel.\n" : "Data do relogio RTC invalida.\n");
        return;
    }
    print_two_digits(time.day); put_char('/');
    print_two_digits(time.month); put_char('/');
    put_char((char)('0' + (time.year / 1000) % 10));
    put_char((char)('0' + (time.year / 100) % 10));
    put_char((char)('0' + (time.year / 10) % 10));
    put_char((char)('0' + time.year % 10));
    put_char(' ');
    print_two_digits(time.hour); put_char(':');
    print_two_digits(time.minute); put_char(':');
    print_two_digits(time.second); put_char('\n');
}

/* Detalhe do último erro de extração (archpkg), para -S e -U. */
static void print_archpkg_error_detail(void)
{
    int detail = archpkg_last_error();
    if (detail == ARCHPKG_ERROR_ARCHIVE_READ) print("leitura do arquivo");
    else if (detail == ARCHPKG_ERROR_ZSTD_INIT) print("inicializacao do decoder zstd");
    else if (detail == ARCHPKG_ERROR_ZSTD_DECODE) print("frame zstd invalido ou incompleto");
    else if (detail == ARCHPKG_ERROR_TEMP_WRITE) print("gravacao do tar temporario");
    else if (detail == ARCHPKG_ERROR_TAR_FORMAT) print("formato tar ou .PKGINFO invalido");
    else if (detail == ARCHPKG_ERROR_TAR_FILESYSTEM) {
        print("sistema de arquivos (");
        int operation = archpkg_last_filesystem_error();
        if (operation == ARCHPKG_FS_ERROR_PATH) print("preparacao do diretorio");
        else if (operation == ARCHPKG_FS_ERROR_REPLACE) print("substituicao de arquivo existente");
        else if (operation == ARCHPKG_FS_ERROR_SYMLINK) print("criacao de link simbolico");
        else if (operation == ARCHPKG_FS_ERROR_HARDLINK) print("criacao de link fisico");
        else if (operation == ARCHPKG_FS_ERROR_FILE_OPEN) print("abertura do arquivo para gravacao");
        else if (operation == ARCHPKG_FS_ERROR_FILE_READ) print("leitura do conteudo tar");
        else if (operation == ARCHPKG_FS_ERROR_FILE_WRITE) print("gravacao de bloco (disco cheio ou erro I/O)");
        else if (operation == ARCHPKG_FS_ERROR_FILE_FINISH) print("finalizacao do arquivo");
        else print("operacao desconhecida");
        print(")");
    }
    else if (detail == ARCHPKG_ERROR_MANIFEST) print("manifesto excedeu o limite ou nao pode ser salvo");
    else print("erro interno");
    const char *path = archpkg_last_failed_path();
    if (path && *path) { print(": "); print(path); }
}

static void report_arch_package_install(int extracted)
{
    if (!extracted) {
        print("Falha ao extrair o pacote Arch (");
        print_archpkg_error_detail();
        print(").\n");
        return;
    }
    char package_name[64], package_version[96];
    if (!archpkg_package_info(package_name, sizeof(package_name),
                              package_version, sizeof(package_version))) {
        print("Arquivos extraidos, mas .PKGINFO nao foi encontrado.\n");
        return;
    }
    int registered = pacman_register_arch(package_name, package_version);
    if (registered == 1) {
        print("Pacote Arch registrado: "); print(package_name); put_char(' ');
        print(package_version); put_char('\n');
    } else if (registered == 0) {
        print("Arquivos extraidos; pacote ja constava na base: "); print(package_name); put_char('\n');
    } else {
        print("Arquivos extraidos, mas falhou o registro de "); print(package_name); put_char('\n');
    }
    size_t dependency_count = archpkg_dependency_count();
    if (dependency_count) {
        print("Dependencias declaradas no .PKGINFO:\n");
        for (size_t i = 0; i < dependency_count; ++i) {
            char dependency[96], package[64];
            if (!archpkg_dependency(i, dependency, sizeof(dependency))) continue;
            print("  "); print(dependency);
            size_t n = 0;
            while (dependency[n] && dependency[n] != '=' && dependency[n] != '<' &&
                   dependency[n] != '>' && dependency[n] != ' ') ++n;
            int soname = 0;
            for (size_t j = 0; j + 2 < n; ++j)
                if (dependency[j] == '.' && dependency[j + 1] == 's' && dependency[j + 2] == 'o') soname = 1;
            if (!soname && n && n < sizeof(package)) {
                for (size_t j = 0; j < n; ++j) package[j] = dependency[j];
                package[n] = 0;
                int installed = pacman_package_installed(package);
                if (installed == 0) print(" (nao instalado)");
                else if (installed < 0) print(" (estado desconhecido)");
            }
            put_char('\n');
        }
    }
}

static void report_arch_download(const char *package_name)
{
    print("Baixando pacote Arch e dependencias: ");
    print(package_name);
    put_char('\n');
}

static void report_arch_extract_progress(size_t entries)
{
    char package_name[64], package_version[96];
    print("Extraindo ");
    if (archpkg_package_info(package_name, sizeof(package_name),
                             package_version, sizeof(package_version))) print(package_name);
    else print("pacote Arch");
    print(": ");
    print_u32((uint32_t)entries);
    print(" entradas gravadas.\n");
}

static void report_arch_install_error(void)
{
    int error = archrepo_last_error();
    print("Etapa do pacman: ");
    if (error == ARCHREPO_ERROR_PACKAGE_NAME) print("nome de pacote ou limite da resolucao invalido");
    else if (error == ARCHREPO_ERROR_PACKAGE_DATABASE) {
        print("leitura da base local (");
        int database_error = pacman_last_database_error();
        if (database_error == 1) print("falha ao abrir local.db");
        else if (database_error == 2) print("local.db excede o limite");
        else if (database_error == 3) print("falha ao ler bloco de local.db");
        else if (database_error == 4) print("nome de pacote invalido");
        else if (database_error == 5) print("falha ao abrir /var/lib/pacman");
        else print("erro desconhecido");
        put_char(')');
    }
    else if (error == ARCHREPO_ERROR_METADATA) print("consulta de metadados no Arch");
    else if (error == ARCHREPO_ERROR_DEPENDENCY) print("instalacao de uma dependencia");
    else if (error == ARCHREPO_ERROR_CACHE) {
        print("acesso ao cache em /var/cache/pacman/pkg");
        int disk_error = virtio_blk_last_error();
        if (disk_error == 6) print(" (timeout do disco VirtIO)");
        else if (disk_error != 0) {
            print(" (erro VirtIO "); print_u32((uint32_t)disk_error); put_char(')');
        }
    }
    else if (error == ARCHREPO_ERROR_DOWNLOAD) print("download do arquivo do repositorio");
    else if (error == ARCHREPO_ERROR_EXTRACT) {
        print("extracao do pacote tar.zst (");
        print_archpkg_error_detail();
        put_char(')');
    }
    else if (error == ARCHREPO_ERROR_PACKAGE_INFO) print("leitura dos metadados .PKGINFO");
    else if (error == ARCHREPO_ERROR_REGISTER) print("registro do pacote na base local");
    else if (error == ARCHREPO_ERROR_REMOVE_OLD) print("remocao dos arquivos da versao anterior");
    else print("desconhecida");
    put_char('.');put_char('\n');
}

static int install_package_archive(const char *archive)
{
    size_t archive_length = 0;
    while (archive[archive_length]) ++archive_length;
    if (archive_length >= 12 && streq(archive + archive_length - 12, ".pkg.tar.zst")) {
        int result = archpkg_install_zstd(archive);
        report_arch_package_install(result);
        return result;
    }
    if (archive_length >= 8 && streq(archive + archive_length - 8, ".pkg.tar")) {
        int result = archpkg_install_tar(archive);
        report_arch_package_install(result);
        return result;
    }
    int result = pacman_install_local(archive);
    if (result == 1) print("Pacote maiOS instalado e registrado na base local.\n");
    else if (result == -2) print("O pacote ja esta instalado.\n");
    else if (result == -3) print("O arquivo de destino ja existe em /apps.\n");
    else print("Falha ao instalar. Use .mpk, .pkg.tar ou .pkg.tar.zst.\n");
    return result == 1;
}

static void pacman_usage(void)
{
    print("Uso: pacman OPERACAO [ALVOS...]\n"
          "  -Q [NOME] | -Qq | -Qi NOME | -Ql NOME | -Qo CAMINHO | -Qu\n"
          "  -S NOME... | -Ss TERMO... | -Si NOME... | -Sy | -Syu | -Su | -Sc | -Scc\n"
          "  -U ARQUIVO... | -R NOME... | -Rdd NOME... | -V\n");
}

static void pacman_query_missing(const char *name)
{
    print("erro: o pacote '"); print(name); print("' nao foi encontrado\n");
}

static void pacman_check_progress(const char *name)
{
    (void)name;
    put_char('.');
}

static void pacman_print_size(uint32_t bytes)
{
    uint32_t tenths = (uint32_t)(((uint64_t)bytes * 10u) / (1024u * 1024u));
    print_u32(tenths / 10u); put_char(','); print_u32(tenths % 10u); print(" MiB");
}

static void pacman_upgrade_system(int list_only)
{
    static archrepo_update_t updates[128];
    if (!list_only) print(":: Iniciando atualizacao completa do sistema...\n");
    print("Comparando pacotes instalados com core/extra");
    int count = archrepo_check_updates(updates, sizeof(updates) / sizeof(updates[0]),
                                       pacman_check_progress);
    put_char('\n');
    if (count < 0) {
        if (net_https_last_error() != NET_HTTPS_ERROR_NONE) print_https_failure();
        report_arch_install_error();
        return;
    }
    if (count == 0) { print(list_only ? "Nenhuma atualizacao disponivel.\n" : " nada para fazer\n"); return; }
    size_t shown = (size_t)count < sizeof(updates) / sizeof(updates[0]) ?
                   (size_t)count : sizeof(updates) / sizeof(updates[0]);
    uint32_t total = 0;
    for (size_t i = 0; i < shown; ++i) {
        print(updates[i].name); put_char(' '); print(updates[i].local_version);
        print(" -> "); print(updates[i].remote_version); put_char('\n');
        total += updates[i].download_size;
    }
    if (list_only) return;
    print("Pacotes ("); print_u32((uint32_t)count); print(")  Tamanho total do download: ");
    pacman_print_size(total); put_char('\n');
    unsigned upgraded = 0;
    for (size_t i = 0; i < shown; ++i) {
        print(":: Atualizando "); print(updates[i].name); put_char('\n');
        archpkg_set_progress_callback(report_arch_extract_progress);
        int ok = archrepo_upgrade(updates[i].name, report_arch_download);
        archpkg_set_progress_callback(0);
        if (!ok) {
            if (net_https_last_error() != NET_HTTPS_ERROR_NONE) print_https_failure();
            report_arch_install_error();
            print("Falha ao atualizar "); print(updates[i].name); print("; atualizacao interrompida.\n");
            break;
        }
        ++upgraded;
    }
    print_u32(upgraded); print(" de "); print_u32((uint32_t)count); print(" pacotes atualizados.\n");
}

typedef struct {
    pacman_package_t *installed;
    int installed_count;
    char **filters;
    size_t filter_count;
    unsigned shown;
} pacman_search_view_t;

static int pacman_contains_folded(const char *text, const char *term)
{
    for (; *text; ++text) {
        size_t i = 0;
        while (term[i] && text[i]) {
            char a = text[i], b = term[i];
            if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
            if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
            if (a != b) break;
            ++i;
        }
        if (!term[i]) return 1;
    }
    return 0;
}

static void pacman_search_result(const char *repository, const char *name, const char *version,
                                 const char *description, void *context)
{
    pacman_search_view_t *view = context;
    for (size_t i = 0; i < view->filter_count; ++i)
        if (!pacman_contains_folded(name, view->filters[i]) &&
            !pacman_contains_folded(description, view->filters[i])) return;
    ++view->shown;
    print(repository); put_char('/'); print(name); put_char(' '); print(version);
    for (int i = 0; i < view->installed_count; ++i) {
        if (!streq(view->installed[i].name, name)) continue;
        if (streq(view->installed[i].version, version)) print(" [instalado]");
        else { print(" [instalado: "); print(view->installed[i].version); put_char(']'); }
        break;
    }
    print("\n    "); print(description); put_char('\n');
}

static int pacman_remove_targets(char **targets, size_t count, int check_dependencies)
{
    for (size_t t = 0; t < count; ++t) {
        int installed = pacman_package_installed(targets[t]);
        if (installed < 0) { print("Erro ao ler a base local do pacman.\n"); return 0; }
        if (!installed) { print("erro: alvo nao encontrado: "); print(targets[t]); put_char('\n'); return 0; }
        if (!check_dependencies) continue;
        static pacman_package_t required_by[16];
        int required = pacman_required_by(targets[t], required_by, 16);
        if (required < 0) { print("Erro ao ler as dependencias instaladas.\n"); return 0; }
        int blocking = 0;
        for (int r = 0; r < required && r < 16; ++r) {
            int also_removed = 0;
            for (size_t o = 0; o < count; ++o) if (streq(targets[o], required_by[r].name)) also_removed = 1;
            if (also_removed) continue;
            if (!blocking++) print("erro: falha ao preparar a transacao (dependencias nao satisfeitas)\n");
            print(":: removendo "); print(targets[t]); print(" quebra a dependencia de ");
            print(required_by[r].name); put_char('\n');
        }
        if (blocking) { print("Use pacman -Rdd para remover mesmo assim.\n"); return 0; }
    }
    for (size_t t = 0; t < count; ++t) {
        int result = pacman_remove(targets[t]);
        if (result == 1) { print("removendo "); print(targets[t]); print("...\n"); }
        else { print("Falha ao remover o pacote "); print(targets[t]); put_char('\n'); return 0; }
    }
    return 1;
}

static void pacman_command(char *arguments)
{
    char *cursor = arguments;
    char *operation = next_argument(&cursor);
    char *targets[32];
    size_t target_count = 0;
    for (char *argument = next_argument(&cursor); argument; argument = next_argument(&cursor)) {
        if (streq(argument, "--noconfirm") || streq(argument, "--needed")) continue;
        if (target_count == sizeof(targets) / sizeof(targets[0])) { print("Alvos demais.\n"); return; }
        targets[target_count++] = argument;
    }
    if (!operation || streq(operation, "-h") || streq(operation, "--help")) { pacman_usage(); return; }
    if (streq(operation, "-V") || streq(operation, "--version")) {
        print("pacman do maiOS: base local em /var/lib/pacman, repositorios core/extra do Arch.\n");
        return;
    }
    if (operation[0] == '-' && operation[1] == 's') operation[1] = 'S';
    if (!disk_ready) { print("Disco indisponivel.\n"); return; }

    if (streq(operation, "-Q") || streq(operation, "-Qq")) {
        int quiet = streq(operation, "-Qq");
        if (!target_count) {
            int result = pacman_list_installed(print, quiet, 0);
            if (result < 0) print("Erro ao ler a base local do pacman.\n");
            else if (!result) print("Nenhum pacote registrado.\n");
        }
        for (size_t i = 0; i < target_count; ++i) {
            int result = pacman_list_installed(print, quiet, targets[i]);
            if (result < 0) { print("Erro ao ler a base local do pacman.\n"); return; }
            if (!result) pacman_query_missing(targets[i]);
        }
    } else if (streq(operation, "-Qi")) {
        if (!target_count) { print("Uso: pacman -Qi NOME...\n"); return; }
        for (size_t i = 0; i < target_count; ++i) {
            if (i) put_char('\n');
            int result = pacman_show_info(targets[i], print);
            if (result < 0) { print("Erro ao ler a base local do pacman.\n"); return; }
            if (!result) pacman_query_missing(targets[i]);
        }
    } else if (streq(operation, "-Ql")) {
        if (!target_count) { print("Uso: pacman -Ql NOME...\n"); return; }
        for (size_t i = 0; i < target_count; ++i) {
            int result = pacman_list_files(targets[i], print);
            if (result < 0) { print("Erro ao ler o manifesto de "); print(targets[i]); put_char('\n'); return; }
            if (!result) pacman_query_missing(targets[i]);
        }
    } else if (streq(operation, "-Qo")) {
        if (!target_count) { print("Uso: pacman -Qo CAMINHO...\n"); return; }
        for (size_t i = 0; i < target_count; ++i) {
            int result = pacman_owner(targets[i], print);
            if (result < 0) { print("Erro ao consultar a base local do pacman.\n"); return; }
            if (!result) { print("erro: nenhum pacote possui "); print(targets[i]); put_char('\n'); }
        }
    } else if (streq(operation, "-R") || streq(operation, "-Rdd")) {
        if (!target_count) { print("Uso: pacman -R NOME...\n"); return; }
        (void)pacman_remove_targets(targets, target_count, streq(operation, "-R"));
    } else if (streq(operation, "-U")) {
        if (!target_count) { print("Uso: pacman -U ARQUIVO...\n"); return; }
        for (size_t i = 0; i < target_count; ++i)
            if (!install_package_archive(targets[i])) break;
    } else if (streq(operation, "-Sc") || streq(operation, "-Scc")) {
        unsigned kept = 0;
        int removed = pacman_clean_cache(streq(operation, "-Scc"), &kept);
        if (removed < 0) { print("Erro ao limpar /var/cache/pacman/pkg.\n"); return; }
        print("Arquivos removidos do cache: "); print_u32((uint32_t)removed);
        if (kept) { print(" (mantidos "); print_u32(kept); print(" das versoes instaladas)"); }
        put_char('\n');
    } else if (streq(operation, "-Qu") || (operation[1] == 'S' && operation[0] == '-')) {
        if (!network_stack_ready) { print("Rede indisponivel; use pacman -U com arquivos locais.\n"); return; }
        if (streq(operation, "-Qu")) { pacman_upgrade_system(1); return; }
        const char *flags = operation + 2;
        int search = 0, info = 0, refresh = 0, upgrade = 0;
        for (; *flags; ++flags) {
            if (*flags == 's') search = 1;
            else if (*flags == 'i') info = 1;
            else if (*flags == 'y') refresh = 1;
            else if (*flags == 'u') upgrade = 1;
            else { print("Opcao invalida: "); print(operation); put_char('\n'); pacman_usage(); return; }
        }
        if (search) {
            if (!target_count) { print("Uso: pacman -Ss TERMO...\n"); return; }
            static pacman_package_t installed[PACMAN_PACKAGE_LIMIT];
            int installed_count = pacman_arch_packages(installed, PACMAN_PACKAGE_LIMIT);
            if (installed_count < 0) installed_count = 0;
            if (installed_count > PACMAN_PACKAGE_LIMIT) installed_count = PACMAN_PACKAGE_LIMIT;
            pacman_search_view_t view = { installed, installed_count, targets + 1, target_count - 1, 0 };
            int total = archrepo_search(targets[0], pacman_search_result, &view);
            if (total < 0) {
                if (net_https_last_error() != NET_HTTPS_ERROR_NONE) print_https_failure();
                print("Falha na busca (use letras, numeros e - _ . +).\n");
            } else if (!view.shown) print("Nenhum pacote encontrado.\n");
            return;
        }
        if (info) {
            if (!target_count) { print("Uso: pacman -Si NOME...\n"); return; }
            for (size_t i = 0; i < target_count; ++i) {
                if (i) put_char('\n');
                int result = archrepo_info(targets[i], print);
                if (result < 0) {
                    if (net_https_last_error() != NET_HTTPS_ERROR_NONE) print_https_failure();
                    print("Falha ao consultar "); print(targets[i]); put_char('\n');
                    return;
                }
                if (!result) { print("erro: pacote '"); print(targets[i]); print("' nao encontrado em core/extra\n"); }
            }
            return;
        }
        if (refresh)
            print(":: As bases core/extra sao consultadas em archlinux.org a cada operacao; nada para sincronizar.\n");
        if (upgrade) pacman_upgrade_system(0);
        if (!target_count) {
            if (!refresh && !upgrade) print("Uso: pacman -S PACOTE [PACOTE ...]\n");
            return;
        }
        for (size_t i = 0; i < target_count; ++i) {
            char *name = targets[i];
            char version[96];
            int state = pacman_installed_version(name, version, sizeof(version));
            if (state == 1) {
                print("aviso: "); print(name); put_char('-'); print(version);
                print(" ja esta instalado -- ignorando (use pacman -Syu para atualizar)\n");
                continue;
            }
            archpkg_set_progress_callback(report_arch_extract_progress);
            int installed = archrepo_install(name, report_arch_download);
            archpkg_set_progress_callback(0);
            if (!installed) {
                if (archrepo_last_error() != ARCHREPO_ERROR_CACHE &&
                    net_https_last_error() != NET_HTTPS_ERROR_NONE) print_https_failure();
                report_arch_install_error();
                print("Falha ao baixar, resolver dependencias ou instalar: ");
                print(name); put_char('\n');
                break;
            }
            if (pacman_installed_version(name, version, sizeof(version)) == 1) {
                print("Pacote instalado: "); print(name); put_char(' '); print(version); put_char('\n');
            }
        }
    } else {
        print("Opcao invalida: "); print(operation); put_char('\n');
        pacman_usage();
    }
}

static void pacman_job_worker(void *argument)
{
    (void)argument;
    /* task_create() returns a serial number, not the table slot that
     * task_current_id() reports, so the task names itself. */
    unsigned int self = task_current_id();
    net_client_reserve(self);
    pacman_job_task = self;
    ext4_use_job_directory();
    net_clear_interrupt();
    pacman_command(pacman_job_arguments);
    net_clear_interrupt();
    fs_lock_release_all();
    ext4_release_job_directory();
    pacman_job_finished = 1;
}

/* Runs pacman in its own task; the desktop keeps working meanwhile. */
static void pacman_job_start(const char *arguments)
{
    size_t length = 0;
    while (arguments[length] && length + 1 < sizeof(pacman_job_arguments)) {
        pacman_job_arguments[length] = arguments[length];
        ++length;
    }
    pacman_job_arguments[length] = 0;
    scheduler_critical_enter();
    pacman_job_head = pacman_job_tail = 0;
    pacman_job_cancel = pacman_job_finished = 0;
    pacman_job_slot = gui_terminal_current;
    if (disk_ready) ext4_capture_job_directory();
    pacman_job_task = PACMAN_JOB_STARTING;
    int task = task_create(pacman_job_worker, 0);
    if (task < 0) { pacman_job_task = 0; pacman_job_slot = -1; }
    scheduler_critical_leave();
    if (task < 0) print("Nao foi possivel criar a tarefa do pacman.\n");
}

static void execute_command(char *command)
{
    reap_background_python();
    if (*command == '\0') return;
    /* A Ctrl+C that ended an earlier network command must not end this one. */
    net_clear_interrupt();
    if (network_command_conflicts_with_server(command)) {
        print("Comando indisponivel enquanto o servidor Python usa CPython ou a rede.\n");
        return;
    }

    if (streq(command, "logout")) {
        local_session_active = 0;
    } else if (streq(command, "ssh-server") || starts_with(command, "ssh-server ")) {
        start_ssh_server(command + 10);
    } else if (streq(command, "ssh-stop")) {
        if (background_ssh_running) {
            background_ssh_stop = 1;
            net_background_ssh_interrupt();
            while (background_ssh_running) task_yield();
            print("Servidor SSH em segundo plano encerrado.\n");
        } else print("Nenhum servidor SSH em segundo plano.\n");
    } else if (streq(command, "win")) {
        win_desktop();
    } else if (streq(command, "vi") || starts_with(command, "vi ")) {
        if (!disk_ready) print("Disco indisponivel.\n");
        else {
            static const char executable[] = "/usr/bin/vim";
            char invocation[INPUT_SIZE];
            size_t used = 0;
            while (executable[used]) {
                invocation[used] = executable[used];
                ++used;
            }
            if (command[2] == ' ') {
                invocation[used++] = ' ';
                for (size_t i = 3; command[i] && used < sizeof(invocation) - 1; ++i)
                    invocation[used++] = command[i];
            }
            invocation[used] = '\0';
            run_linux_full_screen = 1;
            run_linux_file(invocation, "Vim ausente ou ilegivel em /usr/bin/vim. Para instalar, use pacman -S vim.\n");
        }
    } else if (starts_with(command, "run ")) {
        if (!disk_ready) print("Disco indisponivel.\n");
        else if (!command[4]) print("Uso: run EXECUTAVEL [ARGUMENTOS...]\n");
        else run_linux_file(command + 4, "Executavel nao encontrado.\n");
    } else if (streq(command, "run")) {
        print("Uso: run EXECUTAVEL [ARGUMENTOS...]\n");
    } else if (streq(command, "help")) {
        show_help();
    } else if (streq(command, "date") || streq(command, "time")) {
        show_date_time();
    } else if (streq(command, "django-perf")) {
        django_perf_report();
    } else if (streq(command, "pacman") || starts_with(command, "pacman ")) {
        if (pacman_job_task) print("O pacman ja esta em execucao em outro terminal; aguarde.\n");
        else if (gui_desktop_active && task_current_id() == 0 && gui_terminal_current >= 0)
            pacman_job_start(command + 6);
        else pacman_command(command + 6);
    } else if (streq(command, "tasks")) {
        print("Tarefas ativas: "); print_u32(task_count()); put_char('\n');
        if (background_python_state == 1) print("Python em segundo plano: ativo.\n");
    } else if (streq(command, "python-stop")) {
        if (background_python_state == 1) {
            background_python_stop = 1;
            if (background_python_kind == 1) net_background_http_interrupt();
            else net_request_interrupt();
            print("Solicitado o encerramento do servidor Python.\n");
        } else {
            print("Nenhum script Python em segundo plano ativo.\n");
        }
    } else if (streq(command, "parallel")) {
        parallel_finished = 0;
        if (task_create(parallel_worker, (void *)(uintptr_t)0) < 0 ||
            task_create(parallel_worker, (void *)(uintptr_t)1) < 0) {
            print("Nao foi possivel criar as tarefas.\n");
        } else {
            print("Duas tarefas concorrentes iniciadas...\n");
            while (parallel_finished < 2) task_yield();
            print("Tarefas concluidas.\n");
        }
    } else if (streq(command, "clear")) {
        clear_screen();
    } else if (starts_with(command, "echo ")) {
        print(command + 5);
        put_char('\n');
    } else if (streq(command, "echo")) {
        put_char('\n');
    } else if (streq(command, "about")) {
        print("maiOs - kernel experimental x86_64\nExecutando em long mode.\n");
        print_cpu_summary();
    } else if (streq(command,"python")) {
        if (background_python_state == 1) print("CPython esta ocupado pelo script em segundo plano.\n");
        else if (maios_cpython_initialize() < 0) print("Nao foi possivel iniciar o CPython.\n");
        else if (maios_cpython_repl() < 0) print("O REPL do CPython foi interrompido por erro.\n");
    } else if (streq(command, "django-admin") || starts_with(command, "django-admin ")) {
        char *cursor = command + 12;
        char *arguments[16];
        int count = 1;
        int too_many = 0;
        arguments[0] = "django-admin";
        while (*cursor) {
            char *argument = next_argument(&cursor);
            if (argument == 0) break;
            if (count == (int)(sizeof(arguments) / sizeof(arguments[0]))) {
                too_many = 1;
                break;
            }
            arguments[count++] = argument;
        }
        int background = count > 1 && streq(arguments[count - 1], "&");
        if (background) --count;
        if (background_python_state == 1) print("CPython esta ocupado pelo script em segundo plano.\n");
        else if (!disk_ready) print("Disco indisponivel.\n");
        else if (count == 1 || too_many) print("Uso: django-admin startproject|startapp|runserver [OPCOES] [&]\n");
        else if (background) {
            size_t length = 0;
            for (int i = 1; i < count; ++i) {
                size_t argument_length = str_length(arguments[i]);
                if (length + argument_length + (i > 1 ? 1 : 0) >= sizeof(background_django_arguments)) {
                    length = sizeof(background_django_arguments);
                    break;
                }
                if (i > 1) background_django_arguments[length++] = ' ';
                for (size_t j = 0; j < argument_length; ++j)
                    background_django_arguments[length++] = arguments[i][j];
            }
            if (!length || length >= sizeof(background_django_arguments)) {
                print("Uso: django-admin runserver [OPCOES] &\n");
            } else {
                background_django_arguments[length] = '\0';
                if (streq(arguments[1], "runserver")) {
                    ext4_capture_background_directory();
                    django_perf_begin();
                }
                background_python_kind = 1;
                background_python_stop = 0;
                background_python_state = 1;
                if (task_create(background_python_worker, 0) < 0) {
                    background_python_state = 0;
                    background_python_kind = 0;
                    if (django_perf_running) { django_perf_end = scheduler_ticks(); django_perf_running = 0; }
                    print("Nao foi possivel criar a tarefa Django.\n");
                } else {
                    print("django-admin iniciado em segundo plano. Use python-stop para encerra-lo.\n");
                }
            }
        }
        else {
            int measured = streq(arguments[1], "runserver");
            if (measured) django_perf_begin();
            if (maios_cpython_initialize() < 0) print("Nao foi possivel iniciar o CPython.\n");
            else {
                if (measured) maios_django_perf_stage(1);
                if (maios_cpython_django_admin(count, arguments) != 0)
                    print("django-admin terminou com erro.\n");
            }
            if (measured) { django_perf_end = scheduler_ticks(); django_perf_running = 0; django_perf_report(); }
        }
    } else if (streq(command, "sqlite3") || starts_with(command, "sqlite3 ")) {
        const char *filename = streq(command, "sqlite3") ? "maios.db" : command + 8;
        if (!disk_ready) print("Disco indisponivel.\n");
        else if (!valid_file_name(filename)) print("Uso: sqlite3 [ARQUIVO] (nome simples, sem caminhos).\n");
        else if (maios_sqlite_shell(filename) < 0) print("Nao foi possivel abrir ou fechar o banco SQLite.\n");
    } else if (starts_with(command,"python ")) {
        char *filename=command+7;
        size_t length=str_length(filename);
        while(length&&filename[length-1]==' ')filename[--length]='\0';
        int background=length&&filename[length-1]=='&';
        if(background){
            filename[--length]='\0';
            while(length&&filename[length-1]==' ')filename[--length]='\0';
        }
        if (background_python_state == 1) print("CPython esta ocupado por outro script.\n");
        else if(!disk_ready)print("Disco indisponivel.\n");
        else if(!valid_file_name(filename))print("Uso: python ARQUIVO.py [&] (arquivo no diretorio atual).\n");
        else if(background){
            for(size_t i=0;i<=length;i++)background_python_filename[i]=filename[i];
            background_python_kind=0;
            background_python_stop=0;
            background_python_state=1;
            if(task_create(background_python_worker,0)<0){
                background_python_state=0;
                print("Nao foi possivel criar a tarefa Python.\n");
            }else{
                print("Script Python iniciado em segundo plano. Use python-stop para encerra-lo.\n");
            }
        }else if (maios_cpython_initialize() < 0) print("Nao foi possivel iniciar o CPython.\n");
        else if (maios_cpython_run_file(filename) < 0) print("Nao foi possivel carregar ou executar o script Python.\n");
    } else if (starts_with(command, "mkdir ")) {
        int result = disk_ready ? create_directory(command + 6) : -4;
        if (result == 1)
            print("Diretorio criado no disco.\n");
        else if (result == -1)
            print("mkdir: diretorio ja existe.\n");
        else if (result == -3)
            print("mkdir: erro ao gravar no disco.\n");
        else if (result == -4)
            print("Disco indisponivel.\n");
        else
            print("Uso: mkdir NOME (nome simples, maximo 63 caracteres).\n");
    } else if (streq(command, "mkdir")) {
        print("Uso: mkdir NOME (nome simples, maximo 63 caracteres).\n");
    } else if (starts_with(command, "rm ")) {
        const char *name=command+3;
        if(!disk_ready)print("Disco indisponivel.\n");
        else if(!valid_file_name(name))print("Uso: rm NOME (apaga um arquivo no diretorio atual).\n");
        else if(ext4_unlink(name))print("Arquivo apagado.\n");
        else print("rm: arquivo nao encontrado ou nao pode ser apagado.\n");
    } else if (streq(command,"rm")) {
        print("Uso: rm NOME (apaga um arquivo no diretorio atual).\n");
    } else if (starts_with(command, "delete ")) {
        const char *name=command+7;
        if(!disk_ready)print("Disco indisponivel.\n");
        else if(!valid_file_name(name))print("Uso: delete NOME (apaga o diretorio e todo seu conteudo no diretorio atual).\n");
        else if(ext4_delete(name))print("Diretorio e conteudo apagados.\n");
        else print("delete: diretorio nao encontrado ou erro ao apagar seu conteudo.\n");
    } else if (streq(command,"delete")) {
        print("Uso: delete NOME (apaga o diretorio e todo seu conteudo no diretorio atual).\n");
    } else if (starts_with(command,"mv ")) {
        char *cursor=command+3,*old_name=next_argument(&cursor),*new_name=next_argument(&cursor);
        if(!disk_ready)print("Disco indisponivel.\n");
        else if(!old_name||!new_name||next_argument(&cursor)||!valid_file_name(old_name)||!valid_file_name(new_name))
            print("Uso: mv NOME_ATUAL NOVO_NOME (arquivos no diretorio atual).\n");
        else if(ext4_rename(old_name,new_name))print("Arquivo renomeado.\n");
        else print("mv: arquivo nao encontrado, destino existente ou erro no disco.\n");
    } else if (streq(command,"mv")) {
        print("Uso: mv NOME_ATUAL NOVO_NOME (arquivos no diretorio atual).\n");
    } else if (starts_with(command, "rmdir ")) {
        const char *name=command+6;
        if(!disk_ready)print("Disco indisponivel.\n");
        else if(!valid_file_name(name))print("Uso: rmdir NOME (apaga um diretorio vazio no diretorio atual).\n");
        else if(ext4_rmdir(name))print("Diretorio apagado.\n");
        else print("rmdir: diretorio nao encontrado, nao vazio ou erro no disco.\n");
    } else if (streq(command,"rmdir")) {
        print("Uso: rmdir NOME (apaga um diretorio vazio no diretorio atual).\n");
    } else if (starts_with(command, "touch ")) {
        char *cursor = command + 6;
        char *name = next_argument(&cursor);
        if (!disk_ready) print("Disco indisponivel.\n");
        else if (!name || next_argument(&cursor) || !valid_file_name(name))
            print("Uso: touch NOME (cria um arquivo vazio no diretorio atual).\n");
        else {
            int type = ext4_entry_type(name);
            if (type == 0) {
                if (ext4_write(name, (const uint8_t *)"", 0))
                    print("Arquivo vazio criado.\n");
                else print("touch: erro ao criar o arquivo.\n");
            } else if (type == 1 || type == 3) {
                print("Arquivo ja existe; conteudo preservado.\n");
            } else {
                print("touch: o nome corresponde a um diretorio.\n");
            }
        }
    } else if (streq(command, "touch")) {
        print("Uso: touch NOME (cria um arquivo vazio no diretorio atual).\n");
    } else if (streq(command, "ls")) {
        if (disk_ready) list_files();
        else print("Disco ext4 indisponivel ou formato nao suportado.\n");
    } else if (starts_with(command, "write ")) {
        char *name = command + 6;
        char *contents = name;
        while (*contents && *contents != ' ') ++contents;
        if (*contents == '\0') {
            if (!disk_ready) print("Disco indisponivel.\n");
            else if (!valid_file_name(name)) print("Uso: write NOME [TEXTO]\n");
            else write_interactive(name);
        } else {
            *contents++ = '\0';
            if (!disk_ready) print("Disco indisponivel.\n");
            else if (!valid_file_name(name)) print("Nome invalido (ate 63 caracteres, sem espacos ou barras).\n");
            else {
                size_t size = 0; while (contents[size]) ++size;
                if (ext4_write(name, (const uint8_t *)contents, size)) print("Arquivo salvo no ext4.\n");
                else print("Erro ao gravar: espaco insuficiente ou recurso ext4 nao suportado.\n");
            }
        }
    } else if (starts_with(command, "cat ")) {
        if (!disk_ready) print("Disco indisponivel.\n");
        else show_file(command + 4);
    } else if (starts_with(command, "cd ")) {
        if (!disk_ready) print("Disco indisponivel.\n");
        else if (!ext4_chdir(command + 3)) print("Diretorio nao encontrado ou caminho profundo demais.\n");
    } else if (streq(command, "cd")) {
        print("Uso: cd CAMINHO (use / para raiz e .. para voltar).\n");
    } else if (streq(command, "pwd")) {
        char path[1100];
        if (disk_ready && ext4_pwd(path, sizeof(path))) { print(path); put_char('\n'); }
        else print("Disco indisponivel.\n");
    } else if (streq(command, "ifconfig")) {
        if (network_stack_ready) {
            uint32_t address,mask,gateway;
            net_get_config(&address,&mask,&gateway);
            print("IPv4: ");print_ipv4(address);print("  mascara: ");print_ipv4(mask);
            print("  gateway: ");print_ipv4(gateway);print("  DNS: ");print_ipv4(net_get_dns());put_char('\n');
        } else print("Rede indisponivel.\n");
    } else if (streq(command, "ping") || starts_with(command, "ping ")) {
        if (!network_stack_ready) print("Rede indisponivel.\n");
        else {
            uint32_t destination,gateway;
            net_get_config(0,0,&gateway);
            if (streq(command,"ping")) destination=gateway;
            else {
                char *host=command+5;
                if(starts_with(host,"http://"))host+=7;
                else if(starts_with(host,"https://"))host+=8;
                for(char *end=host;*end;end++){
                    if(*end=='/'||*end=='?'||*end=='#'){*end='\0';break;}
                }
                if(!parse_ipv4(host,&destination)){
                    print("Resolvendo ");print(host);print("...\n");
                    if(!net_dns_resolve(host,&destination)){
                        print("Falha no DNS. Verifique a rede e tente: ping www.google.com.br\n");
                        return;
                    }
                    print(host);print(" -> ");print_ipv4(destination);put_char('\n');
                }
            }
            print("PING ");print_ipv4(destination);print(" ...\n");
            int result=net_ping(destination);
            if(result==1){print("Resposta ICMP de ");print_ipv4(destination);print(": 32 bytes\n");}
            else if(result==0){print("Tempo esgotado aguardando resposta.\n");}
            else print("Falha ao enviar o pedido ICMP.\n");
        }
    } else if (streq(command, "dhcp")) {
        if (!network_stack_ready) print("Rede indisponivel.\n");
        else if (net_dhcp_configure()) print("Configuracao recebida por DHCP.\n");
        else print("DHCP falhou; configuracao anterior mantida.\n");
    } else if (starts_with(command, "dns ")) {
        if (!network_stack_ready) print("Rede indisponivel.\n");
        else {
            uint32_t address;
            if (net_dns_resolve(command + 4, &address)) { print(command + 4);print(" -> ");print_ipv4(address);put_char('\n'); }
            else print("Falha na consulta DNS (registro A).\n");
        }
    } else if (streq(command, "dns")) {
        print("Uso: dns NOME\n");
    } else if (starts_with(command, "tcp ")) {
        char *ip_text=command+4,*port_text=ip_text;
        while(*port_text&&*port_text!=' ')port_text++;
        if(*port_text)*port_text++='\0';
        uint32_t address;uint16_t port;
        if(!network_stack_ready)print("Rede indisponivel.\n");
        else if(!*port_text||!parse_ipv4(ip_text,&address)||!parse_port(port_text,&port))
            print("Uso: tcp IP PORT (exemplo: tcp 10.0.2.2 80)\n");
        else {
            print("TCP conectando a ");print_ipv4(address);put_char(':');
            put_char((char)('0'+(port/10000)%10));put_char((char)('0'+(port/1000)%10));
            put_char((char)('0'+(port/100)%10));put_char((char)('0'+(port/10)%10));put_char((char)('0'+port%10));print(" ...\n");
            if(net_tcp_connect(address,port)){
                print("Handshake TCP concluido.\n");
                if(!net_tcp_close())print("Aviso: encerramento TCP nao confirmado.\n");
            } else print("Falha ao conectar (porta fechada ou tempo esgotado).\n");
        }
    } else if (streq(command, "tcp")) {
        print("Uso: tcp IP PORT\n");
    } else if (starts_with(command, "git refs ")) {
        if(!network_stack_ready)print("Rede indisponivel.\n");
        else {
            char *cursor=command+9,*host=next_argument(&cursor),*repository=next_argument(&cursor);
            char oid[65];uint8_t oid_length=0;
            if(!host||!repository||next_argument(&cursor))print("Uso: git refs HOST REPO_PATH\n");
            else {
                print("Referencias remotas:\n");
                (void)git_discover_refs(host,repository,0,1,oid,&oid_length,0,0,0);
            }
        }
    } else if (starts_with(command, "git fetch ")) {
        if(!network_stack_ready)print("Rede indisponivel.\n");
        else if(!disk_ready)print("Disco indisponivel.\n");
        else {
            char *cursor=command+10,*host=next_argument(&cursor),*repository=next_argument(&cursor);
            char *reference=next_argument(&cursor),*filename=next_argument(&cursor);
            if(!host||!repository||!reference||!filename||next_argument(&cursor)||!valid_file_name(filename))
                print("Uso: git fetch HOST REPO_PATH REF ARQUIVO_PACK\n");
            else {
                print("Negociando pack Git para ");print(reference);print("...\n");
                if(git_fetch_pack(host,repository,reference,filename)){
                    uint32_t size;
                    if(ext4_read_start(filename,&size)){print("Checkout concluido; pack de ");print_u32(size);print(" bytes salvo em ");print(filename);put_char('\n');ext4_read_end();}
                    else print("Checkout concluido, mas nao foi possivel ler o tamanho do pack.\n");
                } else print("Fetch Git falhou ou o servidor nao entregou um pack valido.\n");
            }
        }
    } else if (starts_with(command, "git clone ")) {
        if(!network_stack_ready)print("Rede indisponivel.\n");
        else if(!disk_ready)print("Disco indisponivel.\n");
        else {
            char *cursor=command+10,*target=next_argument(&cursor),*second=next_argument(&cursor);
            char clone_host[256];const char *host=clone_host,*repository=0;char *directory=0;
            uint8_t url_form=0;
            if(target){for(uint16_t i=0;target[i];i++)if(target[i]=='/')url_form=1;}
            if(target&&(starts_with(target,"https://")||url_form)){
                const char *url_path;
                if(!parse_https_target(target,0,clone_host,&url_path))target=0;
                else {repository=url_path;directory=second;}
            }else if(target){
                uint16_t n=0;while(target[n]&&n<sizeof(clone_host)-1)n++;
                if(target[n])target=0;else {for(uint16_t i=0;i<n;i++)clone_host[i]=target[i];clone_host[n]=0;}
                repository=second;directory=next_argument(&cursor);
            }
            char inferred[64];
            if(!directory&&repository){
                const char *base=repository;for(const char *p=repository;*p;p++)if(*p=='/')base=p+1;
                uint16_t length=0;while(base[length]&&base[length]!='?'&&length<sizeof(inferred)-1)length++;
                if(length>4&&base[length-4]=='.'&&base[length-3]=='g'&&base[length-2]=='i'&&base[length-1]=='t')length-=4;
                for(uint16_t i=0;i<length;i++)inferred[i]=base[i];inferred[length]=0;directory=inferred;
            }
            if(!host||!repository||!directory||!*directory||next_argument(&cursor)||!valid_file_name(directory))
                print("Uso: git clone URL [DIRETORIO] ou git clone HOST REPO_PATH [DIRETORIO]\n");
            else {
                print("Clonando ");print(repository);print(" em ");print(directory);print("...\n");
                if(git_clone_repo(host,repository,directory))print("Clone concluido.\n");
                else print("Clone falhou; confira a rede, a branch padrao e o espaco em disco.\n");
            }
        }
    } else if (streq(command,"git")) {
        print("Uso: git clone URL [DIRETORIO] | git refs HOST REPO_PATH | git fetch HOST REPO_PATH REF ARQUIVO_PACK\n");
    } else if (starts_with(command, "curl ")) {
        char *cursor=command+5,*first=next_argument(&cursor),*filename=0,*target=0;
        if(first&&streq(first,"-o")){
            filename=next_argument(&cursor);
            target=next_argument(&cursor);
        }else target=first;
        char host[256];const char *path;uint32_t response_length=0;uint16_t status=0;
        https_display_t display={0,0};https_file_writer_t writer={0};
        if(!network_stack_ready)print("Rede indisponivel.\n");
        else if(!target||(filename&&!valid_file_name(filename))||next_argument(&cursor)||
                !starts_with(target,"https://")||!parse_https_target(target,0,host,&path))
            print("Uso: curl [-o ARQUIVO] https://HOST/CAMINHO\n");
        else if(filename&&!disk_ready)print("Disco indisponivel.\n");
        else if(filename&&!ext4_write_begin(filename))print("Nao foi possivel abrir o arquivo no ext4.\n");
        else {
            print("Conectando via HTTPS a ");print(host);print("...\n");
            int ok=net_https_request(host,path,"GET",0,0,0,
                filename?https_file_sink:https_display_sink,
                filename?(void *)&writer:(void *)&display,&response_length,&status);
            uint32_t saved=filename?https_file_finish(&writer):0;
            if(!ok)print_https_failure();
            else if(filename&&writer.failed)print("Download incompleto; arquivo parcial preservado.\n");
            else if(filename){print("HTTP ");print_u32(status);print("; salvos ");print_u32(saved);print(" bytes em ");print(filename);put_char('\n');}
            else {
                put_char('\n');
                if(response_length>display.shown)print("Exibidos no maximo 2048 caracteres imprimiveis.\n");
            }
        }
    } else if (streq(command,"curl")) {
        print("Uso: curl [-o ARQUIVO] https://HOST/CAMINHO\n");
    } else if (starts_with(command, "https-post ")) {
        if(!network_stack_ready)print("Rede indisponivel.\n");
        else {
            char *cursor=command+11,*target=next_argument(&cursor),*path_arg=next_argument(&cursor);
            while(*cursor==' ')cursor++;
            char host[256];const char *path;uint32_t response_length=0;uint16_t status=0;
            https_display_t display={0,0};
            if(!target||!path_arg||!*cursor||!parse_https_target(target,path_arg,host,&path))
                print("Uso: https-post HOST CAMINHO CORPO\n");
            else {
                print("Resposta HTTPS POST:\n");
                int ok=net_https_request(host,path,"POST","Content-Type: application/x-www-form-urlencoded\r\n",
                    (const uint8_t *)cursor,(uint32_t)str_length(cursor),https_display_sink,&display,&response_length,&status);
                if(!ok)print_https_failure();
                else {print("\nHTTP ");print_u32(status);print("; corpo recebido: ");print_u32(response_length);print(" bytes.\n");
                    if(response_length>display.total)print("Resposta truncada na exibicao.\n");}
            }
        }
    } else if (starts_with(command, "https-save ")) {
        if(!network_stack_ready)print("Rede indisponivel.\n");
        else if(!disk_ready)print("Disco indisponivel.\n");
        else {
            char *cursor=command+11,*target=next_argument(&cursor),*path_arg=next_argument(&cursor),*filename=next_argument(&cursor);
            char host[256];const char *path;uint32_t response_length=0;uint16_t status=0;
            https_file_writer_t writer={0};
            if(!target||!path_arg||!filename||next_argument(&cursor)||!valid_file_name(filename)||
               !parse_https_target(target,path_arg,host,&path))
                print("Uso: https-save HOST CAMINHO ARQUIVO\n");
            else if(!ext4_write_begin(filename))print("Nao foi possivel abrir o arquivo no ext4.\n");
            else {
                int ok=net_https_request(host,path,"GET",0,0,0,https_file_sink,&writer,&response_length,&status);
                uint32_t saved=https_file_finish(&writer);
                if(!ok)print_https_failure();
                else if(writer.failed)print("Download HTTPS incompleto; arquivo parcial preservado.\n");
                else {print("HTTP ");print_u32(status);print("; salvos ");print_u32(saved);print(" bytes em ");print(filename);put_char('\n');}
            }
        }
    } else if (starts_with(command, "https ")) {
        if(!network_stack_ready)print("Rede indisponivel.\n");
        else {
            char *cursor=command+6,*target=next_argument(&cursor),*path_arg=next_argument(&cursor);
            char host[256];const char *path;uint32_t response_length=0;uint16_t status=0;
            https_display_t display={0,0};
            if(!target||next_argument(&cursor)||!parse_https_target(target,path_arg,host,&path)){
                print("Uso: https HOST [CAMINHO]\n");return;
            }
            print("Conectando via HTTPS a ");print(host);print("...\nCorpo da resposta:\n");
            if(!net_https_request(host,path,"GET",0,0,0,https_display_sink,&display,&response_length,&status))
                print_https_failure();
            else {
                put_char('\n');print("HTTP ");print_u32(status);print("; corpo recebido: ");print_u32(response_length);print(" bytes.\n");
                if(response_length>display.shown)print("Exibidos no maximo 2048 caracteres imprimiveis.\n");
            }
        }
    } else if (streq(command, "https")) {
        print("Uso: https HOST [CAMINHO] (exemplo: https google.com.br /)\n");
    } else if (streq(command, "halt")) {
        (void)sync_and_hold_disk();
        print("Sistema parado. Reinicie a maquina para continuar.\n");
        for (;;) __asm__ volatile ("cli; hlt");
    } else if (streq(command, "reboot")) {
        print("Reiniciando...\n");
        reboot();
    } else if (!run_from_path(command)) {
        print("Comando desconhecido: ");
        print(command);
        print("\nDigite 'help' para ver os comandos.\n");
    }
}

/* Teclado PS/2 Set 1 no layout brasileiro ABNT2. Caracteres acentuados
 * saem em Latin-1 (0xA0-0xFF), que é o que a fonte do terminal desenha; a
 * entrada dos programas Linux os converte para UTF-8. */
static const unsigned char keymap[128] = {
    [0x01]=0x1b,
    [0x02]='1',[0x03]='2',[0x04]='3',[0x05]='4',[0x06]='5',
    [0x07]='6',[0x08]='7',[0x09]='8',[0x0A]='9',[0x0B]='0',
    [0x0C]='-',[0x0D]='=',[0x0E]='\b',[0x0F]='\t',
    [0x10]='q',[0x11]='w',[0x12]='e',[0x13]='r',[0x14]='t',
    [0x15]='y',[0x16]='u',[0x17]='i',[0x18]='o',[0x19]='p',
    [0x1B]='[',[0x1C]='\n',[0x1E]='a',[0x1F]='s',
    [0x20]='d',[0x21]='f',[0x22]='g',[0x23]='h',[0x24]='j',
    [0x25]='k',[0x26]='l',[0x27]=0xE7,[0x29]='\'',
    [0x2B]=']',[0x2C]='z',[0x2D]='x',[0x2E]='c',[0x2F]='v',
    [0x30]='b',[0x31]='n',[0x32]='m',[0x33]=',',[0x34]='.',
    [0x35]=';',[0x37]='*',[0x39]=' ',
    [0x47]='7',[0x48]='8',[0x49]='9',[0x4A]='-',[0x4B]='4',[0x4C]='5',
    [0x4D]='6',[0x4E]='+',[0x4F]='1',[0x50]='2',[0x51]='3',[0x52]='0',
    [0x53]=',',[0x56]='\\',[0x73]='/',[0x7E]='.'
};

static const unsigned char shift_keymap[128] = {
    [0x02]='!',[0x03]='@',[0x04]='#',[0x05]='$',[0x06]='%',
    [0x08]='&',[0x09]='*',[0x0A]='(',[0x0B]=')',
    [0x0C]='_',[0x0D]='+',[0x1B]='{',[0x27]=0xC7,[0x29]='"',
    [0x2B]='}',[0x33]='<',[0x34]='>',[0x35]=':',[0x56]='|',[0x73]='?'
};

static const unsigned char altgr_keymap[128] = {
    [0x02]=0xB9,[0x03]=0xB2,[0x04]=0xB3,[0x05]=0xA3,[0x06]=0xA2,[0x07]=0xAC,
    [0x0D]=0xA7,[0x10]='/',[0x11]='?',[0x12]=0xB0,[0x1B]=0xAA,[0x2B]=0xBA,[0x73]=0xB0
};

/* Teclas mortas: acento agudo/grave (0x1A), til/circunflexo (0x28) e trema
 * (Shift+6). O acento fica pendente e se combina com a próxima tecla. */
enum { DEAD_NONE, DEAD_ACUTE, DEAD_GRAVE, DEAD_TILDE, DEAD_CIRCUMFLEX, DEAD_DIAERESIS };

static int dead_key_for(uint8_t code, uint8_t shifted)
{
    if (code == 0x1A) return shifted ? DEAD_GRAVE : DEAD_ACUTE;
    if (code == 0x28) return shifted ? DEAD_CIRCUMFLEX : DEAD_TILDE;
    if (code == 0x07 && shifted) return DEAD_DIAERESIS;
    return DEAD_NONE;
}

static unsigned char dead_key_spacing(int dead)
{
    static const unsigned char spacing[] = { 0, 0xB4, '`', '~', '^', 0xA8 };
    return spacing[dead];
}

static unsigned char dead_key_compose(int dead, unsigned char base)
{
    static const char *const letters[] = {
        "", "aeiouyAEIOUY", "aeiouAEIOU", "aonAON", "aeiouAEIOU", "aeiouyAEIOU"
    };
    static const unsigned char *const results[] = {
        (const unsigned char *)"",
        (const unsigned char *)"\xE1\xE9\xED\xF3\xFA\xFD\xC1\xC9\xCD\xD3\xDA\xDD",
        (const unsigned char *)"\xE0\xE8\xEC\xF2\xF9\xC0\xC8\xCC\xD2\xD9",
        (const unsigned char *)"\xE3\xF5\xF1\xC3\xD5\xD1",
        (const unsigned char *)"\xE2\xEA\xEE\xF4\xFB\xC2\xCA\xCE\xD4\xDB",
        (const unsigned char *)"\xE4\xEB\xEF\xF6\xFC\xFF\xC4\xCB\xCF\xD6\xDC"
    };
    for (size_t i = 0; letters[dead][i]; ++i)
        if ((unsigned char)letters[dead][i] == base) return results[dead][i];
    return 0;
}

/* Character that read_key_mode still owes after an uncombined dead key. */
static int keyboard_pending_key = -1;

/* Typed while a Linux program ran and never read by it: the next reader (the
 * maiOS shell) gets these keys first. */
static uint8_t keyboard_unread[256];
static size_t keyboard_unread_offset, keyboard_unread_length;

void maios_linux_console_unread(const uint8_t *text, size_t length)
{
    if (keyboard_unread_offset == keyboard_unread_length)
        keyboard_unread_offset = keyboard_unread_length = 0;
    for (size_t i = 0; i < length && keyboard_unread_length < sizeof(keyboard_unread); ++i)
        if (text[i] == '\n' || text[i] == '\b' || (text[i] >= 0x20 && text[i] < 0x7f))
            keyboard_unread[keyboard_unread_length++] = text[i];
}

static int keyboard_unread_waiting(void) { return keyboard_unread_offset < keyboard_unread_length; }

static char read_key_mode(int wait)
{
    static uint8_t left_shift, right_shift, left_control, right_control, left_alt, altgr, caps_lock, extended;
    static uint8_t serial_pending[4], serial_pending_offset, serial_pending_length;
    static int dead_key;
    if (keyboard_pending_key >= 0) {
        char pending = (char)keyboard_pending_key;
        keyboard_pending_key = -1;
        return pending;
    }
    if (keyboard_unread_waiting()) return (char)keyboard_unread[keyboard_unread_offset++];
    for (;;) {
        if (wait && !gui_desktop_active && gui_mouse_available) (void)gui_mouse_poll();
        if (gui_desktop_active && (inb(0x64) & 0x21) == 0x21) return 0;
        if (wait && network_stack_ready && !maios_background_server_active()) net_poll_without_keyboard();
        /* run-grub connects COM1 to the host terminal; pass its typed bytes
           through directly so Linux programs can read from the visible console. */
        if (serial_console_ready &&
            (serial_pending_offset < serial_pending_length || (inb(0x3FD) & 1u))) {
            uint8_t value;
            if (serial_pending_offset < serial_pending_length)
                value = serial_pending[serial_pending_offset++];
            else {
                serial_pending_offset = serial_pending_length = 0;
                value = inb(0x3F8);
            }
            if (value == 0x1B) {
                uint8_t lookahead[2];
                size_t lookahead_length = 0;
                unsigned int spins = 100000;
                while (!(inb(0x3FD) & 1u) && --spins) { }
                if (spins) {
                    lookahead[lookahead_length++] = inb(0x3F8);
                    spins = 100000;
                    while (!(inb(0x3FD) & 1u) && --spins) { }
                    if (spins) lookahead[lookahead_length++] = inb(0x3F8);
                }
                if (lookahead_length == 2 &&
                    (lookahead[0] == '[' || lookahead[0] == 'O')) {
                    switch (lookahead[1]) {
                    case 'A': return (char)0x80;
                    case 'B': return (char)0x81;
                    case 'D': return (char)0x82;
                    case 'C': return (char)0x83;
                    default: break;
                    }
                }
                for (size_t i = 0; i < lookahead_length; ++i)
                    serial_pending[serial_pending_length++] = lookahead[i];
                return (char)0x1B;
            }
            if (value == '\r') return '\n';
            if (value == 0x7f) return '\b';
            /* The host terminal sends UTF-8; keep Latin-1 internally. */
            if (value == 0xC2 || value == 0xC3) {
                unsigned int spins = 100000;
                while (!(inb(0x3FD) & 1u) && --spins) { }
                if (!spins) return '?';
                return (char)(((value & 0x03u) << 6) | (inb(0x3F8) & 0x3Fu));
            }
            if (value >= 0x80) continue;
            return (char)value;
        }
        if ((inb(0x64) & 1) && !(inb(0x64) & 0x20)) {
            uint8_t scan = inb(0x60);
            if (scan == 0xE0) { extended = 1; continue; }
            uint8_t is_extended = extended;
            extended = 0;
            uint8_t released = (scan & 0x80) != 0;
            uint8_t code = scan & 0x7F;
            if (!is_extended && code == 0x2A) { left_shift = !released; if(gui_desktop_active)return 0; continue; }
            if (!is_extended && code == 0x36) { right_shift = !released; if(gui_desktop_active)return 0; continue; }
            if (!is_extended && code == 0x1D) { left_control = !released; if(gui_desktop_active)return 0; continue; }
            if (is_extended && code == 0x1D) { right_control = !released; if(gui_desktop_active)return 0; continue; }
            if (!is_extended && code == 0x38) { left_alt = !released; if(gui_desktop_active)return 0; continue; }
            if (is_extended && code == 0x38) { altgr = !released; if(gui_desktop_active)return 0; continue; }
            if (!is_extended && code == 0x3A && !released) { caps_lock = !caps_lock; if(gui_desktop_active)return 0; continue; }
            if (released) { if(gui_desktop_active)return 0; continue; }
            if (!is_extended && code == 0x44 && gui_netsurf_active) return (char)0x8e; /* F10 */
            if (!is_extended && code == 0x57 && gui_netsurf_active) return (char)0x8f; /* F11 */
            if (!is_extended && code == 0x3c && gui_desktop_active) return (char)0x8b; /* F2 */
            if (!is_extended && code == 0x3d && gui_desktop_active) return (char)0x8c; /* F3 */
            if (!is_extended && code == 0x3e && gui_desktop_active) return (char)0x8d; /* F4 */
            if (is_extended) {
                if (code == 0x1C) return '\n'; /* keypad Enter */
                if (code == 0x35) return '/';  /* keypad / */
                if (code == 0x48) return (char)0x80;
                if (code == 0x50) return (char)0x81;
                if (code == 0x4B) return (char)0x82;
                if (code == 0x4D) return (char)0x83;
                if (code == 0x47) return (char)0x84;
                if (code == 0x4F) return (char)0x85;
                if (code == 0x53) return (char)0x86;
                if (code == 0x49) return (char)0x88;
                if (code == 0x51) return (char)0x89;
                if (code == 0x52) return (char)0x8A;
                continue;
            }
            uint8_t shifted = left_shift || right_shift;
            uint8_t control = left_control || right_control;
            /* AltGr, or Ctrl+Alt as on Windows, selects the third level. */
            uint8_t third_level = altgr || (control && left_alt);
            int dead = third_level ? DEAD_NONE : dead_key_for(code, shifted);
            if (dead) {
                if (dead_key) {
                    /* Two accents in a row: type the first one as a character. */
                    unsigned char spacing = dead_key_spacing(dead_key);
                    dead_key = dead_key == dead ? DEAD_NONE : dead;
                    return (char)spacing;
                }
                dead_key = dead;
                if (gui_desktop_active) return 0;
                continue;
            }
            unsigned char value = keymap[code];
            if (third_level && altgr_keymap[code]) value = altgr_keymap[code];
            else if ((value >= 'a' && value <= 'z') || value == 0xE7) {
                if (shifted != caps_lock) value = value == 0xE7 ? 0xC7 : (unsigned char)(value - ('a' - 'A'));
            } else if (shifted && shift_keymap[code]) value = shift_keymap[code];
            if (control && !third_level && value >= 'a' && value <= 'z')
                value = (unsigned char)(value - 'a' + 1);
            else if (control && !third_level && value >= 'A' && value <= 'Z')
                value = (unsigned char)(value - 'A' + 1);
            if (dead_key && value) {
                int pending_dead = dead_key;
                dead_key = DEAD_NONE;
                if (value == '\b' || value == 0x1b) continue; /* cancel the accent */
                unsigned char composed = dead_key_compose(pending_dead, value);
                if (composed) return (char)composed;
                unsigned char spacing = dead_key_spacing(pending_dead);
                if (value == ' ') return (char)spacing;
                keyboard_pending_key = value;
                return (char)spacing;
            }
            if (value) return (char)value;
        }
        if (!wait) return 0;
        __asm__ volatile ("pause");
    }
}

static char read_key(void)
{
    return read_key_mode(1);
}

static void write_interactive(const char *name)
{
    char line[INPUT_SIZE];
    size_t line_length = 0;
    size_t used = 0;

    print("Digite o texto; finalize com um ponto sozinho em uma linha.\n");
    for (;;) {
        char key = read_key();
        if (key == '\n') {
            put_char('\n');
            if (line_length == 1 && line[0] == '.') {
                if (ext4_write(name, interactive_write_buffer, used)) print("Arquivo salvo no ext4.\n");
                else print("Erro ao gravar o arquivo.\n");
                return;
            }
            if (used + line_length + 1 > sizeof(interactive_write_buffer)) {
                print("Texto excede o limite de 64 KiB.\n");
                return;
            }
            for (size_t i = 0; i <= line_length; ++i) {
                interactive_write_buffer[used++] = i == line_length ? '\n' : (uint8_t)line[i];
            }
            line_length = 0;
        } else if (key == '\b') {
            if (line_length) { --line_length; put_char('\b'); }
        } else if ((uint8_t)key >= 0x20 && (uint8_t)key < 0x7f && line_length < INPUT_SIZE - 1) {
            line[line_length++] = key;
            put_char(key);
        }
    }
}

void maios_linux_console_write(const char *text, size_t length)
{
    if (maios_background_ssh_context()) return;
    linux_console_batch = 1;
    for (size_t i = 0; i < length; ++i) linux_console_emit(text[i]);
    linux_console_batch = 0;
    update_hardware_cursor();
    gui_terminal_flush(0);
    /* Keep the host's stdio terminal synchronized with Vim's ANSI output.
       The VGA parser consumes control sequences, so put_char cannot mirror
       them while it renders the same output locally. */
    if (console_mirror_to_serial()) {
        for (size_t i = 0; i < length; ++i) {
            unsigned int spins = 1000000;
            while (!(inb(0x3FD) & 0x20) && --spins) { }
            if (spins) outb(0x3F8, (uint8_t)text[i]);
        }
    }
}

void maios_linux_console_set_echo(int enabled)
{
    if (maios_background_ssh_context()) return;
    linux_console_echo = enabled != 0;
}

void maios_linux_console_reset(void)
{
    if (maios_background_ssh_context()) return;
    if (linux_alt_screen_active) {
        for (size_t i = 0; i < VGA_WIDTH * VGA_HEIGHT; ++i)
            VGA_MEMORY[i] = linux_primary_screen[i];
        cursor_x = linux_primary_cursor_x;
        cursor_y = linux_primary_cursor_y;
        ansi_cursor_visible = linux_primary_cursor_visible;
        ansi_scroll_top = linux_primary_scroll_top;
        ansi_scroll_bottom = linux_primary_scroll_bottom;
        linux_alt_screen_active = 0;
    }
    ansi_state = 0;
    ansi_string_escape = 0;
    linux_wrap_pending = 0;
    linux_application_cursor_keys = 0;
    linux_utf8_need = 0;
    ansi_reset_attributes();
    ansi_cursor_visible = 1;
    ansi_scroll_top = 0;
    ansi_scroll_bottom = VGA_HEIGHT - 1;
    linux_console_echo = 1;
    linux_process_active = 0;
    console_reply_offset = console_reply_length = 0;
    update_hardware_cursor();
}

/* Reads the keyboard for a running Linux program even when it is not reading
 * (computing, sleeping, waiting for a child), so that Ctrl+C reaches it. Idle
 * while there is no program or while a graphical one owns the keyboard. */
#define CONSOLE_WATCH_KEY 0x434f4e5700000001ull /* "CONW" */
static volatile uint32_t console_watch_generation;

static void console_watcher(void *argument)
{
    (void)argument;
    for (;;) {
        uint32_t seen = console_watch_generation;
        uint64_t deadline = UINT64_MAX;
        if (linux_process_active) {
            deadline = scheduler_ticks() + (gui_netsurf_active ? 10u : 1u);
            if (!gui_netsurf_active) {
                scheduler_critical_enter();
                linux_tty_poll();
                scheduler_critical_leave();
            }
        }
        (void)task_block_on_if_u32_unchanged(CONSOLE_WATCH_KEY, &console_watch_generation,
                                             seen, deadline);
    }
}

void maios_linux_console_process_active(int active)
{
    static uint8_t watcher_started;
    if (maios_background_ssh_context()) return;
    linux_process_active = active != 0;
    if (active) {
        if (!watcher_started) watcher_started = task_create(console_watcher, 0) >= 0;
        ++console_watch_generation;
        (void)task_wake_key(CONSOLE_WATCH_KEY, 1);
    }
    if (active && linux_full_screen_pending) {
        static const char enter[] = "\033[?1049h\033[H\033[2J";
        linux_full_screen_pending = 0;
        maios_linux_console_write(enter, sizeof(enter) - 1);
    }
}

/* Console input for Linux programs. A key decoded by input_ready (to see
 * whether a scancode really produces a character) waits in console_key, and
 * the rest of a multi-byte key sequence waits in console_sequence. */
static int console_key = -1;
static char console_sequence[4];
static size_t console_sequence_offset, console_sequence_length;

/* Next key that a program can read, or -1 when wait is 0 and there is none. */
static int console_next_key(int wait)
{
    if (console_key >= 0) { int key = console_key; console_key = -1; return key; }
    for (;;) {
        if (!wait && keyboard_pending_key < 0 && !keyboard_unread_waiting() &&
            !(serial_console_ready && (inb(0x3FD) & 1u)) && !(inb(0x64) & 1u))
            return -1;
        unsigned char key = (unsigned char)read_key_mode(wait);
        /* On the desktop read_key returns 0 for mouse bytes, key releases and
           modifier changes, and 0x8b-0x8f for desktop shortcuts: none are input. */
        if (key == 0) {
            if ((inb(0x64) & 0x21u) == 0x21u) {
                if (gui_desktop_active || gui_mouse_available) (void)gui_mouse_poll();
                else (void)inb(0x60);
            }
            continue;
        }
        if (key >= 0x8B && key <= 0x8F) continue;
        return key;
    }
}

int maios_linux_console_read_char(void)
{
    if (maios_background_ssh_context()) return 0;
    if (console_reply_offset < console_reply_length)
        return (unsigned char)console_reply[console_reply_offset++];
    if (console_sequence_offset < console_sequence_length)
        return (unsigned char)console_sequence[console_sequence_offset++];
    console_sequence_offset = console_sequence_length = 0;
    unsigned char key = (unsigned char)console_next_key(1);
    const char *tail = 0;
    char cursor = linux_application_cursor_keys ? 'O' : '[';
    switch (key) {
    case 0x80: tail = cursor == 'O' ? "OA" : "[A"; break;
    case 0x81: tail = cursor == 'O' ? "OB" : "[B"; break;
    case 0x82: tail = cursor == 'O' ? "OD" : "[D"; break;
    case 0x83: tail = cursor == 'O' ? "OC" : "[C"; break;
    case 0x84: tail = "[H"; break;
    case 0x85: tail = "[F"; break;
    case 0x86: tail = "[3~"; break;
    case 0x88: tail = "[5~"; break;
    case 0x89: tail = "[6~"; break;
    case 0x8A: tail = "[2~"; break;
    default: break;
    }
    if (tail) {
        while (tail[console_sequence_length]) {
            console_sequence[console_sequence_length] = tail[console_sequence_length];
            ++console_sequence_length;
        }
        return 0x1b;
    }
    /* Control characters are not echoed raw; the tty echoes ^C and the like. */
    if (linux_console_echo && ((key >= 0x20 && key < 0x80) || key >= 0xA0 ||
                               key == '\n' || key == '\b' || key == '\t')) put_char((char)key);
    if (key >= 0xA0) { /* Latin-1 from the keyboard: programs read UTF-8 */
        console_sequence[0] = (char)(0x80 | (key & 0x3F));
        console_sequence_length = 1;
        return 0xC0 | (key >> 6);
    }
    return key;
}

int maios_linux_console_input_ready(void)
{
    if (maios_background_ssh_context()) return 0;
    if (console_reply_offset < console_reply_length ||
        console_sequence_offset < console_sequence_length || console_key >= 0) return 1;
    console_key = console_next_key(0);
    return console_key >= 0;
}

void maios_linux_console_size(unsigned short *rows, unsigned short *cols)
{
    int ssh = maios_background_ssh_context();
    *rows = ssh ? 25 : (unsigned short)term_rows;
    *cols = ssh ? 80 : (unsigned short)term_cols;
}

static void prompt(void)
{
    print("maiOs:/# ");
}

static size_t read_login_field(char *buffer, size_t capacity, int mask)
{
    size_t length = 0, excess = 0;
    for (;;) {
        unsigned char key = (unsigned char)read_key();
        if (key == '\n') {
            put_char('\n');
            buffer[length] = 0;
            return excess ? capacity : length;
        }
        if (key == '\b') {
            if (excess) --excess;
            else if (length) {
                buffer[--length] = 0;
                put_char('\b');
            }
        } else if (key >= 0x20 && key < 0x7f) {
            if (length + 1 == capacity) ++excess;
            else {
                buffer[length++] = (char)key;
                put_char(mask ? '*' : (char)key);
            }
        }
    }
}

static int login_submit(int *setup, const char *user, const char *password,
                        size_t length, const char *confirmation)
{
    if (!*setup) return terminal_auth_verify(user, password, length);
    if (!terminal_auth_valid_user(user) || length < TERMINAL_PASSWORD_MIN ||
        length >= TERMINAL_PASSWORD_CAPACITY || !streq(password, confirmation)) return 0;
    if (!terminal_auth_create(user, password, length)) return -1;
    *setup = 0;
    return 1;
}

static void login_retry_delay(void)
{
    uint64_t retry_at = scheduler_ticks() + 100;
    while (scheduler_ticks() < retry_at) kernel_lock_wait_interrupt();
}

static void text_login(int *setup)
{
    char user[TERMINAL_USER_CAPACITY], password[TERMINAL_PASSWORD_CAPACITY];
    char confirmation[TERMINAL_PASSWORD_CAPACITY] = {0};
    print(*setup ? "\nCrie a conta local do MaiOS. Use pelo menos 12 caracteres na senha.\n"
                 : "\nAutenticacao do MaiOS\n");
    while (!local_session_active) {
        print("Login: ");
        size_t user_length = read_login_field(user, sizeof(user), 0);
        print("Senha: ");
        size_t password_length = read_login_field(password, sizeof(password), 1);
        size_t confirmation_length = 0;
        if (*setup) {
            print("Confirme a senha: ");
            confirmation_length = read_login_field(confirmation, sizeof(confirmation), 1);
        }
        print("Verificando credenciais...\n");
        int result = 0;
        if (user_length < sizeof(user) && password_length < sizeof(password) &&
            confirmation_length < sizeof(confirmation))
            result = login_submit(setup, user, password, password_length, confirmation);
        terminal_auth_clear(password, sizeof(password));
        terminal_auth_clear(confirmation, sizeof(confirmation));
        local_session_active = result == 1;
        if (!local_session_active) {
            print(result < 0 ? "Nao foi possivel gravar a conta no disco.\n" :
                  *setup ? "Confira o usuario e a confirmacao da senha.\n" :
                           "Usuario ou senha invalidos.\n");
            login_retry_delay();
        }
    }
}

static void login_clock(char clock[40], int twelve_hours)
{
    static const char *const months[] = {
        "jan", "fev", "mar", "abr", "mai", "jun", "jul", "ago", "set", "out", "nov", "dez"
    };
    local_date_time_t time;
    if (read_local_date_time(&time)) {
        clock[0] = 0;
        return;
    }
    static const char *const weekdays[] = {"Dom", "Seg", "Ter", "Qua", "Qui", "Sex", "Sab"};
    static const int weekday_offsets[] = {0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4};
    unsigned int year = time.year - (time.month < 3);
    unsigned int weekday = (year + year / 4 - year / 100 + year / 400 +
                            weekday_offsets[time.month - 1] + time.day) % 7;
    const char *day = weekdays[weekday], *month = months[time.month - 1];
    unsigned int hour = time.hour;
    if (twelve_hours) hour = hour % 12 ? hour % 12 : 12;
    char value[] = {
        day[0], day[1], day[2], ',', ' ',
        (char)('0' + time.day / 10), (char)('0' + time.day % 10),
        ' ', 'd', 'e', ' ', month[0], month[1], month[2], ' ', ' ', ' ',
        (char)('0' + hour / 10), (char)('0' + hour % 10), ':',
        (char)('0' + time.minute / 10), (char)('0' + time.minute % 10),
        twelve_hours ? ' ' : 0, time.hour < 12 ? 'A' : 'P', 'M', 0
    };
    for (size_t i = 0; i < sizeof(value); ++i) clock[i] = value[i];
}

static login_control_t next_login_control(const login_view_t *view)
{
    if (view->settings) return view->focus == LOGIN_CLOCK_FORMAT ? LOGIN_SETTINGS : LOGIN_CLOCK_FORMAT;
    login_control_t control = view->focus + 1;
    if (control == LOGIN_SHUTDOWN && !view->can_shutdown) control = LOGIN_RESTART;
    return control >= LOGIN_CLOCK_FORMAT ? LOGIN_USER : control;
}

static int edit_login_value(char *value, size_t capacity, unsigned char key, int replace)
{
    size_t length = str_length(value);
    if (key == '\b') {
        if (replace) value[0] = 0;
        else if (length) value[length - 1] = 0;
        else return 0;
        return 1;
    }
    if (key < 0x20 || key >= 0x7f) return 0;
    if (replace) length = 0;
    if (length + 1 >= capacity) return 0;
    value[length] = (char)key;
    value[length + 1] = 0;
    return 1;
}

static void graphical_login(int *setup)
{
    char user[TERMINAL_USER_CAPACITY] = {0};
    char password[TERMINAL_PASSWORD_CAPACITY] = {0};
    char confirmation[TERMINAL_PASSWORD_CAPACITY] = {0};
    char clock[40] = {0};
    const char *stored_user = *setup ? "" : terminal_auth_user();
    for (size_t i = 0; stored_user[i]; ++i) user[i] = stored_user[i];
    int replace_user = !*setup;
    login_view_t view = {
        .user = user, .password = password, .clock = clock,
        .status = *setup ? "Primeiro acesso: escolha um usu\341rio e uma senha." : "",
        .setup = *setup, .focus = LOGIN_USER, .clock_12h = gui_clock_12h,
        .can_shutdown = platform_can_shutdown(), .network_link = e1000_link_up()
    };
    login_clock(clock, gui_clock_12h);
    gui_cursor_restore();
    gui_mouse_x = (int)gui_width / 2;
    gui_mouse_y = (int)gui_height / 2;
    gui_mouse_init();
    login_screen_init(gui_fb, gui_pitch, (int)gui_width, (int)gui_height);
    login_screen_draw(&view, LOGIN_HEADER | LOGIN_FORM | LOGIN_FOOTER);
    if (gui_mouse_available) gui_cursor_draw();
    print(*setup ? "\nCrie a conta local do MaiOS.\nLogin: " : "\nAutenticacao do MaiOS\nLogin: ");

    int x = gui_mouse_x, y = gui_mouse_y;
    uint64_t next_clock = scheduler_ticks() + 100;
    uint64_t retry_at = 0;
    while (!local_session_active) {
        unsigned int dirty = 0;
        int click = gui_mouse_poll();
        unsigned char key = (unsigned char)read_key_mode(0);
        uint64_t now = scheduler_ticks();
        if (now >= next_clock) {
            char updated[40];
            login_clock(updated, gui_clock_12h);
            int link = e1000_link_up();
            if (link != view.network_link || !streq(clock, updated)) {
                view.network_link = link;
                for (size_t i = 0; (clock[i] = updated[i]); ++i) { }
                dirty |= LOGIN_HEADER;
            }
            if (network_stack_ready && !maios_background_server_active()) net_poll_without_keyboard();
            next_clock = now + 100;
        }
        login_control_t action = LOGIN_CONTROL_COUNT;
        if (click) action = login_screen_hit(&view, gui_mouse_x, gui_mouse_y);
        if (key == '\t') {
            view.focus = next_login_control(&view);
            if (view.focus == LOGIN_PASSWORD) print("Senha: ");
            dirty |= LOGIN_FIELDS | LOGIN_FOOTER;
        } else if (key == 27 && view.settings) {
            action = LOGIN_SETTINGS;
        } else if (key == '\n') {
            action = view.focus == LOGIN_PASSWORD ? LOGIN_SUBMIT : view.focus;
        } else if (!view.settings && (view.focus == LOGIN_USER || view.focus == LOGIN_PASSWORD)) {
            int in_user = view.focus == LOGIN_USER;
            char *field = in_user ? user : view.confirm ? confirmation : password;
            size_t capacity = in_user ? sizeof(user) : sizeof(password);
            if (edit_login_value(field, capacity, key, in_user && replace_user)) {
                if (in_user) replace_user = 0;
                put_char(key == '\b' ? '\b' : in_user ? (char)key : '*');
                dirty |= in_user ? LOGIN_USER_FIELD : LOGIN_PASSWORD_FIELD;
            }
        }

        switch (action) {
        case LOGIN_USER:
            view.focus = click ? LOGIN_USER : LOGIN_PASSWORD;
            if (!click) print("\nSenha: ");
            break;
        case LOGIN_PASSWORD:
            view.focus = LOGIN_PASSWORD;
            print("\nSenha: ");
            break;
        case LOGIN_VISIBILITY:
            view.focus = LOGIN_PASSWORD;
            view.visible = !view.visible;
            break;
        case LOGIN_SETTINGS:
            view.settings = !view.settings;
            view.focus = view.settings ? LOGIN_CLOCK_FORMAT : LOGIN_USER;
            view.visible = 0;
            dirty |= LOGIN_FORM;
            break;
        case LOGIN_CLOCK_FORMAT:
            view.focus = LOGIN_CLOCK_FORMAT;
            view.clock_12h = gui_clock_12h = !gui_clock_12h;
            login_clock(clock, gui_clock_12h);
            dirty |= LOGIN_FORM | LOGIN_HEADER;
            break;
        case LOGIN_RESTART:
            reboot();
            break;
        case LOGIN_SHUTDOWN:
            (void)sync_and_hold_disk();
            platform_shutdown();
            fs_lock_leave();
            view.status = "A plataforma n\343o concluiu o desligamento.";
            view.error = 1;
            break;
        case LOGIN_SUBMIT: {
            if (now < retry_at) break;
            if (*setup && !view.confirm) {
                if (!terminal_auth_valid_user(user) || str_length(password) < TERMINAL_PASSWORD_MIN) {
                    view.status = "Use um usu\341rio v\341lido e uma senha de pelo menos 12 caracteres.";
                    view.error = 1;
                    view.focus = !terminal_auth_valid_user(user) ? LOGIN_USER : LOGIN_PASSWORD;
                    break;
                }
                view.confirm = 1;
                view.password = confirmation;
                view.focus = LOGIN_PASSWORD;
                view.visible = view.error = 0;
                view.status = "Digite a senha novamente para confirmar.";
                print("\nConfirme a senha: ");
                break;
            }
            view.visible = view.error = 0;
            view.status = "Verificando credenciais...";
            gui_cursor_restore();
            login_screen_draw(&view, LOGIN_FIELDS);
            print("\nVerificando credenciais...\n");
            int result = login_submit(setup, user, password, str_length(password), confirmation);
            terminal_auth_clear(password, sizeof(password));
            terminal_auth_clear(confirmation, sizeof(confirmation));
            if (result == 1) {
                local_session_active = 1;
                break;
            }
            view.confirm = 0;
            view.password = password;
            view.focus = LOGIN_PASSWORD;
            view.error = 1;
            view.status = result < 0 ? "N\343o foi poss\355vel gravar a conta no disco." :
                *setup ? "As senhas n\343o conferem." : "Usu\341rio ou senha inv\341lidos.";
            print(result < 0 ? "Nao foi possivel gravar a conta no disco.\n" :
                  *setup ? "As senhas nao conferem.\n" : "Usuario ou senha invalidos.\n");
            print("Senha: ");
            retry_at = scheduler_ticks() + 100;
            break;
        }
        default:
            break;
        }
        if (local_session_active) break;
        if (action != LOGIN_CONTROL_COUNT) dirty |= LOGIN_FIELDS | LOGIN_FOOTER;
        if (view.settings && (dirty & LOGIN_FIELDS)) dirty |= LOGIN_FORM;
        if (dirty || x != gui_mouse_x || y != gui_mouse_y) {
            gui_cursor_restore();
            login_screen_draw(&view, dirty);
            if (gui_mouse_available) gui_cursor_draw();
            x = gui_mouse_x;
            y = gui_mouse_y;
        }
        if (!key && !click) kernel_lock_wait_interrupt();
    }
    gui_cursor_restore();
    terminal_auth_clear(password, sizeof(password));
    terminal_auth_clear(confirmation, sizeof(confirmation));
}

static void run_local_console(void)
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

/* Usable RAM from the multiboot memory map (type 1 entries), including the
 * part above the PCI hole at 3-4 GiB. Without a map, the upper-memory size or
 * a 256 MiB guess is used. Returns the number of ranges. */
static unsigned int boot_memory_ranges(uint32_t magic, uint32_t info_address,
                                       memory_range_t *ranges, unsigned int capacity)
{
    const uint64_t fallback_limit = 0x10000000ull;
    unsigned int count = 0;
    if (magic != 0x2BADB002u || !info_address) {
        ranges[0] = (memory_range_t){0x100000ull, fallback_limit};
        return 1;
    }

    volatile uint32_t *info = (volatile uint32_t *)(uintptr_t)info_address;
    uint32_t flags = info[0];
    if (flags & (1u << 6)) {
        uint32_t map_length = info[11];
        uint32_t map_address = info[12];
        uint32_t offset = 0;
        while (map_address && offset <= map_length && map_length - offset >= 24u &&
               count < capacity) {
            volatile uint8_t *entry = (volatile uint8_t *)(uintptr_t)(map_address + offset);
            uint32_t entry_size = *(volatile uint32_t *)(void *)entry;
            if (entry_size < 20u || entry_size > map_length - offset - 4u) break;
            uint64_t base = *(volatile uint64_t *)(void *)(entry + 4);
            uint64_t length = *(volatile uint64_t *)(void *)(entry + 12);
            uint32_t type = *(volatile uint32_t *)(void *)(entry + 20);
            if (type == 1u && length && length <= UINT64_MAX - base)
                ranges[count++] = (memory_range_t){base, base + length};
            offset += entry_size + 4u;
        }
        if (count) return count;
    }

    if (flags & 1u) {
        ranges[0] = (memory_range_t){0x100000ull, 0x100000ull + (uint64_t)info[2] * 1024u};
        return 1;
    }
    ranges[0] = (memory_range_t){0x100000ull, fallback_limit};
    return 1;
}

/* Timer do escalonador e CPUs acordadas pelo smp_init(). */
static uint64_t boot_tsc;

static void print_cpu_summary(void)
{
    print("Escalonador de tarefas ativo (");
    if (timer_source() == TIMER_SOURCE_LAPIC) {
        print("LAPIC timer ");
        print_u32(SCHEDULER_HZ);
        print(" Hz, ");
        print_u32((uint32_t)(lapic_timer_frequency() / 1000u));
        print(" kHz");
    } else {
        print("PIT ");
        print_u32(SCHEDULER_HZ);
        print(" Hz");
    }
    print(").\nCPUs: ");
    print_u32(smp_online_count());
    print(" de ");
    print_u32(smp_cpu_count());
    print(" online (APIC IDs:");
    for (unsigned int i = 0; i < smp_cpu_count(); ++i) {
        put_char(' ');
        print_u32(smp_cpu_apic_id(i));
        if (!smp_cpu_online(i)) put_char('!');
    }
    print("); escalonador em todas as CPUs online.\n");
    uint64_t elapsed = __builtin_ia32_rdtsc() - boot_tsc;
    for (unsigned int i = 0; i < smp_cpu_count(); ++i) {
        const cpu_local_t *cpu = cpu_local(i);
        uint64_t total = cpu->busy_ticks + cpu->idle_ticks;
        print("  CPU ");
        print_u32(i);
        print(": ");
        print_u32(total ? (uint32_t)(cpu->busy_ticks * 100u / total) : 0);
        print("% ocupada, ");
        print_u32((uint32_t)cpu->context_switches);
        print(" trocas de tarefa, ");
        print_u32((uint32_t)cpu->ipis_received);
        print(" IPIs, ");
        print_u32(elapsed ? (uint32_t)(cpu->lock_wait_cycles * 100u / elapsed) : 0);
        print("% esperando o kernel lock\n");
    }
    uint64_t requests, bytes, cycles;
    virtio_blk_stats(&requests, &bytes, &cycles);
    print("  Disco: ");
    print_u32((uint32_t)requests);
    print(" pedidos, ");
    print_u32((uint32_t)(bytes >> 20));
    print(" MiB, ");
    print_u32(elapsed ? (uint32_t)(cycles * 100u / elapsed) : 0);
    print(virtio_blk_irq_enabled() ? "% do tempo com pedido no dispositivo (MSI-X)\n"
                                   : "% do tempo com pedido no dispositivo (polling)\n");
    uint64_t block_writes, flushes, room_flushes, write_requests;
    ext4_cache_stats(&block_writes, &flushes, &room_flushes, &write_requests);
    uint64_t net_interrupts, net_rounds;
    int net_irq;
    net_thread_stats(&net_interrupts, &net_rounds, &net_irq);
    print("  Rede: ");
    print_u32((uint32_t)net_rounds);
    print(" passadas da tarefa de rede, ");
    print_u32((uint32_t)net_interrupts);
    print(net_irq ? " interrupcoes (IOAPIC)\n" : " interrupcoes (sem IOAPIC: a cada tick)\n");
    uint64_t io_woken, io_timed_out;
    io_event_stats(&io_woken, &io_timed_out);
    print("  Esperas de E/S (poll, epoll, sockets, eventfd): ");
    print_u32((uint32_t)io_woken);
    print(" acordadas por evento, ");
    print_u32((uint32_t)io_timed_out);
    print(" pelo tick\n");
    print("  Cache ext4: ");
    print_u32((uint32_t)block_writes);
    print(" blocos escritos, ");
    print_u32((uint32_t)write_requests);
    print(" pedidos de escrita em ");
    print_u32((uint32_t)flushes);
    print(" gravacoes (");
    print_u32((uint32_t)room_flushes);
    print(" por falta de lugar)\n");
}

void kernel_main(uint32_t boot_magic_value, uint32_t boot_info_address)
{
    /* TSS da CPU 0 antes de tudo: é por ele que o kernel lock identifica a
     * CPU, e o lock já é usado no boot (virtio, DHCP). */
    extern uint8_t kernel_stack_top[];
    percpu_install(0, (uint64_t)(uintptr_t)kernel_stack_top);
    boot_tsc = __builtin_ia32_rdtsc();
    /* Keep console output on COM1 so it survives a VGA screen reset. */
    outb(0x3F9, 0x00);
    outb(0x3FB, 0x80);
    outb(0x3F8, 0x03);
    outb(0x3F9, 0x00);
    outb(0x3FB, 0x03);
    outb(0x3FA, 0xC7);
    outb(0x3FC, 0x0B);
    serial_console_ready = 1;
    if (boot_magic_value == 0x2BADB002u && boot_info_address) {
        volatile uint32_t *mbi = (volatile uint32_t *)(uintptr_t)boot_info_address;
        if (mbi[0] & (1u << 12)) {
            uint64_t address = *(volatile uint64_t *)(uintptr_t)(boot_info_address + 88);
            uint32_t pitch = *(volatile uint32_t *)(uintptr_t)(boot_info_address + 96);
            uint32_t width = *(volatile uint32_t *)(uintptr_t)(boot_info_address + 100);
            uint32_t height = *(volatile uint32_t *)(uintptr_t)(boot_info_address + 104);
            uint8_t bpp = *(volatile uint8_t *)(uintptr_t)(boot_info_address + 108);
            uint8_t type = *(volatile uint8_t *)(uintptr_t)(boot_info_address + 109);
            if (bpp == 32 && type == 1 && address < 0x100000000ull && width <= 4096 && height <= 2160 && pitch >= width * 4) {
                gui_fb = (uint32_t *)(uintptr_t)address; gui_pitch = pitch; gui_width = width; gui_height = height;
                term_cells = term_shadow; /* the text buffer is not visible in graphics mode */
            }
        }
    }
    clear_screen();
    memory_range_t memory_ranges[MAIOS_MEMORY_RANGE_LIMIT];
    unsigned int memory_range_count = boot_memory_ranges(
        boot_magic_value, boot_info_address, memory_ranges, MAIOS_MEMORY_RANGE_LIMIT);
    if (memory_init(memory_ranges, memory_range_count)) {
        print("Memoria x86_64 disponivel: ");
        print_u32((uint32_t)(memory_usable_bytes() >> 20));
        print(" MiB para paginas de usuario.\n");
    }
    else print("Memoria insuficiente para paginas de usuario.\n");
    disk_ready = ext4_mount();
    uint8_t mac[6];
    int network_device_ready = e1000_init(mac);
    network_stack_ready = network_device_ready;
    if (network_stack_ready) net_init(mac);
    print("maiOs 0.1 - terminal do sistema\nDigite 'help' para ver os comandos.\n\n");
    if (disk_ready) print("Disco pronto.\n");
    else {
        print("Imagem ext4 ausente ou com recursos nao suportados.\n");
        if (virtio_blk_last_error()) {
            print("Diagnostico virtio-blk: ");
            print_u32((uint32_t)virtio_blk_last_error());
            put_char('\n');
        }
        if (ext4_mount_last_error()) {
            print("Diagnostico ext4: ");
            print_u32((uint32_t)ext4_mount_last_error());
            put_char('\n');
        }
    }
    if (network_device_ready) {
        print("E1000 inicializada. MAC=");
        for (uint8_t i = 0; i < 6; ++i) {
            if (i) put_char(':');
            print_hex_byte(mac[i]);
        }
        put_char('\n');
        print("Solicitando configuracao DHCP...\n");
        if (net_dhcp_configure()) print("Configuracao recebida por DHCP.\n");
        else print("DHCP indisponivel; usando configuracao estatica 10.0.2.15/24.\n");
    } else {
        print("Placa E1000 nao encontrada ou falha na inicializacao.\n");
    }
    scheduler_init();
    smp_init(boot_magic_value, boot_info_address);
    if (network_stack_ready) net_thread_start();
    initialize_realtime();
    print_cpu_summary();
    print("Preparando autenticacao...\n");
    if (gui_fb) {
        gui_fill_physical(0, 0, (int)gui_width, (int)gui_height, 0x00152136);
        gui_text(20, 30, "Preparando autenticacao...", 0x00ffffff, 2);
    }
    int authentication = disk_ready ? terminal_auth_prepare() : -1;
    if (authentication < 0) {
        const char *message = "Credenciais indisponiveis. Verifique o disco ext4 e o suporte a RDRAND.";
        print(message);
        print("\n");
        if (gui_fb) {
        gui_fill_physical(0, 0, (int)gui_width, (int)gui_height, 0x00152136);
            gui_text(20, 30, message, 0x00ffffff, 1);
        }
        for (;;) __asm__ volatile("hlt");
    }

    int setup = authentication == 0;
    for (;;) {
        if (gui_fb && gui_width >= 640 && gui_height >= 480) graphical_login(&setup);
        else text_login(&setup);
        if (gui_fb) win_desktop();
        if (local_session_active) run_local_console();
        if (disk_ready) (void)ext4_chdir("/");
        clear_screen();
    }
}
