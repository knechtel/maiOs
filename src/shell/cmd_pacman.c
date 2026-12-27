/* Comando pacman, inclusive como tarefa do desktop. */
#include "archpkg.h"
#include "archrepo.h"
#include "console.h"
#include "fslock.h"
#include "gui.h"
#include "linux_compat.h"
#include "linux_elf.h"
#include "net.h"
#include "pacman.h"
#include "scheduler.h"
#include "shell.h"
#include "system.h"
#include "transaction.h"
#include "virtio_blk.h"

/* pacman in the desktop runs in its own task (a "job") so the desktop keeps
 * working. Its output goes to a buffer that the desktop copies into the
 * terminal that started it, when that terminal is the live one. */
#define PACMAN_JOB_OUTPUT 65536u

/* 0: no job; PACMAN_JOB_STARTING until the task fills in its own id. */
#define PACMAN_JOB_STARTING 0xFFFFFFFFu

static volatile unsigned int pacman_job_task;
volatile uint8_t pacman_job_cancel;
static volatile uint8_t pacman_job_finished;
static volatile int pacman_job_slot = -1;      /* terminal slot; -1: output dropped */
static char pacman_job_arguments[INPUT_SIZE];
static char pacman_job_output[PACMAN_JOB_OUTPUT];
static volatile uint32_t pacman_job_head, pacman_job_tail;

int pacman_job_current(void)
{
    unsigned int task = pacman_job_task;
    return task && task_current_id() == task;
}

void pacman_job_put(char c)
{
    while (pacman_job_head - pacman_job_tail >= PACMAN_JOB_OUTPUT) {
        if (pacman_job_slot < 0) return;
        /* Wait for the desktop to copy it; it may be waiting for our disk. */
        ext4_yield();
        /* Dormir, e não só ceder a CPU: quem escreve pode ser a syscall de um
         * script, e o desktop em outra CPU precisa do kernel lock. */
        task_sleep_one_tick();
    }
    if (pacman_job_slot < 0) return;
    pacman_job_output[pacman_job_head % PACMAN_JOB_OUTPUT] = c;
    __atomic_store_n(&pacman_job_head, pacman_job_head + 1, __ATOMIC_RELEASE);
}

int pacman_job_owns(int slot)
{
    return pacman_job_task && slot >= 0 && pacman_job_slot == slot;
}

/* Stops showing the job's output (its terminal closed or the desktop ended). */
void pacman_job_detach(void)
{
    if (!pacman_job_task) return;
    pacman_job_slot = -1;
    pacman_job_cancel = 1;
    pacman_job_tail = pacman_job_head;
}

/* Desktop side: copies the job's output into its terminal and, once the job
 * ended, gives that terminal its prompt back. */
