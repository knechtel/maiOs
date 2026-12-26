/* Comandos python, django-admin e sqlite3, e a tarefa Python em segundo plano. */
#include "console.h"
#include "cpython_port.h"
#include "gui.h"
#include "net.h"
#include "scheduler.h"
#include "shell.h"
#include "system.h"

int maios_sqlite_shell(const char *filename);

volatile uint8_t background_python_state;
static volatile int background_python_result;
static volatile uint8_t background_python_stop;
static volatile uint8_t background_python_kind;
static uint8_t background_django_from_ssh;
static char background_python_filename[64];
static char background_django_arguments[INPUT_SIZE];
static uint64_t django_perf_ticks[9];
static uint64_t django_perf_end;
static volatile unsigned int django_perf_stage;
static volatile uint8_t django_perf_started, django_perf_running;
static char django_perf_output[4096];
static size_t django_perf_output_next, django_perf_output_size;

static void django_perf_begin(void);
void maios_django_perf_stage(unsigned int stage);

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

void reap_background_python(void)
{
    if (background_python_state != 2) return;
    if (background_python_stop) print("Tarefa Python encerrada.\n");
    else if (background_python_result == 0) print("Tarefa Python em segundo plano terminou.\n");
    else print("Tarefa Python em segundo plano terminou com erro.\n");
    background_python_stop = 0;
    background_python_kind = 0;
    background_python_state = 0;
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

static void command_django_perf(char *command)
{
    (void)command;
    django_perf_report();
}

static void command_python_stop(char *command)
{
    (void)command;
    if (background_python_state == 1) {
        background_python_stop = 1;
        if (background_python_kind == 1) net_background_http_interrupt();
        else net_request_interrupt();
        print("Solicitado o encerramento do servidor Python.\n");
    } else {
        print("Nenhum script Python em segundo plano ativo.\n");
    }
}

static void command_python(char *command)
{
    (void)command;
    if (background_python_state == 1) print("CPython esta ocupado pelo script em segundo plano.\n");
    else if (maios_cpython_initialize() < 0) print("Nao foi possivel iniciar o CPython.\n");
    else if (maios_cpython_repl() < 0) print("O REPL do CPython foi interrompido por erro.\n");
}

static void command_django_admin(char *command)
{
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
}

static void command_sqlite3(char *command)
{
    const char *filename = streq(command, "sqlite3") ? "maios.db" : command + 8;
    if (!disk_ready) print("Disco indisponivel.\n");
    else if (!valid_file_name(filename)) print("Uso: sqlite3 [ARQUIVO] (nome simples, sem caminhos).\n");
    else if (maios_sqlite_shell(filename) < 0) print("Nao foi possivel abrir ou fechar o banco SQLite.\n");
}

static void command_python_args(char *command)
{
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
}

const shell_command_t python_commands[] = {
    {"django-perf", command_django_perf, 0},
    {"python-stop", command_python_stop, 0},
    {"python", command_python, 0},
    {"django-admin", command_django_admin, 0},
    {"django-admin ", command_django_admin, 0},
    {"sqlite3", command_sqlite3, 0},
    {"sqlite3 ", command_sqlite3, 0},
    {"python ", command_python_args, 0},
    {0, 0, 0}
};
