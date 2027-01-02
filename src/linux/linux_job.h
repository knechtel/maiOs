#ifndef MAIOS_LINUX_JOB_H
#define MAIOS_LINUX_JOB_H

#include <stdint.h>
#include "linux_console.h"
#include "linux_signal.h"

/* Sessões, grupos de processos e o terminal de controle de cada sessão.
 *
 * Um processo tem o terminal t como terminal de controle quando t.session é a
 * sua sessão. Cada programa que o maiOS inicia é líder de uma sessão nova e já
 * nasce com o console dele. Tudo aqui roda com o kernel lock. */

typedef struct {
    uint32_t session;    /* 0: não é terminal de controle de ninguém */
    uint32_t foreground; /* grupo que recebe Ctrl+C e pode ler */
} linux_tty_t;
/* O último console é o dos programas sem terminal: nunca controla uma sessão. */
enum { LINUX_PTYS = 16 };
extern linux_tty_t linux_console_ttys[LINUX_CONSOLES + 1], linux_pty_ttys[LINUX_PTYS];
/* st_rdev de /dev/tty1 (4:1) e de /dev/pts/0 (136:0); os outros vêm em seguida. */
#define LINUX_CONSOLE_DEVICE 0x401u
#define LINUX_PTY_DEVICE 0x8800u
uint32_t linux_tty_device(const linux_tty_t *tty);
/* O terminal de controle de uma sessão, ou 0. */
linux_tty_t *linux_session_tty(uint32_t session);

/* Ciclo de vida. pid é um programa do kernel, que fica com o terminal tty (ou 0). */
void linux_job_start(uint32_t pid, linux_tty_t *tty);
void linux_job_fork(uint32_t parent, uint32_t child);
void linux_job_exec(uint32_t pid);
/* pid acabou de sair e ainda consta como pai dos filhos: SIGHUP para quem
 * perde o terminal e para os grupos parados que ficam órfãos. */
void linux_job_exit(uint32_t pid);
void linux_job_reap(uint32_t pid);
/* Impede que um pid novo repita o número de um grupo ou sessão em uso. */
void linux_job_hold_ids(void);

uint32_t linux_job_group(uint32_t pid);
/* Nenhum membro tem um pai na mesma sessão e fora do grupo: ninguém poderia
 * continuar o grupo, então Ctrl+Z e afins não o param. */
int linux_job_orphaned(uint32_t group);
/* Sinal para o grupo (number 0 só confere): 0, ou -ESRCH se ele não existe. */
int64_t linux_job_signal(uint32_t group, uint32_t number, const linux_siginfo_t *info);

int64_t linux_setpgid(uint64_t pid, uint64_t group);
int64_t linux_getpgid(uint64_t pid);
int64_t linux_getsid(uint64_t pid);
int64_t linux_setsid(void);

/* O terminal de controle do processo atual, ou 0. */
linux_tty_t *linux_tty_current(void);
/* Um líder de sessão sem terminal que abre um livre fica com ele. */
void linux_tty_opened(linux_tty_t *tty);
/* Uso do terminal por um grupo em segundo plano: number é SIGTTIN (ler) ou
 * SIGTTOU (configurar). 0: pode usar; negativo: resultado da syscall. */
int64_t linux_tty_access(const linux_tty_t *tty, uint32_t number);
/* O outro lado do terminal sumiu: SIGHUP para o líder da sessão. O grupo em
 * primeiro plano recebe o dele quando o líder sai, como no Linux. */
void linux_tty_hangup(linux_tty_t *tty);
/* TIOCSCTTY, TIOCNOTTY, TIOCGPGRP, TIOCSPGRP e TIOCGSID; 1: não é um deles. */
int64_t linux_tty_job_ioctl(linux_tty_t *tty, int master, uint64_t request, uint64_t argument);

/* Fornecidos por linux_compat.c. O terminal do console do processo atual: */
linux_tty_t *linux_process_tty(void);
int linux_process_exists(uint64_t pid); /* vivo, ou encerrado à espera do wait */
int linux_process_alive(uint32_t pid);
uint32_t linux_process_parent(uint32_t pid); /* 0: nenhum */

#endif