void pacman_job_drain(void){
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

extern int maios_poll_keyboard_interrupt(void);
extern void maios_clear_keyboard_interrupt(void);

static volatile uint8_t pacman_script_running;

/* A primeira vez cancela downloads e o script em execução; as outras, só o script. */
void pacman_job_interrupt(void)
{
    if (pacman_job_cancel && !pacman_script_running) return;
    print(pacman_job_cancel ? "^C\n" : "^C (cancelando o pacman...)\n");
    pacman_job_cancel = 1;
    scheduler_critical_enter();
    if (pacman_script_running) linux_tty_interrupt();
    scheduler_critical_leave();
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

/* pacman -U: as dependências não são resolvidas, só listadas. */
static void print_declared_dependencies(void)
{
    size_t dependency_count = archpkg_dependency_count();
    if (dependency_count) print("Dependencias declaradas no .PKGINFO:\n");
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

static uint8_t pacman_list_dependencies;

static void report_package_start(const char *name, int removing, size_t position, size_t total)
{
    put_char('('); print_u32((uint32_t)position); put_char('/'); print_u32((uint32_t)total); print(") ");
    print(removing ? "removendo " : "instalando "); print(name); print("...\n");
}

static void report_package_installed(const char *name, const char *version)
{
    print("Pacote instalado: "); print(name); put_char(' '); print(version); put_char('\n');
    if (pacman_list_dependencies) print_declared_dependencies();
}

/* Reserva a sessão Linux, esperando o programa que a estiver usando. */
static int wait_linux_session(void)
{
    int told = 0;
    while (background_ssh_running || gui_firefox_pending || !linux_session_begin()) {
        if (!told) print(":: Esperando outro programa Linux terminar para rodar o script (Ctrl+C pula)...\n");
        told = 1;
        if (maios_poll_keyboard_interrupt()) {
            if (!pacman_job_current()) maios_clear_keyboard_interrupt();
            return 0;
        }
        task_sleep_one_tick();
    }
    return 1;
}

/* Os scripts da transação. No desktop a saída vai para o terminal do pacman, e o
 * teclado e a tela continuam com o desktop. */
static int run_transaction_script(const char *path)
{
    static const char shell[] = "/usr/bin/bash";
    uint32_t inode;
    if (!ext4_inode_number(shell, &inode)) {
        print("aviso: script nao executado: falta o pacote bash\n");
        return -1;
    }
    if (!wait_linux_session()) { print("aviso: script nao executado\n"); return -1; }
    const char *arguments[] = {shell, path};
    int job = pacman_job_current();
    if (job) linux_console_capture = pacman_job_put;
    pacman_script_running = 1;
    int status = run_linux_program(arguments, 2);
    pacman_script_running = 0;
    if (job) linux_console_capture = 0;
    else if (cursor_x) put_char('\n');
    linux_session_end();
    if (status < 0) print("erro: nao foi possivel executar /usr/bin/bash\n");
    return status;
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
    else print("desconhecida");
    put_char('.');put_char('\n');
}

/* Os scripts precisam da sessão Linux. A tarefa do desktop pode esperar por ela;
 * no modo texto não haveria como digitar ssh-stop enquanto isso. */
static int pacman_scripts_blocked(void)
{
    if (pacman_job_current() || !background_ssh_running) return 0;
    print("Use ssh-stop antes: os scripts dos pacotes nao rodam junto com o servidor SSH.\n");
    return 1;
}

/* Executa a transação preparada e relata a falha. */
static int pacman_commit(void)
{
    if (pacman_scripts_blocked()) return 0;
    archpkg_set_progress_callback(report_arch_extract_progress);
    int ok = transaction_commit();
    archpkg_set_progress_callback(0);
    if (ok) return 1;
    int error = transaction_last_error();
    print("erro: falha na transacao: ");
    if (error == TRANSACTION_ERROR_HOOK) print("um hook a cancelou; nada foi alterado");
    else {
        print(transaction_failed_package()); print(": ");
        if (error == TRANSACTION_ERROR_EXTRACT) {
            print("extracao do pacote ("); print_archpkg_error_detail(); put_char(')');
        }
        else if (error == TRANSACTION_ERROR_PACKAGE_INFO) print("leitura dos metadados .PKGINFO");
        else if (error == TRANSACTION_ERROR_REGISTER) print("registro do pacote na base local");
        else if (error == TRANSACTION_ERROR_REMOVE_OLD) print("remocao dos arquivos da versao anterior");
        else print("remocao do pacote");
    }
    put_char('\n');
    return 0;
}

static int ends_with(const char *text, const char *suffix)
{
    size_t length = str_length(text), end = str_length(suffix);
    return length >= end && streq(text + length - end, suffix);
}

static int install_maios_package(const char *archive)
{
    int result = pacman_install_local(archive);
    if (result == 1) print("Pacote maiOS instalado e registrado na base local.\n");
    else if (result == -2) print("O pacote ja esta instalado.\n");
    else if (result == -3) print("O arquivo de destino ja existe em /apps.\n");
    else print("Falha ao instalar. Use .mpk, .pkg.tar ou .pkg.tar.zst.\n");
    return result == 1;
}

static void install_package_archives(char **archives, size_t count)
{
    for (size_t i = 0; i < count; ++i) {
        if (!ends_with(archives[i], ".pkg.tar.zst") && !ends_with(archives[i], ".pkg.tar")) {
            if (!install_maios_package(archives[i])) return;
        } else if (!transaction_install(0, archives[i], 0)) {
            print("Caminho longo demais ou pacotes demais.\n");
            return;
        }
    }
    if (!transaction_count()) return;
    pacman_list_dependencies = 1;
    (void)pacman_commit();
    pacman_list_dependencies = 0;
}

static void pacman_usage(void)
{
    print("Uso: pacman OPERACAO [ALVOS...]\n"
          "  -Q [NOME] | -Qq | -Qi NOME | -Ql NOME | -Qo CAMINHO | -Qu\n"
          "  -S NOME... | -Ss TERMO... | -Si NOME... | -Sy | -Syu | -Su | -Sc | -Scc\n"
          "  -U ARQUIVO... | -R NOME... | -Rdd NOME... | -V\n"
          "  --noscriptlet: nao roda os scripts .INSTALL dos pacotes\n");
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

/* Com list_only só mostra; senão põe as atualizações na transação. 0 se falhou. */
static int pacman_upgrade_system(int list_only)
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
        return 0;
    }
    if (count == 0) { print(list_only ? "Nenhuma atualizacao disponivel.\n" : " nada para fazer\n"); return 1; }
    size_t shown = (size_t)count < sizeof(updates) / sizeof(updates[0]) ?
                   (size_t)count : sizeof(updates) / sizeof(updates[0]);
    uint32_t total = 0;
    for (size_t i = 0; i < shown; ++i) {
        print(updates[i].name); put_char(' '); print(updates[i].local_version);
        print(" -> "); print(updates[i].remote_version); put_char('\n');
        total += updates[i].download_size;
    }
    if (list_only) return 1;
    print("Pacotes ("); print_u32((uint32_t)count); print(")  Tamanho total do download: ");
    pacman_print_size(total); put_char('\n');
    if (archrepo_prepare_upgrades(updates, shown, report_arch_download)) return 1;
    if (net_https_last_error() != NET_HTTPS_ERROR_NONE) print_https_failure();
    report_arch_install_error();
    print("Falha ao baixar as atualizacoes; nada foi alterado.\n");
    return 0;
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
        int repeated = 0;
        for (size_t o = 0; o < t; ++o) if (streq(targets[o], targets[t])) repeated = 1;
        if (!repeated) (void)transaction_remove(targets[t]);
    }
    return pacman_commit();
}

static void pacman_command(char *arguments)
{
    char *cursor = arguments;
    char *operation = next_argument(&cursor);
    char *targets[32];
    size_t target_count = 0;
    int skip_scriptlets = 0;
    for (char *argument = next_argument(&cursor); argument; argument = next_argument(&cursor)) {
        if (streq(argument, "--noconfirm") || streq(argument, "--needed")) continue;
        if (streq(argument, "--noscriptlet")) { skip_scriptlets = 1; continue; }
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
    const transaction_ui_t interface = { print, run_transaction_script, report_package_start,
                                         report_package_installed, skip_scriptlets };
    transaction_begin(&interface);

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
        install_package_archives(targets, target_count);
    } else if (streq(operation, "-Sc") || streq(operation, "-Scc")) {
        unsigned kept = 0;
        int removed = pacman_clean_cache(streq(operation, "-Scc"), &kept);
        if (removed < 0) { print("Erro ao limpar /var/cache/pacman/pkg.\n"); return; }
        print("Arquivos removidos do cache: "); print_u32((uint32_t)removed);
        if (kept) { print(" (mantidos "); print_u32(kept); print(" das versoes instaladas)"); }
        put_char('\n');
    } else if (streq(operation, "-Qu") || (operation[1] == 'S' && operation[0] == '-')) {
        if (!network_stack_ready) { print("Rede indisponivel; use pacman -U com arquivos locais.\n"); return; }
        if (streq(operation, "-Qu")) { (void)pacman_upgrade_system(1); return; }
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
        if ((upgrade || target_count) && pacman_scripts_blocked()) return;
        archrepo_begin();
        if (upgrade && !pacman_upgrade_system(0)) return;
        if (!target_count) {
            if (!refresh && !upgrade) print("Uso: pacman -S PACOTE [PACOTE ...]\n");
            if (transaction_count()) (void)pacman_commit();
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
            if (!archrepo_prepare(name, report_arch_download)) {
                if (archrepo_last_error() != ARCHREPO_ERROR_CACHE &&
                    net_https_last_error() != NET_HTTPS_ERROR_NONE) print_https_failure();
                report_arch_install_error();
                print("Falha ao baixar ou resolver dependencias: ");
                print(name); print("; nada foi instalado.\n");
                return;
            }
        }
        if (transaction_count()) (void)pacman_commit();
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

static void command_pacman(char *command)
{
    if (pacman_job_task) print("O pacman ja esta em execucao em outro terminal; aguarde.\n");
    else if (gui_desktop_active && task_current_id() == 0 && gui_terminal_current >= 0)
        pacman_job_start(command + 6);
    else pacman_command(command + 6);
}

const shell_command_t pacman_commands[] = {
    {"pacman", command_pacman, 0},
    {"pacman ", command_pacman, 0},
    {0, 0, 0}
};
