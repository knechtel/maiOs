#ifndef MAIOS_LINUX_PROC_H
#define MAIOS_LINUX_PROC_H

#include <stddef.h>
#include <stdint.h>

/* /proc e o pedaço de /sys que lista as CPUs: arquivos gerados na leitura.
 *
 * linux_fs.c resolve os caminhos e cuida dos descritores; aqui cada nó é um
 * número (0: nenhum) com o tipo, o processo e a thread ou o descritor. Nada fica
 * guardado: um nó de um processo que acabou deixa de existir. Tudo roda com o
 * kernel lock. */

typedef struct {
    uint16_t mode; /* com o tipo do arquivo */
    uint32_t links;
} linux_proc_info_t;

/* Recebe o texto gerado, em pedaços. 0 interrompe (sem memória). */
typedef int (*linux_proc_sink_t)(void *context, const char *text, size_t length);

/* Raiz de /proc ou de /sys; 0 se o caminho não é nenhum dos dois. */
uint32_t linux_proc_mount(const char *path);
int linux_proc_is_sysfs(uint32_t node);
uint32_t linux_proc_lookup(uint32_t directory, const char *name);
/* Próximo nome do diretório a partir de *position ("." e ".." incluídos): 1, ou 0
 * no fim. */
int linux_proc_child(uint32_t directory, uint32_t *position, char name[32], uint32_t *node);
int linux_proc_info(uint32_t node, linux_proc_info_t *info); /* 0: não existe mais */
/* Gera o conteúdo: 0 ou -errno. */
int linux_proc_generate(uint32_t node, linux_proc_sink_t sink, void *context);
/* Destino de um link: tamanho ou -errno. */
int64_t linux_proc_readlink(uint32_t node, char *target, size_t capacity);
int64_t linux_proc_write(uint32_t node, const char *text, size_t length);

/* Ciclo de vida, chamado por linux_compat.c e linux_elf.c. */
void linux_proc_reset(unsigned int root_task);
void linux_proc_task_started(unsigned int parent, unsigned int child, int process);
/* A tarefa executou um programa: nome (sem o diretório) e argumentos. */
void linux_proc_exec(unsigned int task, const char *path, const char *const *arguments, size_t count);
#define LINUX_TASK_NAME 16u
const char *linux_proc_task_name(unsigned int task);
void linux_proc_set_task_name(unsigned int task, const char *name);
/* A cada tick, para a carga média. */
void linux_proc_tick(uint64_t now);
/* Carga média de 1, 5 e 15 minutos, em 1/2048. */
#define LINUX_LOAD_SHIFT 11u
void linux_proc_load(uint32_t load[3]);

/* Fornecidos por linux_compat.c. */
typedef struct {
    uint32_t parent, threads, exit_status;
    uint32_t cpu_ticks, children_ticks;
    unsigned int task; /* a principal, ou outra viva se ela saiu */
    uint8_t exited;
} linux_process_info_t;
int linux_process_info(uint32_t pid, linux_process_info_t *info);
/* A tarefa da thread tid do processo, ou MAIOS_TASK_LIMIT. */
unsigned int linux_thread_task(uint32_t pid, uint32_t tid);
/* Número da thread que a tarefa tem dentro do processo pid; 0: não é dele. */
uint32_t linux_thread_id(uint32_t pid, unsigned int task);
/* Descreve um descritor do grupo de arquivos, como em /proc/PID/fd. 0: fechado. */
int linux_fd_describe(unsigned int group, unsigned int fd, char *text, size_t capacity);
#define LINUX_FD_NUMBERS 1024u

#endif
