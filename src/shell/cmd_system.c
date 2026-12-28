/* Comandos do sistema: help, about, tasks, halt, reboot... */
#include "console.h"
#include "fslock.h"
#include "gui.h"
#include "io.h"
#include "linux_fs.h"
#include "scheduler.h"
#include "shell.h"
#include "system.h"

static volatile unsigned int parallel_finished;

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

/* Antes de parar a máquina. Fica com o fs lock: nenhuma outra tarefa escreve
 * depois do sync. Se a máquina não parar, quem chamou o solta. */
int sync_and_hold_disk(void)
{
    fs_lock_enter();
    int ok = linux_fs_sync();
    if (!ext4_shutdown()) ok = 0;
    if (!ok) print("Aviso: falha ao gravar no disco; dados recentes podem ter se perdido.\n");
    return ok;
}

void reboot(void)
{
    (void)sync_and_hold_disk();
    __asm__ volatile ("cli");
    while (inb(0x64) & 0x02) { }
    outb(0x64, 0xFE);
    for (;;) __asm__ volatile ("hlt");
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

static void command_logout(char *command)
{
    (void)command;
    local_session_active = 0;
}

static void command_win(char *command)
{
    (void)command;
    win_desktop();
}

static void command_help(char *command)
{
    (void)command;
    show_help();
}

static void command_date(char *command)
{
    (void)command;
    show_date_time();
}

static void command_tasks(char *command)
{
    (void)command;
    print("Tarefas ativas: "); print_u32(task_count()); put_char('\n');
    if (background_python_state == 1) print("Python em segundo plano: ativo.\n");
}

static void command_parallel(char *command)
{
    (void)command;
    parallel_finished = 0;
    if (task_create(parallel_worker, (void *)(uintptr_t)0) < 0 ||
        task_create(parallel_worker, (void *)(uintptr_t)1) < 0) {
        print("Nao foi possivel criar as tarefas.\n");
    } else {
        print("Duas tarefas concorrentes iniciadas...\n");
        while (parallel_finished < 2) task_yield();
        print("Tarefas concluidas.\n");
    }
}

static void command_clear(char *command)
{
    (void)command;
    clear_screen();
}

static void command_echo(char *command)
{
    print(command + 5);
    put_char('\n');
}

static void command_echo_plain(char *command)
{
    (void)command;
    put_char('\n');
}

static void command_about(char *command)
{
    (void)command;
    print("maiOs - kernel experimental x86_64\nExecutando em long mode.\n");
    print_cpu_summary();
}

static void command_halt(char *command)
{
    (void)command;
    (void)sync_and_hold_disk();
    print("Sistema parado. Reinicie a maquina para continuar.\n");
    for (;;) __asm__ volatile ("cli; hlt");
}

static void command_reboot(char *command)
{
    (void)command;
    print("Reiniciando...\n");
    reboot();
}

const shell_command_t system_commands[] = {
    {"logout", command_logout, 0},
    {"win", command_win, 0},
    {"help", command_help, 0},
    {"date", command_date, 0},
    {"time", command_date, 0},
    {"tasks", command_tasks, 0},
    {"parallel", command_parallel, 0},
    {"clear", command_clear, 0},
    {"echo ", command_echo, 0},
    {"echo", command_echo_plain, 0},
    {"about", command_about, 0},
    {"halt", command_halt, 0},
    {"reboot", command_reboot, 0},
    {0, 0, 0}
};
