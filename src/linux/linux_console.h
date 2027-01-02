#ifndef MAIOS_LINUX_CONSOLE_H
#define MAIOS_LINUX_CONSOLE_H

#include <stddef.h>
#include <stdint.h>

/* Consoles dos programas Linux: cada terminal do desktop tem o seu, com tela,
 * modo, entrada e grupo em primeiro plano próprios. O 0 é o do modo texto e os
 * outros são os das janelas. Para os programas, o console n é /dev/tty(n+1).
 *
 * A interface (src/ui) entrega as teclas com linux_console_input() e desenha o
 * que os programas escrevem; aqui fica a disciplina de linha. Tudo com o kernel
 * lock, em seção crítica. */

enum {
    LINUX_CONSOLES = 11,
    /* Programas sem terminal: a saída some ou, no CAPTURE, vai para o pacman. */
    LINUX_CONSOLE_CAPTURE = 0xfd, LINUX_CONSOLE_SSH = 0xfe, LINUX_CONSOLE_NONE = 0xff
};

/* Bytes que ainda cabem na entrada. */
size_t linux_console_room(unsigned int console);
/* Bytes digitados: com ISIG, Ctrl+C, Ctrl+\ e Ctrl+Z viram sinais, e isso é
 * verdade mesmo com a entrada cheia. */
void linux_console_input(unsigned int console, const uint8_t *text, size_t length);
/* Resposta do terminal a uma pergunta do programa: nunca vira sinal. */
void linux_console_reply(unsigned int console, const char *text, size_t length);
/* Tira um byte que nenhum programa leu, ou -1. */
int linux_console_take(unsigned int console);
/* Um programa novo encontra o terminal no modo normal e sem entrada. */
void linux_console_restart(unsigned int console);
/* A grade mudou de tamanho: SIGWINCH para o grupo em primeiro plano. */
void linux_console_resized(unsigned int console);
/* A janela fechou: SIGHUP para a sessão. */
void linux_console_hangup(unsigned int console);

/* Console da tarefa, ou LINUX_CONSOLE_NONE se ela não é de um programa. */
unsigned int linux_task_console(unsigned int task);

/* ---- Programas (linux_elf.c e linux_compat.c) ---- */

typedef struct {
    const char *const *arguments;
    size_t argument_count;
    const void *image;  /* programa embutido no kernel; 0: o arquivo arguments[0] */
    size_t image_size;
    uint8_t console;
    uint8_t owner;      /* LINUX_OWNER_*: herdado pelos filhos */
} linux_launch_t;

/* Cria um processo, líder de uma sessão nova com o console pedido, no diretório
 * atual de quem chama. Devolve o pid ou -errno. Quem iniciou precisa recolhê-lo
 * com linux_launch_wait() ou linux_launch_poll(). */
int64_t linux_launch(const linux_launch_t *launch);
int linux_launch_script(void); /* o último era um script: o erro é do interpretador */
/* Espera até o prazo (em ticks): 1 e o código de saída (128 + sinal), ou 0. */
int linux_launch_wait(uint32_t pid, uint64_t deadline, int *status);
int linux_launch_poll(uint32_t pid, int *status);
/* Ninguém vai recolhê-lo: some sozinho quando acabar. */
void linux_launch_forget(uint32_t pid);
/* Sinal para o programa iniciado e o grupo dele. */
void linux_launch_signal(uint32_t pid, uint32_t number);
/* Quem iniciou o programa, para achar todos os processos dele no fim. */
enum { LINUX_OWNER_NONE, LINUX_OWNER_SSH, LINUX_OWNER_NETSURF, LINUX_OWNER_FIREFOX };
unsigned int linux_task_owner(unsigned int task);
void linux_owner_kill(unsigned int owner); /* SIGKILL */
/* Console dos processos de um grupo de arquivos (para linux_fs.c). */
unsigned int linux_group_console(unsigned int group);

/* ---- Fornecidos pela interface ---- */

void maios_console_write(unsigned int console, const char *text, size_t length);
void maios_console_size(unsigned int console, unsigned short *rows, unsigned short *cols);

#endif
