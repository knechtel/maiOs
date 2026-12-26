/* Comandos de arquivos: ls, cat, write, mkdir, rm, mv, vi, run... */
#include "console.h"
#include "gui.h"
#include "shell.h"
#include "system.h"

static uint8_t interactive_write_buffer[64u * 1024u];

static void write_interactive(const char *name);

int create_directory(const char *name)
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

static void command_vi(char *command)
{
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
}

static void command_run(char *command)
{
    if (!disk_ready) print("Disco indisponivel.\n");
    else if (!command[4]) print("Uso: run EXECUTAVEL [ARGUMENTOS...]\n");
    else run_linux_file(command + 4, "Executavel nao encontrado.\n");
}

static void command_mkdir(char *command)
{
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
}

static void command_rm(char *command)
{
    const char *name=command+3;
    if(!disk_ready)print("Disco indisponivel.\n");
    else if(!valid_file_name(name))print("Uso: rm NOME (apaga um arquivo no diretorio atual).\n");
    else if(ext4_unlink(name))print("Arquivo apagado.\n");
    else print("rm: arquivo nao encontrado ou nao pode ser apagado.\n");
}

static void command_delete(char *command)
{
    const char *name=command+7;
    if(!disk_ready)print("Disco indisponivel.\n");
    else if(!valid_file_name(name))print("Uso: delete NOME (apaga o diretorio e todo seu conteudo no diretorio atual).\n");
    else if(ext4_delete(name))print("Diretorio e conteudo apagados.\n");
    else print("delete: diretorio nao encontrado ou erro ao apagar seu conteudo.\n");
}

static void command_mv(char *command)
{
    char *cursor=command+3,*old_name=next_argument(&cursor),*new_name=next_argument(&cursor);
    if(!disk_ready)print("Disco indisponivel.\n");
    else if(!old_name||!new_name||next_argument(&cursor)||!valid_file_name(old_name)||!valid_file_name(new_name))
        print("Uso: mv NOME_ATUAL NOVO_NOME (arquivos no diretorio atual).\n");
    else if(ext4_rename(old_name,new_name))print("Arquivo renomeado.\n");
    else print("mv: arquivo nao encontrado, destino existente ou erro no disco.\n");
}

static void command_rmdir(char *command)
{
    const char *name=command+6;
    if(!disk_ready)print("Disco indisponivel.\n");
    else if(!valid_file_name(name))print("Uso: rmdir NOME (apaga um diretorio vazio no diretorio atual).\n");
    else if(ext4_rmdir(name))print("Diretorio apagado.\n");
    else print("rmdir: diretorio nao encontrado, nao vazio ou erro no disco.\n");
}

static void command_touch(char *command)
{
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
}

static void command_ls(char *command)
{
    (void)command;
    if (disk_ready) list_files();
    else print("Disco ext4 indisponivel ou formato nao suportado.\n");
}

static void command_write(char *command)
{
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
}

static void command_cat(char *command)
{
    if (!disk_ready) print("Disco indisponivel.\n");
    else show_file(command + 4);
}

static void command_cd(char *command)
{
    if (!disk_ready) print("Disco indisponivel.\n");
    else if (!ext4_chdir(command + 3)) print("Diretorio nao encontrado ou caminho profundo demais.\n");
}

static void command_pwd(char *command)
{
    (void)command;
    char path[1100];
    if (disk_ready && ext4_pwd(path, sizeof(path))) { print(path); put_char('\n'); }
    else print("Disco indisponivel.\n");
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

const shell_command_t files_commands[] = {
    {"vi", command_vi, 0},
    {"vi ", command_vi, 0},
    {"run ", command_run, 0},
    {"run", 0, "Uso: run EXECUTAVEL [ARGUMENTOS...]\n"},
    {"mkdir ", command_mkdir, 0},
    {"mkdir", 0, "Uso: mkdir NOME (nome simples, maximo 63 caracteres).\n"},
    {"rm ", command_rm, 0},
    {"rm", 0, "Uso: rm NOME (apaga um arquivo no diretorio atual).\n"},
    {"delete ", command_delete, 0},
    {"delete", 0, "Uso: delete NOME (apaga o diretorio e todo seu conteudo no diretorio atual).\n"},
    {"mv ", command_mv, 0},
    {"mv", 0, "Uso: mv NOME_ATUAL NOVO_NOME (arquivos no diretorio atual).\n"},
    {"rmdir ", command_rmdir, 0},
    {"rmdir", 0, "Uso: rmdir NOME (apaga um diretorio vazio no diretorio atual).\n"},
    {"touch ", command_touch, 0},
    {"touch", 0, "Uso: touch NOME (cria um arquivo vazio no diretorio atual).\n"},
    {"ls", command_ls, 0},
    {"write ", command_write, 0},
    {"cat ", command_cat, 0},
    {"cd ", command_cd, 0},
    {"cd", 0, "Uso: cd CAMINHO (use / para raiz e .. para voltar).\n"},
    {"pwd", command_pwd, 0},
    {0, 0, 0}
};
