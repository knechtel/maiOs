/* Terminal: utilitários de texto, execução de programas e comandos. */
#ifndef MAIOS_SHELL_H
#define MAIOS_SHELL_H

#include <stddef.h>
#include <stdint.h>
#include "linux_console.h"

#define INPUT_SIZE 1100

typedef struct {
    uint8_t block[1024];
    uint16_t used;
    uint32_t block_index;
    uint32_t total;
    uint8_t failed;
} https_file_writer_t;

/* Um comando do terminal. NAME terminado em espaço casa com o comando seguido
   de argumentos; sem espaço, só com o comando sozinho. RUN recebe a linha
   inteira; se for nulo, USAGE é impresso. */
typedef struct {
    const char *name;
    void (*run)(char *command);
    const char *usage;
} shell_command_t;

extern const shell_command_t system_commands[], files_commands[], python_commands[], net_commands[];
extern const shell_command_t https_commands[], git_commands[], pacman_commands[], ssh_commands[];

/* text.c */
void print_hex_byte(uint8_t value);
void print_u32(uint32_t value);
size_t str_length(const char *text);
void print_ipv4(uint32_t address);
int parse_ipv4(const char *text,uint32_t *address);
int parse_port(const char *text,uint16_t *port);
int valid_file_name(const char *name);
int streq(const char *left, const char *right);
int starts_with(const char *text, const char *prefix);
char *next_argument(char **cursor);

/* cmd_ssh.c */
extern volatile int background_ssh_running;
int maios_background_ssh_context(void);

/* cmd_python.c */
extern volatile uint8_t background_python_state;
int maios_background_server_active(void);
void reap_background_python(void);

/* cmd_pacman.c */
extern volatile uint8_t pacman_job_cancel;
int pacman_job_current(void);
void pacman_job_put(char c);
int pacman_job_owns(int slot);
void pacman_job_detach(void);
void pacman_job_drain(void);
void pacman_job_interrupt(void); /* Ctrl+C no terminal dele */

/* cmd_https.c */
void print_https_failure(void);
int parse_https_target(char *target,char *separate_path,char host[256],const char **path);
int https_file_sink(const uint8_t *data,uint16_t length,void *context);
uint32_t https_file_finish(https_file_writer_t *writer);

/* autocomplete.c */
size_t autocomplete_command(char *input, size_t length);
size_t autocomplete_argument(char *input, size_t length);

/* cmd_files.c */
int create_directory(const char *name);

/* run.c */
extern uint8_t run_linux_full_screen;
/* Inicia um programa no terminal em uso; pid ou -errno. finished recebe o código
 * de saída, no mesmo terminal (0: a mensagem comum). Quem chama ainda precisa de
 * run_linux_wait(), que no modo texto espera o programa acabar. */
int64_t run_linux_launch(const linux_launch_t *launch, void (*finished)(int status));
void run_linux_wait(void);
void run_linux_finished(int status); /* o programa do terminal em uso acabou */
void run_linux_file(char *command_arguments, const char *missing_message);
int run_from_path(const char *command);
/* Espera o programa, sem mensagens: o código de saída, ou -1 se não pôde executar.
 * Enquanto ele roda, *running tem o pid. */
int run_linux_program(const char *const *arguments, size_t argument_count, volatile uint32_t *running);

/* cmd_system.c */
int sync_and_hold_disk(void);
void reboot(void);

/* shell.c */
void prompt(void);
void run_local_console(void);
void execute_command(char *command);

#endif
