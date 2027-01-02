#ifndef MAIOS_LINUX_SIGNAL_H
#define MAIOS_LINUX_SIGNAL_H

#include <stdint.h>

/* Sinais POSIX da camada Linux: ações por processo, máscara e pilha alternativa
 * por thread, filas de pendentes e o quadro rt_sigframe de x86-64.
 *
 * Quem envia só enfileira o sinal e acorda a thread. A entrega acontece na
 * própria thread, quando ela volta ao modo usuário: no fim de uma syscall, no
 * tick do escalonador (ou no IPI que linux_signal_send_* manda) ou numa
 * exceção da CPU. Tudo aqui roda com o kernel lock. */

#define LINUX_SIGHUP 1u
#define LINUX_SIGINT 2u
#define LINUX_SIGQUIT 3u
#define LINUX_SIGILL 4u
#define LINUX_SIGTRAP 5u
#define LINUX_SIGBUS 7u
#define LINUX_SIGFPE 8u
#define LINUX_SIGKILL 9u
#define LINUX_SIGSEGV 11u
#define LINUX_SIGPIPE 13u
#define LINUX_SIGALRM 14u
#define LINUX_SIGCHLD 17u
#define LINUX_SIGCONT 18u
#define LINUX_SIGSTOP 19u
#define LINUX_SIGTSTP 20u
#define LINUX_SIGTTIN 21u
#define LINUX_SIGTTOU 22u
#define LINUX_SIGWINCH 28u

/* Resultado interno de uma syscall interrompida por sinal: vira -EINTR, ou a
 * syscall recomeça (SA_RESTART, ou nenhum handler rodou). Só pode ser devolvido
 * quando linux_signal_interrupted() é verdadeiro e nada foi feito ainda. */
#define LINUX_ERESTARTSYS 512
#define LINUX_EINTR 4

/* Campos de siginfo_t que variam com a origem do sinal. */
typedef struct {
    int32_t code;       /* SI_USER, SI_TIMER, CLD_EXITED, SEGV_MAPERR... */
    int32_t pid;        /* remetente, filho ou id do timer */
    int32_t status;     /* SIGCHLD: código de saída ou sinal */
    uint64_t value;     /* sigval, ou o endereço da falha */
} linux_siginfo_t;

/* Contexto de usuário que a entrega altera. registers tem a ordem dos pushes
 * de boot.s (0 = r15 ... 14 = rax); fpu é uma área fxsave alinhada em 16. */
typedef struct {
    uint64_t *registers;
    uint64_t rip, rflags, rsp;
    uint8_t *fpu;
    uint64_t trap, error, address; /* só em exceções da CPU */
} linux_user_context_t;

enum { LINUX_DELIVER_NONE, LINUX_DELIVER_HANDLER, LINUX_DELIVER_FATAL };

/* Ciclo de vida. */
void linux_signal_start(unsigned int task); /* programa iniciado pelo kernel */
void linux_signal_fork(unsigned int parent, unsigned int child, int clear_handlers);
void linux_signal_clone_thread(unsigned int parent, unsigned int child);
void linux_signal_exec(void);
void linux_signal_task_exit(unsigned int task);
void linux_signal_process_exit(uint32_t pid);

/* Envio: 0, ou -EAGAIN com a fila de sinais de tempo real cheia. */
int linux_signal_send_process(uint32_t pid, uint32_t number, const linux_siginfo_t *info);
int linux_signal_send_thread(unsigned int task, uint32_t number, const linux_siginfo_t *info);
/* A ação do processo para SIGCHLD dispensa o wait (SIG_IGN ou SA_NOCLDWAIT)? */
int linux_signal_reaps_children(uint32_t pid);
/* O processo quer SIGCHLD quando um filho para ou continua (sem SA_NOCLDSTOP)? */
int linux_signal_wants_stops(uint32_t pid);
/* Parado por SIGSTOP, SIGTSTP, SIGTTIN ou SIGTTOU, à espera de SIGCONT. */
int linux_signal_stopped(uint32_t pid);
/* Para /proc: pendentes da thread e do processo, bloqueados, ignorados e com handler. */
void linux_signal_masks(uint32_t pid, unsigned int task, uint64_t masks[5]);
/* A thread atual bloqueia ou ignora o sinal? */
int linux_signal_refused(uint32_t number);

/* A tarefa tem algo a entregar? Barato e sem o kernel lock (stubs de boot.s). */
int linux_signal_work(void);
/* A espera atual deve terminar por causa de um sinal que não é ignorado? Se o
 * sinal só para o processo, a thread dorme aqui dentro até SIGCONT e a espera
 * continua, como no Linux: não chamar com o fs lock nem em seção crítica. */
int linux_signal_interrupted(void);
/* O mesmo sem parar aqui, para quem perderia um task_wake_key (futex). */
int linux_signal_ready(void);

/* Entrega os sinais pendentes montando os quadros na pilha do usuário. Numa
 * syscall, result aponta para o retorno dela e number é o seu número; numa
 * interrupção, result é 0. FATAL: *fatal recebe o sinal que mata o processo. */
int linux_signal_deliver(linux_user_context_t *context, int64_t *result,
                         uint64_t number, uint32_t *fatal);
/* Sinal síncrono (exceção da CPU): entrega já ou, se estiver bloqueado,
 * ignorado ou sem handler, FATAL. */
int linux_signal_force(linux_user_context_t *context, uint32_t number,
                       const linux_siginfo_t *info);
/* rt_sigreturn: 0 se o quadro na pilha for inválido (o processo morre). */
int linux_signal_return(linux_user_context_t *context);

/* Máscara temporária de ppoll/pselect6/epoll_pwait/rt_sigsuspend: vale até o
 * fim da syscall, e o handler que rodar devolve a original. */
int64_t linux_signal_temporary_mask(uint64_t user_mask, uint64_t size);

int64_t linux_signal_action(uint64_t number, uint64_t user_new, uint64_t user_old, uint64_t size);
int64_t linux_signal_mask(uint64_t how, uint64_t user_new, uint64_t user_old, uint64_t size);
int64_t linux_signal_pending_set(uint64_t user_set, uint64_t size);
int64_t linux_signal_altstack(uint64_t user_new, uint64_t user_old, uint64_t stack_pointer);
/* deadline em ticks; 0 não espera e UINT64_MAX espera para sempre. */
int64_t linux_signal_wait(uint64_t user_set, uint64_t user_info, uint64_t deadline, uint64_t size);

/* signalfd: tira da fila um sinal de set pendente para a thread atual e o
 * descreve como struct signalfd_siginfo; 0 se não há nenhum. */
#define LINUX_SIGNALFD_RECORD 128u
int linux_signal_take(uint64_t set, uint8_t record[LINUX_SIGNALFD_RECORD]);
int linux_signal_waiting(uint64_t set);

/* Fornecidos por linux_compat.c. */
uint32_t linux_task_pid(unsigned int task);      /* 0: não é uma thread viva */
/* O processo parou (number é o sinal) ou continuou (0): avisa o pai. */
void linux_process_job_event(uint32_t pid, uint32_t number);

#endif
