/* Comando pacman, inclusive como tarefa do desktop. */
#include "archpkg.h"
#include "archrepo.h"
#include "console.h"
#include "fslock.h"
#include "gui.h"
#include "net.h"
#include "pacman.h"
#include "scheduler.h"
#include "shell.h"
#include "system.h"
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
        task_yield();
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
