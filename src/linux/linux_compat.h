#ifndef MAIOS_LINUX_COMPAT_H
#define MAIOS_LINUX_COMPAT_H

/* maiOs extensions used by the built-in SSH shell. */
#define MAIOS_SYS_DJANGO_RUNSERVER 0x10000
#define MAIOS_SYS_DJANGO_STOP 0x10001

/* uname, /proc/version e /proc/sys/kernel. */
#define LINUX_RELEASE "6.6.0-maios"
#define LINUX_VERSION "#1 maiOS 0.1"
#define LINUX_HOSTNAME "maiOS"
#define LINUX_LAST_CAPABILITY 40u
#define LINUX_ALL_CAPABILITIES ((2ull << LINUX_LAST_CAPABILITY) - 1u)

#include <stddef.h>
#include <stdint.h>
#include "linux_console.h"

void linux_compat_init(void);
/* A parte do init que roda de tempos em tempos: devolve a memória dos órfãos
 * encerrados. */
void linux_init_service(void);
/* Cria o processo de um programa já carregado em address_space (linux_elf.c), com
 * o fs lock e em seção crítica: o pid ou -errno. */
typedef struct {
    const linux_launch_t *launch;
    const char *const *arguments; /* os finais, com o interpretador de um script */
    size_t argument_count;
    const char *path, *directory;
    uint64_t address_space, entry, stack, program_break;
} linux_start_t;
int64_t linux_process_start(const linux_start_t *start);
int64_t linux_syscall_dispatch(uint64_t *saved_registers);
/* MSRs de syscall da CPU atual (BSP via linux_compat_init, APs no boot). */
void linux_compat_cpu_init(void);
void linux_set_program_break(uint64_t address);
void linux_process_set_address_space(uint64_t address_space);
void linux_process_exec_stop_threads(void);
void linux_exec_set_state(uint64_t user_stack);
/* Chamados por boot.s ao voltar ao modo usuário: quadro de interrupção (15
 * registradores + iretq) e o estado de FPU salvo com fxsave. */
void linux_user_exception(uint64_t *frame, uint8_t *fpu);
void linux_interrupt_signals(uint64_t *frame, uint8_t *fpu);
/* Fills buffer with random bytes: RDRAND when the CPU has it, otherwise a
 * TSC-seeded generator (not cryptographic, but never fails). */
void linux_random_bytes(uint8_t *buffer, size_t length);
/* Prints "maiOS: limite atingido: <what>" a few times per call site, so a
 * resource exhausted by a big program (Firefox) is visible in the log. */
void linux_report_limit(const char *what, unsigned int *reported);
void linux_report_kernel_exception(uint64_t vector, uint64_t error, uint64_t rip, uint64_t address);

#endif
